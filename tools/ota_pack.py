#!/usr/bin/env python3
"""SmartEdge_F407 OTA 固件打包、产线合并与校验工具。

严格对齐 Common/Inc/ota_format.h 定义的 512 B (0x200 对齐) OtaImageHeader_t：
  - pack    : 将 OTA App 裸 .bin 封装为带 512 B 头部 + CRC32 + SHA-256 的 .ota 升级包
  - merge   : 将 Bootloader.bin (0x0800_0000) 与 App.ota (0x0802_0000) 合并为产线直烧 factory.bin
  - inspect : 解析并全量校验 .ota 文件头部字段、App 向量表、CRC32 与 SHA-256
"""

from __future__ import annotations

import argparse
import hashlib
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

OTA_FLASH_BOOT_ADDR = 0x08000000
OTA_FLASH_BOOT_SIZE = 48 * 1024
OTA_FLASH_SLOT_A_ADDR = 0x08020000
OTA_FLASH_SLOT_SIZE = 384 * 1024
OTA_IMG_HEADER_SIZE = 512
OTA_FLASH_SLOT_A_VTOR = OTA_FLASH_SLOT_A_ADDR + OTA_IMG_HEADER_SIZE  # 0x08020200
OTA_PAYLOAD_MIN_SIZE = 512
OTA_PAYLOAD_MAX_SIZE = OTA_FLASH_SLOT_SIZE - OTA_IMG_HEADER_SIZE

OTA_IMG_MAGIC = 0x53454F54  # "SEOT"
OTA_IMG_HEADER_VER = 1
OTA_HW_ID_F407 = 0x46343037  # "F407"
OTA_SRAM_BASE_ADDR = 0x20000000
OTA_SRAM_END_ADDR = 0x20020000

# 严格对齐 Common/Inc/ota_format.h OtaImageHeader_t (前 256 B + 后 256 B 零填充 = 512 B)
HEADER_CORE_FMT = "<IHHIBBBBIIIII32s16s168s"
HEADER_CORE_SIZE = struct.calcsize(HEADER_CORE_FMT)
assert HEADER_CORE_SIZE == 252, f"Unexpected core header size: {HEADER_CORE_SIZE}"


def parse_version(text: str) -> tuple[int, int, int]:
    """解析形如 v1.1.0 或 1.1.0 的三段语义版本号。"""
    cleaned = text.strip().lstrip("vV")
    parts = cleaned.split(".")
    if len(parts) != 3:
        raise ValueError(f"版本号必须为 major.minor.patch 格式，收到: {text!r}")
    nums = tuple(int(p) for p in parts)
    if any(n < 0 or n > 255 for n in nums):
        raise ValueError(f"版本号每段须在 0..255 范围内，收到: {nums}")
    return nums[0], nums[1], nums[2]


def detect_git_rev() -> str:
    """自动获取当前仓库短 Git 提交号（不可用时回退 unknown）。"""
    try:
        out = subprocess.check_output(
            ["git", "rev-parse", "--short=12", "HEAD"],
            cwd=Path(__file__).resolve().parent,
            stderr=subprocess.DEVNULL,
            text=True,
        )
        return out.strip()[:15]
    except Exception:
        return "unknown"


def validate_vector_table(payload: bytes) -> tuple[int, int]:
    """核查紧随 512 B 镜像头后的 App Cortex-M4 向量表（MSP 及核心异常向量 1..15）。"""
    if len(payload) < 64:
        raise ValueError("载荷长度不足 64 字节，缺少 Cortex-M4 核心向量表")
    vecs = struct.unpack_from("<16I", payload, 0)
    msp, reset_fn = vecs[0], vecs[1]
    if msp < (OTA_SRAM_BASE_ADDR + 0x400) or msp > OTA_SRAM_END_ADDR or (msp & 0x3) != 0:
        raise ValueError(f"非法 App 初始栈顶 MSP=0x{msp:08X}（应位于主 SRAM 0x20000400..0x20020000）")
    if (reset_fn & 0x1) == 0:
        raise ValueError(f"非法 App Reset_Handler=0x{reset_fn:08X}（Cortex-M4 Thumb bit0 必须为 1）")
    max_pc = OTA_FLASH_SLOT_A_VTOR + len(payload)
    for idx in range(1, 16):
        vec = vecs[idx]
        if vec == 0:
            if idx == 1:
                raise ValueError("App Reset_Handler 向量为 0")
            continue
        if (vec & 0x1) == 0 or vec < OTA_FLASH_SLOT_A_VTOR or vec >= max_pc:
            raise ValueError(
                f"App 向量[{idx}]=0x{vec:08X} 未落在 OTA Slot A 载荷区 "
                f"[0x{OTA_FLASH_SLOT_A_VTOR:08X}, 0x{max_pc:08X})，"
                "请确认输入 .bin 是由 OTA-Debug / OTA-Release 预设编译生成！"
            )
    return msp, reset_fn


def build_header(
    payload: bytes,
    version: tuple[int, int, int],
    git_rev: str,
    build_ts: int,
    flags: int = 0,
) -> bytes:
    """构造 512 B OtaImageHeader_t 二进制头。"""
    if len(payload) < OTA_PAYLOAD_MIN_SIZE or len(payload) > OTA_PAYLOAD_MAX_SIZE:
        raise ValueError(
            f"App 载荷大小 {len(payload)} B 超出允许区间 [{OTA_PAYLOAD_MIN_SIZE}, {OTA_PAYLOAD_MAX_SIZE}]"
        )
    if build_ts < 0 or build_ts > 0xFFFFFFFF:
        raise ValueError(f"非法时间戳 timestamp={build_ts}（须在 0..0xFFFFFFFF 范围内）")
    validate_vector_table(payload)

    img_crc = zlib.crc32(payload) & 0xFFFFFFFF
    img_sha = hashlib.sha256(payload).digest()
    git_bytes = git_rev.encode("ascii", errors="replace")[:15].ljust(16, b"\x00")
    reserved = b"\x00" * 168

    core = struct.pack(
        HEADER_CORE_FMT,
        OTA_IMG_MAGIC,
        OTA_IMG_HEADER_VER,
        OTA_IMG_HEADER_SIZE,
        OTA_HW_ID_F407,
        version[0],
        version[1],
        version[2],
        flags & 0xFF,
        build_ts & 0xFFFFFFFF,
        len(payload),
        OTA_FLASH_SLOT_A_ADDR,
        OTA_FLASH_SLOT_A_VTOR,
        img_crc,
        img_sha,
        git_bytes,
        reserved,
    )
    hdr_crc = zlib.crc32(core) & 0xFFFFFFFF
    header = core + struct.pack("<I", hdr_crc) + (b"\x00" * 256)
    assert len(header) == OTA_IMG_HEADER_SIZE
    return header


def inspect_ota_bytes(data: bytes) -> dict[str, object]:
    """解析并完整校验 .ota 二进制镜像，返回字段字典。"""
    if len(data) < OTA_IMG_HEADER_SIZE + OTA_PAYLOAD_MIN_SIZE:
        raise ValueError(f"文件过短（{len(data)} B），不足最小合法 OTA 镜像尺寸")
    if len(data) > OTA_FLASH_SLOT_SIZE:
        raise ValueError(f"文件过大（{len(data)} B），超出 384 KB Slot 容量")

    core = data[:HEADER_CORE_SIZE]
    (hdr_crc,) = struct.unpack_from("<I", data, HEADER_CORE_SIZE)
    calc_hdr_crc = zlib.crc32(core) & 0xFFFFFFFF
    if calc_hdr_crc != hdr_crc:
        raise ValueError(f"header_crc32 校验失败：期望 0x{hdr_crc:08X}，实际 0x{calc_hdr_crc:08X}")

    (
        magic,
        header_ver,
        header_size,
        hw_id,
        fw_maj,
        fw_min,
        fw_pat,
        flags,
        build_ts,
        img_size,
        load_addr,
        vtor_addr,
        img_crc,
        img_sha,
        git_raw,
        _reserved,
    ) = struct.unpack(HEADER_CORE_FMT, core)

    if magic != OTA_IMG_MAGIC:
        raise ValueError(f"非法 magic: 0x{magic:08X}（应为 0x{OTA_IMG_MAGIC:08X}）")
    if header_ver != OTA_IMG_HEADER_VER or header_size != OTA_IMG_HEADER_SIZE:
        raise ValueError(f"非法头版本/长度: ver={header_ver}, size={header_size}")
    if hw_id != OTA_HW_ID_F407:
        raise ValueError(f"目标硬件不匹配: 0x{hw_id:08X}（应为 F407 0x{OTA_HW_ID_F407:08X}）")
    if load_addr != OTA_FLASH_SLOT_A_ADDR or vtor_addr != OTA_FLASH_SLOT_A_VTOR:
        raise ValueError(f"非法地址字段: load=0x{load_addr:08X}, vtor=0x{vtor_addr:08X}")
    if img_size < OTA_PAYLOAD_MIN_SIZE or img_size > OTA_PAYLOAD_MAX_SIZE:
        raise ValueError(f"非法 image_size: {img_size}")
    expected_total = OTA_IMG_HEADER_SIZE + img_size
    if len(data) != expected_total:
        raise ValueError(f"文件总长不匹配：实际 {len(data)} B，头部声明 {expected_total} B")

    payload = data[OTA_IMG_HEADER_SIZE:]
    msp, reset_fn = validate_vector_table(payload)

    calc_img_crc = zlib.crc32(payload) & 0xFFFFFFFF
    if calc_img_crc != img_crc:
        raise ValueError(f"image_crc32 校验失败：期望 0x{img_crc:08X}，实际 0x{calc_img_crc:08X}")
    calc_img_sha = hashlib.sha256(payload).digest()
    if calc_img_sha != img_sha:
        raise ValueError(
            f"image_sha256 校验失败：期望 {img_sha.hex()}，实际 {calc_img_sha.hex()}"
        )

    git_rev = git_raw.split(b"\x00", 1)[0].decode("ascii", errors="replace")
    return {
        "version": f"{fw_maj}.{fw_min}.{fw_pat}",
        "flags": flags,
        "build_timestamp": build_ts,
        "image_size": img_size,
        "total_size": len(data),
        "load_addr": load_addr,
        "vtor_addr": vtor_addr,
        "msp": msp,
        "reset_handler": reset_fn,
        "image_crc32": img_crc,
        "image_sha256": img_sha.hex(),
        "git_rev": git_rev,
    }


def cmd_pack(args: argparse.Namespace) -> int:
    """执行 pack 子命令：将 App 裸 .bin 打包为 .ota。"""
    app_path = Path(args.input)
    out_path = Path(args.output)
    raw = app_path.read_bytes()

    # 若未 4 字节对齐则末尾补 0xFF 对齐至 4 B（与 STM32 Flash 字编程保持一致）
    pad_len = (-len(raw)) % 4
    if pad_len > 0:
        raw = raw + (b"\xFF" * pad_len)

    ver = parse_version(args.version)
    git_rev = args.git_rev if args.git_rev is not None else detect_git_rev()
    ts = args.timestamp if args.timestamp is not None else int(time.time())

    header = build_header(raw, ver, git_rev, ts)
    ota_blob = header + raw
    info = inspect_ota_bytes(ota_blob)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(ota_blob)
    print(f"[PACK OK] {out_path}")
    print(
        f"  Version : v{info['version']} (git={info['git_rev']}, ts={info['build_timestamp']})\n"
        f"  Payload : {info['image_size']} B (+ 512 B hdr = {info['total_size']} B / "
        f"{OTA_FLASH_SLOT_SIZE} B, free {OTA_FLASH_SLOT_SIZE - int(info['total_size'])} B)\n"
        f"  Vector  : MSP=0x{info['msp']:08X}, Reset=0x{info['reset_handler']:08X}\n"
        f"  CRC32   : 0x{info['image_crc32']:08X}\n"
        f"  SHA-256 : {info['image_sha256']}"
    )
    return 0


def cmd_merge(args: argparse.Namespace) -> int:
    """执行 merge 子命令：拼接 Bootloader.bin (0x08000000) 与 App.ota (0x08020000)。"""
    boot_bytes = Path(args.boot).read_bytes()
    ota_bytes = Path(args.app_ota).read_bytes()
    out_path = Path(args.output)

    if len(boot_bytes) < 8 or len(boot_bytes) > OTA_FLASH_BOOT_SIZE:
        raise ValueError(
            f"Bootloader 尺寸 {len(boot_bytes)} B 不在合法范围 [8, {OTA_FLASH_BOOT_SIZE}]"
        )
    boot_msp, boot_reset = struct.unpack_from("<II", boot_bytes, 0)
    if (
        boot_msp < (OTA_SRAM_BASE_ADDR + 0x400)
        or boot_msp > OTA_SRAM_END_ADDR
        or (boot_msp & 0x3) != 0
        or (boot_reset & 0x1) == 0
        or boot_reset < OTA_FLASH_BOOT_ADDR
        or boot_reset >= (OTA_FLASH_BOOT_ADDR + len(boot_bytes))
    ):
        raise ValueError(
            f"Bootloader 向量表非法：MSP=0x{boot_msp:08X}, Reset=0x{boot_reset:08X}"
            "（请确认输入文件是 Bootloader/build/*/SmartEdge_F407_Boot.bin）"
        )
    info = inspect_ota_bytes(ota_bytes)

    # 0x0800_0000..0x0801_FFFF 区间除 Bootloader 外全部填 0xFF，保证 Sector 3/4 元数据为干净擦除态
    slot_a_offset = OTA_FLASH_SLOT_A_ADDR - OTA_FLASH_BOOT_ADDR  # 0x20000 (128 KB)
    factory_blob = boot_bytes + (b"\xFF" * (slot_a_offset - len(boot_bytes))) + ota_bytes

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(factory_blob)
    print(f"[MERGE OK] {out_path} ({len(factory_blob)} B)")
    print(
        f"  Bootloader : 0x{OTA_FLASH_BOOT_ADDR:08X} "
        f"({len(boot_bytes)} B / {OTA_FLASH_BOOT_SIZE} B)"
    )
    print(f"  Meta S3/S4 : 0x0800C000..0x0801FFFF (0xFF erased clean)")
    print(
        f"  App Slot A : 0x{OTA_FLASH_SLOT_A_ADDR:08X} (v{info['version']}, "
        f"{info['total_size']} B, sha={str(info['image_sha256'])[:16]}...)"
    )
    return 0


def cmd_inspect(args: argparse.Namespace) -> int:
    """执行 inspect 子命令：离线校验并展示 .ota 镜像信息。"""
    ota_path = Path(args.ota)
    info = inspect_ota_bytes(ota_path.read_bytes())
    print(f"[INSPECT VALID] {ota_path}")
    for key, val in info.items():
        if key in ("load_addr", "vtor_addr", "msp", "reset_handler", "image_crc32"):
            print(f"  {key:15s}: 0x{int(val):08X}")
        else:
            print(f"  {key:15s}: {val}")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="SmartEdge_F407 OTA 固件打包、合并与校验工具")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_pack = sub.add_parser("pack", help="封装 OTA App 裸 .bin 为带 512 B 镜像头的 .ota 包")
    p_pack.add_argument("input", help="输入的 OTA App 裸 .bin 文件路径")
    p_pack.add_argument("-o", "--output", required=True, help="输出的 .ota 文件路径")
    p_pack.add_argument("--version", default="1.1.0", help="固件语义版本号（默认 1.1.0）")
    p_pack.add_argument("--git-rev", default=None, help="可选短 Git 提交号（默认自动读取）")
    p_pack.add_argument("--timestamp", type=int, default=None, help="可选 UTC 构建时间戳")
    p_pack.set_defaults(func=cmd_pack)

    p_merge = sub.add_parser("merge", help="合并 Bootloader.bin 与 App.ota 生成产线直烧 factory.bin")
    p_merge.add_argument("boot", help="Bootloader 裸 .bin 路径（0x0800_0000）")
    p_merge.add_argument("app_ota", help="已封装的 App .ota 路径（0x0802_0000）")
    p_merge.add_argument("-o", "--output", required=True, help="输出的 factory.bin 路径")
    p_merge.set_defaults(func=cmd_merge)

    p_insp = sub.add_parser("inspect", help="解析并校验 .ota 固件头、向量表、CRC32 与 SHA-256")
    p_insp.add_argument("ota", help="待校验的 .ota 文件路径")
    p_insp.set_defaults(func=cmd_inspect)

    args = parser.parse_args(argv)
    try:
        return int(args.func(args))
    except Exception as exc:
        print(f"[ERROR] {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
