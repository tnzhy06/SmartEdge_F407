#!/usr/bin/env python3
"""SmartEdge_F407 以太网 TCP 远程 OTA 推包与设备查询工具（端口 5020）。

严格对齐 App/Inc/app_ota_net.h 定义的小端二进制定界帧协议：
  - 16 B 帧头 (<IBBBBHHI) + 0..1024 B 载荷 + 4 B IEEE CRC32
  - 支持 --query 仅查设备状态、--enter-boot 切入串口救砖菜单、
    推送 .ota（含离线校验、进度条、失步/CRC 重试、--no-reboot 与 --wait-confirm）
"""

from __future__ import annotations

import argparse
import socket
import struct
import sys
import time
import zlib
from pathlib import Path

# 复用同目录 tools/ota_pack.py 的 512 B 镜像头与 SHA-256 离线校验真源
sys.path.insert(0, str(Path(__file__).resolve().parent))
from ota_pack import OTA_IMG_HEADER_SIZE, inspect_ota_bytes  # noqa: E402

OTA_NET_DEFAULT_PORT = 5020
OTA_NET_MAGIC = 0x5041544F  # LE bytes "OTAP"
OTA_NET_PROTO_VER = 1
OTA_NET_HDR_FMT = "<IBBBBHHI"
OTA_NET_HDR_SIZE = struct.calcsize(OTA_NET_HDR_FMT)
OTA_NET_CRC_SIZE = 4
OTA_NET_MAX_PAYLOAD = 1024
OTA_NET_RESP_BIT = 0x80
OTA_NET_REBOOT_FLAG_YMODEM = 0x01

assert OTA_NET_HDR_SIZE == 16

CMD_QUERY = 0x01
CMD_BEGIN = 0x02
CMD_DATA = 0x03
CMD_FINISH = 0x04
CMD_REBOOT = 0x05
CMD_ABORT = 0x06

ST_OK = 0x00
ST_BAD_CMD = 0x01
ST_BAD_PARAM = 0x02
ST_BAD_CRC = 0x03
ST_BAD_STATE = 0x04
ST_BAD_HDR = 0x05
ST_BAD_OFFSET = 0x06
ST_BUSY = 0x07
ST_NOT_OTA = 0x08
ST_FLASH_ERR = 0x09
ST_VERIFY_FAIL = 0x0A

STATUS_NAMES = {
    ST_OK: "OK",
    ST_BAD_CMD: "BAD_CMD",
    ST_BAD_PARAM: "BAD_PARAM",
    ST_BAD_CRC: "BAD_CRC",
    ST_BAD_STATE: "BAD_STATE",
    ST_BAD_HDR: "BAD_HDR",
    ST_BAD_OFFSET: "BAD_OFFSET",
    ST_BUSY: "BUSY",
    ST_NOT_OTA: "NOT_OTA",
    ST_FLASH_ERR: "FLASH_ERR",
    ST_VERIFY_FAIL: "VERIFY_FAIL",
}

META_STATE_NAMES = {
    0: "IDLE",
    1: "PENDING_INSTALL",
    2: "TRIAL_BOOT",
    3: "CONFIRMED",
    4: "RECOVERY",
}

OWNER_NAMES = {0: "NONE", 1: "NET", 2: "SD"}
SOURCE_NAMES = {0: "NONE", 1: "ETH", 2: "SD", 3: "YMODEM"}

QUERY_RESP_FMT = "<IBBBBBBBBIIHHII16s"
QUERY_RESP_SIZE = struct.calcsize(QUERY_RESP_FMT)
assert QUERY_RESP_SIZE == 48


class StreamDesyncError(RuntimeError):
    """TCP 字节流帧边界已破坏（半帧超时或非法帧头），禁止在原连接上继续重试。"""


class FrameCrcError(ValueError):
    """完整消费整帧后的 CRC32 校验失败（帧边界仍对齐，可在同连接安全重传）。"""


def pack_frame(
    cmd: int,
    seq: int,
    arg0: int = 0,
    payload: bytes = b"",
    status: int = 0,
    flags: int = 0,
) -> bytes:
    """按 App/Inc/app_ota_net.h 编码单帧并追加 4 B IEEE CRC32。"""
    if len(payload) > OTA_NET_MAX_PAYLOAD:
        raise ValueError(f"单帧载荷超限：{len(payload)} > {OTA_NET_MAX_PAYLOAD}")
    hdr = struct.pack(
        OTA_NET_HDR_FMT,
        OTA_NET_MAGIC,
        OTA_NET_PROTO_VER,
        cmd & 0xFF,
        status & 0xFF,
        flags & 0xFF,
        seq & 0xFFFF,
        len(payload),
        arg0 & 0xFFFFFFFF,
    )
    body = hdr + payload
    crc = zlib.crc32(body) & 0xFFFFFFFF
    return body + struct.pack("<I", crc)


def recv_exact(sock: socket.socket, n: int) -> bytes:
    """从 TCP 流严格读取指定字节数；零字节超时抛 TimeoutError，半帧超时抛 StreamDesyncError。"""
    buf = bytearray()
    while len(buf) < n:
        try:
            chunk = sock.recv(n - len(buf))
        except (TimeoutError, socket.timeout) as exc:
            if len(buf) > 0:
                raise StreamDesyncError(
                    f"接收半帧后超时（已读 {len(buf)}/{n} B），TCP 字节流已失步"
                ) from exc
            raise
        if not chunk:
            raise ConnectionError("对端意外关闭 TCP 连接")
        buf.extend(chunk)
    return bytes(buf)


def recv_frame(sock: socket.socket) -> tuple[int, int, int, int, int, bytes]:
    """从 TCP 流接收并校验一帧响应，返回 (cmd, status, flags, seq, arg0, payload)。"""
    hdr_bytes = recv_exact(sock, OTA_NET_HDR_SIZE)
    magic, ver, cmd, status, flags, seq, payload_len, arg0 = struct.unpack(
        OTA_NET_HDR_FMT, hdr_bytes
    )
    if magic != OTA_NET_MAGIC or ver != OTA_NET_PROTO_VER:
        raise StreamDesyncError(f"非法响应帧头：magic=0x{magic:08X}, ver={ver}")
    if payload_len > OTA_NET_MAX_PAYLOAD:
        raise StreamDesyncError(f"响应载荷长度越界：{payload_len}")

    try:
        tail = recv_exact(sock, payload_len + OTA_NET_CRC_SIZE)
    except (TimeoutError, socket.timeout) as exc:
        raise StreamDesyncError("已读帧头但载荷/CRC 接收超时，TCP 字节流已失步") from exc

    payload = tail[:payload_len]
    (rx_crc,) = struct.unpack_from("<I", tail, payload_len)
    calc_crc = zlib.crc32(hdr_bytes + payload) & 0xFFFFFFFF
    if rx_crc != calc_crc:
        raise FrameCrcError(
            f"响应帧 CRC32 校验失败：期望 0x{rx_crc:08X}，实际 0x{calc_crc:08X}"
        )
    return cmd, status, flags, seq, arg0, payload


def parse_query_payload(payload: bytes) -> dict[str, object]:
    """解析 CMD_QUERY 48 字节响应载荷。"""
    if len(payload) != QUERY_RESP_SIZE:
        raise ValueError(f"CMD_QUERY 载荷长度异常：{len(payload)} != {QUERY_RESP_SIZE}")
    (
        hw_id,
        fw_maj,
        fw_min,
        fw_pat,
        is_ota,
        meta_st,
        attempts,
        owner,
        last_src,
        meta_seq,
        slot_max,
        chunk_size,
        mb_status,
        uptime_sec,
        sess_off,
        git_raw,
    ) = struct.unpack(QUERY_RESP_FMT, payload)
    git_rev = git_raw.split(b"\x00", 1)[0].decode("ascii", errors="replace")
    return {
        "hw_id": hw_id,
        "version": f"{fw_maj}.{fw_min}.{fw_pat}",
        "is_ota_build": bool(is_ota),
        "meta_state": meta_st,
        "meta_state_str": META_STATE_NAMES.get(meta_st, f"UNKNOWN({meta_st})"),
        "boot_attempts": attempts,
        "active_owner": owner,
        "active_owner_str": OWNER_NAMES.get(owner, f"UNKNOWN({owner})"),
        "last_source_str": SOURCE_NAMES.get(last_src, f"UNKNOWN({last_src})"),
        "meta_seq": meta_seq,
        "slot_max_size": slot_max,
        "chunk_size": chunk_size,
        "modbus_status": mb_status,
        "uptime_sec": uptime_sec,
        "session_offset": sess_off,
        "git_rev": git_rev,
    }


class OtaNetClient:
    """SmartEdge_F407 以太网 TCP OTA 客户端（端口 5020）。"""

    def __init__(self, host: str, port: int = OTA_NET_DEFAULT_PORT, timeout: float = 5.0):
        self.host = host
        self.port = port
        self.timeout = timeout
        self.sock: socket.socket | None = None
        self._seq = 0

    def __enter__(self) -> OtaNetClient:
        self.connect()
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()

    def connect(self) -> None:
        sock = socket.create_connection((self.host, self.port), timeout=self.timeout)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        sock.settimeout(self.timeout)
        self.sock = sock

    def close(self) -> None:
        if self.sock is not None:
            try:
                self.sock.close()
            finally:
                self.sock = None

    def _next_seq(self) -> int:
        self._seq = (self._seq + 1) & 0xFFFF
        return self._seq

    def request(
        self,
        cmd: int,
        arg0: int = 0,
        payload: bytes = b"",
        flags: int = 0,
        timeout: float | None = None,
    ) -> tuple[int, int, bytes]:
        """发送一帧请求并等待匹配的响应帧，返回 (status, arg0, payload)。"""
        if self.sock is None:
            raise RuntimeError("Socket 尚未连接")
        seq = self._next_seq()
        frame = pack_frame(cmd, seq, arg0=arg0, payload=payload, flags=flags)
        old_tmo = self.sock.gettimeout()
        if timeout is not None:
            self.sock.settimeout(timeout)
        try:
            self.sock.sendall(frame)
            rcmd, rstatus, _rflags, rseq, rarg0, rpayload = recv_frame(self.sock)
        finally:
            if timeout is not None and self.sock is not None:
                self.sock.settimeout(old_tmo)

        expect_cmd = cmd | OTA_NET_RESP_BIT
        if rcmd != expect_cmd or rseq != seq:
            raise ValueError(
                f"响应帧不匹配：cmd=0x{rcmd:02X}(期望 0x{expect_cmd:02X}), "
                f"seq={rseq}(期望 {seq})"
            )
        return rstatus, rarg0, rpayload

    def query(self) -> dict[str, object]:
        st, _arg0, payload = self.request(CMD_QUERY, timeout=3.0)
        if st != ST_OK:
            raise RuntimeError(f"CMD_QUERY 失败：{STATUS_NAMES.get(st, st)}")
        return parse_query_payload(payload)

    def begin(self, header_512: bytes, total_size: int) -> int:
        st, max_chunk, _ = self.request(CMD_BEGIN, arg0=total_size, payload=header_512, timeout=5.0)
        if st != ST_OK:
            raise RuntimeError(f"CMD_BEGIN 被拒绝：{STATUS_NAMES.get(st, st)} ({st})")
        return max_chunk if max_chunk > 0 else OTA_NET_MAX_PAYLOAD

    def send_chunk(
        self, offset: int, chunk: bytes, retries: int = 3
    ) -> tuple[int, int]:
        """发送单片数据（含 8 s 擦除容忍超时、迟到 ACK 排空对齐、CRC 重传与失步中止）。"""
        if self.sock is None:
            raise RuntimeError("Socket 尚未连接")

        expect_cmd = CMD_DATA | OTA_NET_RESP_BIT
        sent_seqs: set[int] = set()
        last_err: Exception | None = None
        old_tmo = self.sock.gettimeout()
        self.sock.settimeout(8.0)

        try:
            for _attempt in range(retries):
                cur_seq = self._next_seq()
                sent_seqs.add(cur_seq)
                frame = pack_frame(CMD_DATA, cur_seq, arg0=offset, payload=chunk)
                self.sock.sendall(frame)

                while True:
                    try:
                        rcmd, rstatus, _rf, rseq, next_off, _rp = recv_frame(self.sock)
                    except (TimeoutError, socket.timeout) as exc:
                        # 仅零字节超时到达此处（半帧超时已抛 StreamDesyncError），流边界仍对齐
                        last_err = exc
                        break
                    except FrameCrcError as exc:
                        # 仅当单帧在途时整帧已被消费干净才可安全重传；多帧在途无法判定归属则中止
                        if len(sent_seqs) > 1:
                            raise StreamDesyncError(f"迟到重传窗口内响应 CRC 损坏：{exc}") from exc
                        sent_seqs.discard(cur_seq)
                        last_err = exc
                        break

                    if rcmd != expect_cmd:
                        raise StreamDesyncError(
                            f"响应命令字错拍：0x{rcmd:02X} != 0x{expect_cmd:02X}"
                        )
                    if rseq in sent_seqs and rseq != cur_seq:
                        # 排空先前超时尝试迟到的 ACK，直至收到最新 cur_seq 应答确保 TCP FIFO 零残留
                        sent_seqs.discard(rseq)
                        continue
                    if rseq != cur_seq:
                        raise StreamDesyncError(f"响应序号错拍：{rseq} != {cur_seq}")

                    sent_seqs.discard(cur_seq)
                    if rstatus in (ST_OK, ST_BAD_OFFSET):
                        return rstatus, next_off
                    if rstatus == ST_BAD_CRC:
                        last_err = RuntimeError("设备报告帧 CRC32 错误，准备重传")
                        break
                    raise RuntimeError(
                        f"CMD_DATA 失败 (offset={offset})：{STATUS_NAMES.get(rstatus, rstatus)} "
                        f"({rstatus})"
                    )
        finally:
            if self.sock is not None:
                self.sock.settimeout(old_tmo)

        raise RuntimeError(f"分片 offset={offset} 重试 {retries} 次仍失败：{last_err}")

    def finish(self) -> int:
        st, meta_seq, _ = self.request(CMD_FINISH, timeout=12.0)
        if st != ST_OK:
            raise RuntimeError(f"CMD_FINISH 失败：{STATUS_NAMES.get(st, st)} ({st})")
        return meta_seq

    def reboot(self, enter_ymodem: bool = False) -> int:
        flags = OTA_NET_REBOOT_FLAG_YMODEM if enter_ymodem else 0
        st, delay_ms, _ = self.request(CMD_REBOOT, flags=flags, timeout=5.0)
        if st != ST_OK:
            raise RuntimeError(f"CMD_REBOOT 失败：{STATUS_NAMES.get(st, st)} ({st})")
        return delay_ms

    def abort(self) -> None:
        try:
            self.request(CMD_ABORT, timeout=2.0)
        except Exception:
            pass


def print_device_info(info: dict[str, object]) -> None:
    """格式化打印 CMD_QUERY 返回的设备 OTA 状态。"""
    mode = "OTA-SLOT-A" if info["is_ota_build"] else "SINGLE-APP"
    print(f"  HW ID        : 0x{int(info['hw_id']):08X}")
    print(f"  Running      : v{info['version']} [{mode}] (git={info['git_rev'] or '-'})")
    print(
        f"  Meta         : state={info['meta_state_str']} seq={info['meta_seq']} "
        f"attempts={info['boot_attempts']}/3 src={info['last_source_str']}"
    )
    print(
        f"  Slot B       : max={info['slot_max_size']} B, chunk={info['chunk_size']} B, "
        f"owner={info['active_owner_str']}, modbus(0x01F0)={info['modbus_status']}, "
        f"uptime={info['uptime_sec']} s"
    )


def wait_for_confirm(
    host: str,
    port: int,
    expect_version: str,
    commit_seq: int,
    expect_git_rev: str = "",
    timeout_s: float = 45.0,
) -> dict[str, object]:
    """重启后轮询重连端口 5020，等待新固件经 TRIAL_BOOT(seq+1) 进入 CONFIRMED(seq>=+2)。"""
    deadline = time.monotonic() + timeout_s
    last_state = ""
    print(f"[WAIT] 等待设备搬运 Slot B->A 并运行满 15 s 自动确认 (上限 {timeout_s:.0f} s)...")
    time.sleep(3.0)

    while time.monotonic() < deadline:
        try:
            with OtaNetClient(host, port, timeout=2.5) as cli:
                info = cli.query()
                cur = (
                    f"v{info['version']} state={info['meta_state_str']} "
                    f"seq={info['meta_seq']} up={info['uptime_sec']}s"
                )
                if cur != last_state:
                    print(f"  [POLL] {cur}")
                    last_state = cur
                # Bootloader 回退旧包仅写 1 条 CONFIRMED(seq+1)，正常搬运+自确认必满足 seq >= commit_seq + 2
                git_ok = (not expect_git_rev) or (info["git_rev"] == expect_git_rev)
                if (
                    info["version"] == expect_version
                    and info["meta_state_str"] == "CONFIRMED"
                    and int(info["meta_seq"]) >= (commit_seq + 2)
                    and git_ok
                ):
                    return info
        except (OSError, ValueError, RuntimeError):
            pass
        time.sleep(2.0)

    raise TimeoutError(
        f"等待 {timeout_s:.0f} s 后仍未检测到 v{expect_version} (seq>={commit_seq + 2}) 进入 CONFIRMED"
    )


def push_firmware(args: argparse.Namespace) -> int:
    """执行完整以太网 OTA 推包流程。"""
    ota_path = Path(args.ota_file)
    ota_bytes = ota_path.read_bytes()
    pkg = inspect_ota_bytes(ota_bytes)
    total_size = len(ota_bytes)
    print(
        f"[LOCAL OK] {ota_path.name}: v{pkg['version']} | {total_size} B | "
        f"git={pkg['git_rev']} | sha={str(pkg['image_sha256'])[:16]}..."
    )

    with OtaNetClient(args.host, args.port, timeout=5.0) as cli:
        print(f"[1/5] 连接 {args.host}:{args.port} 并查询设备状态...")
        dev = cli.query()
        print_device_info(dev)
        if not dev["is_ota_build"]:
            raise RuntimeError("目标设备当前运行单工程固件，请先通过 ST-Link 烧录 factory.bin！")

        print("[2/5] 发送 CMD_BEGIN (512 B 镜像头预检)...")
        dev_chunk = cli.begin(ota_bytes[:OTA_IMG_HEADER_SIZE], total_size)
        chunk_size = min(args.chunk_size, dev_chunk, OTA_NET_MAX_PAYLOAD)
        chunk_size = max(4, chunk_size - (chunk_size % 4))

        print(f"[3/5] 推送固件至 Slot B (块长 {chunk_size} B)...")
        t0 = time.monotonic()
        offset = 0
        resync_cnt = 0
        try:
            while offset < total_size:
                chunk = ota_bytes[offset : offset + chunk_size]
                st, next_off = cli.send_chunk(offset, chunk, retries=args.retries)
                if st == ST_BAD_OFFSET:
                    resync_cnt += 1
                    bad_align = (next_off < total_size) and ((next_off % 4) != 0)
                    if resync_cnt > 8 or next_off > total_size or bad_align:
                        raise RuntimeError(
                            f"偏移重同步失败 (count={resync_cnt}, next_offset={next_off})"
                        )
                    print(f"\n  [RESYNC] 偏移对齐调整：{offset} -> {next_off}")
                    offset = next_off
                    continue

                if next_off <= offset or next_off > total_size:
                    raise RuntimeError(
                        f"设备返回异常进度偏移：cur={offset}, next={next_off}, total={total_size}"
                    )
                resync_cnt = 0
                offset = next_off
                elapsed = max(time.monotonic() - t0, 1e-3)
                pct = (offset * 100.0) / total_size
                kbps = (offset / 1024.0) / elapsed
                print(
                    f"\r  进度: {offset:7d}/{total_size} B ({pct:5.1f}%) | {kbps:5.1f} KB/s",
                    end="",
                    flush=True,
                )
            print()
        except KeyboardInterrupt:
            print("\n[ABORT] 用户中断，通知设备释放 OTA_OWNER_NET 会话锁...")
            cli.abort()
            return 130

        elapsed = time.monotonic() - t0
        print(f"[4/5] 传输完成 ({elapsed:.2f} s)，触发 Slot B 全量 SHA-256 校验与元数据提交...")
        meta_seq = cli.finish()
        print(f"  [COMMIT OK] PENDING_INSTALL 已落盘 (meta seq={meta_seq})")

        if args.no_reboot:
            print("[5/5] 已指定 --no-reboot，暂不重启（下次复位将自动安装 Slot B）。")
            return 0

        print("[5/5] 发送 CMD_REBOOT 触发安全停机重启...")
        delay_ms = cli.reboot(enter_ymodem=False)
        print(f"  [REBOOT ACK] 设备将在 {delay_ms} ms 后安全停机重启并由 Bootloader 搬运安装。")

    if args.wait_confirm:
        final_info = wait_for_confirm(
            args.host,
            args.port,
            str(pkg["version"]),
            commit_seq=meta_seq,
            expect_git_rev=str(pkg["git_rev"]),
        )
        print("[CONFIRMED] 新固件已成功上线并通过 15 s 自动健康确认！")
        print_device_info(final_info)
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="SmartEdge_F407 以太网 TCP 远程 OTA 推包与查询工具（端口 5020）"
    )
    parser.add_argument("--host", required=True, help="设备 IPv4 地址（如 192.168.1.100）")
    parser.add_argument("--port", type=int, default=OTA_NET_DEFAULT_PORT, help="TCP 端口(5020)")
    parser.add_argument("--query", action="store_true", help="仅查询设备当前 OTA 状态")
    parser.add_argument("--enter-boot", action="store_true", help="远程切入 Bootloader 救砖菜单")
    parser.add_argument("--no-reboot", action="store_true", help="提交 PENDING_INSTALL 后暂不重启")
    parser.add_argument("--wait-confirm", action="store_true", help="重启后轮询等待 CONFIRMED")
    parser.add_argument("--chunk-size", type=int, default=1024, help="单片大小 4..1024 B")
    parser.add_argument("--retries", type=int, default=3, help="单片异常重试次数（默认 3）")
    parser.add_argument("ota_file", nargs="?", help="待推送的 .ota 固件包路径")
    args = parser.parse_args(argv)

    if args.chunk_size < 4 or args.chunk_size > OTA_NET_MAX_PAYLOAD or (args.chunk_size % 4) != 0:
        parser.error("--chunk-size 必须为 4..1024 范围内的 4 字节整数倍")
    if args.retries < 1:
        parser.error("--retries 必须 >= 1")
    if args.no_reboot and args.wait_confirm:
        parser.error("--no-reboot 与 --wait-confirm 互斥，不可同时指定")

    try:
        if args.query:
            with OtaNetClient(args.host, args.port, timeout=4.0) as cli:
                print(f"[QUERY] {args.host}:{args.port}")
                print_device_info(cli.query())
            return 0

        if args.enter_boot:
            with OtaNetClient(args.host, args.port, timeout=4.0) as cli:
                delay_ms = cli.reboot(enter_ymodem=True)
                print(f"[ENTER-BOOT ACK] 设备将在 {delay_ms} ms 后进入 Bootloader YMODEM 菜单。")
            return 0

        if not args.ota_file:
            parser.error("推送固件时必须提供 ota_file，或指定 --query / --enter-boot")
        return push_firmware(args)
    except KeyboardInterrupt:
        print("\n[ABORT] 操作已被用户取消。", file=sys.stderr)
        return 130
    except Exception as exc:
        print(f"[ERROR] {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
