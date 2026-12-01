"""SmartEdge_F407 OTA 镜像解析、TCP 端口 5020 客户端协议与本地 Mock OTA 服务端。

严格对齐固件头文件：
- Common/Inc/ota_format.h（512 B 镜像头、Cortex-M4 向量表校验、CRC32、SHA-256）
- App/Inc/app_ota_net.h（16 B 小端帧头 + 0..1024 B 载荷 + 4 B IEEE CRC32）
"""

from __future__ import annotations

import hashlib
import socket
import struct
import threading
import time
import zlib
from dataclasses import dataclass
from typing import Callable

# ============================================================
# 镜像头常量（对齐 Common/Inc/ota_format.h）
# ============================================================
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

HEADER_CORE_FMT = "<IHHIBBBBIIIII32s16s168s"
HEADER_CORE_SIZE = struct.calcsize(HEADER_CORE_FMT)
assert HEADER_CORE_SIZE == 252

# ============================================================
# TCP 端口 5020 协议常量（对齐 App/Inc/app_ota_net.h）
# ============================================================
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

OTA_STATUS_NAMES: dict[int, str] = {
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

META_STATE_NAMES: dict[int, str] = {
    0: "IDLE",
    1: "PENDING_INSTALL",
    2: "TRIAL_BOOT",
    3: "CONFIRMED",
    4: "RECOVERY",
}

OWNER_NAMES: dict[int, str] = {0: "NONE", 1: "NET", 2: "SD"}
SOURCE_NAMES: dict[int, str] = {0: "NONE", 1: "ETH", 2: "SD", 3: "YMODEM"}

QUERY_RESP_FMT = "<IBBBBBBBBIIHHII16s"
QUERY_RESP_SIZE = struct.calcsize(QUERY_RESP_FMT)
assert QUERY_RESP_SIZE == 48


class StreamDesyncError(RuntimeError):
    """TCP 字节流帧边界已破坏（半帧超时或非法帧头），禁止在原连接继续重试。"""


class FrameCrcError(ValueError):
    """完整消费整帧后的 CRC32 校验失败（帧边界仍对齐，可在同连接安全重试）。"""


@dataclass(frozen=True)
class OtaPackageInfo:
    """解析并通过完整校验的 .ota 固件包元数据。"""

    version: str
    fw_major: int
    fw_minor: int
    fw_patch: int
    flags: int
    build_timestamp: int
    image_size: int
    total_size: int
    load_addr: int
    vtor_addr: int
    msp: int
    reset_handler: int
    image_crc32: int
    image_sha256: str
    git_rev: str

    @property
    def slot_free_bytes(self) -> int:
        return OTA_FLASH_SLOT_SIZE - self.total_size


@dataclass(frozen=True)
class OtaDeviceInfo:
    """通过端口 5020 CMD_QUERY 获取的设备实时 OTA 状态。"""

    hw_id: int
    version: str
    is_ota_build: bool
    meta_state: int
    meta_state_str: str
    boot_attempts: int
    active_owner: int
    active_owner_str: str
    last_source_str: str
    meta_seq: int
    slot_max_size: int
    chunk_size: int
    modbus_status: int
    uptime_sec: int
    session_offset: int
    git_rev: str


def validate_vector_table(payload: bytes) -> tuple[int, int]:
    """核查 Cortex-M4 核心向量表（MSP 及异常向量 1..15 均落在 Slot A 载荷区）。"""
    if len(payload) < 64:
        raise ValueError("载荷长度不足 64 字节，缺少 Cortex-M4 核心向量表")
    vecs = struct.unpack_from("<16I", payload, 0)
    msp, reset_fn = vecs[0], vecs[1]
    if msp < (OTA_SRAM_BASE_ADDR + 0x400) or msp > OTA_SRAM_END_ADDR or (msp & 0x3) != 0:
        raise ValueError(f"非法 App 栈顶 MSP=0x{msp:08X}")
    max_pc = OTA_FLASH_SLOT_A_VTOR + len(payload)
    for idx in range(1, 16):
        vec = vecs[idx]
        if vec == 0:
            if idx == 1:
                raise ValueError("App Reset_Handler 向量为 0")
            continue
        if (vec & 0x1) == 0 or vec < OTA_FLASH_SLOT_A_VTOR or vec >= max_pc:
            raise ValueError(
                f"App 向量[{idx}]=0x{vec:08X} 未落在 Slot A 区间 "
                f"[0x{OTA_FLASH_SLOT_A_VTOR:08X}, 0x{max_pc:08X})"
            )
    return msp, reset_fn


def build_ota_package(
    payload: bytes,
    version: tuple[int, int, int] = (1, 1, 0),
    git_rev: str = "dev",
    build_ts: int | None = None,
    flags: int = 0,
) -> bytes:
    """将合规 OTA App 裸二进制封装为带 512 B 头部的 .ota 镜像（供测试与工具复用）。"""
    pad_len = (-len(payload)) % 4
    if pad_len > 0:
        payload = payload + (b"\xFF" * pad_len)
    if len(payload) < OTA_PAYLOAD_MIN_SIZE or len(payload) > OTA_PAYLOAD_MAX_SIZE:
        raise ValueError(f"载荷尺寸越界: {len(payload)} B")
    validate_vector_table(payload)

    ts = int(time.time()) if build_ts is None else int(build_ts)
    if ts < 0 or ts > 0xFFFFFFFF:
        raise ValueError(f"非法构建时间戳: {ts}")
    img_crc = zlib.crc32(payload) & 0xFFFFFFFF
    img_sha = hashlib.sha256(payload).digest()
    git_bytes = git_rev.encode("ascii", errors="replace")[:15].ljust(16, b"\x00")
    core = struct.pack(
        HEADER_CORE_FMT,
        OTA_IMG_MAGIC,
        OTA_IMG_HEADER_VER,
        OTA_IMG_HEADER_SIZE,
        OTA_HW_ID_F407,
        version[0] & 0xFF,
        version[1] & 0xFF,
        version[2] & 0xFF,
        flags & 0xFF,
        ts,
        len(payload),
        OTA_FLASH_SLOT_A_ADDR,
        OTA_FLASH_SLOT_A_VTOR,
        img_crc,
        img_sha,
        git_bytes,
        b"\x00" * 168,
    )
    hdr_crc = zlib.crc32(core) & 0xFFFFFFFF
    header = core + struct.pack("<I", hdr_crc) + (b"\x00" * 256)
    return header + payload


def parse_ota_bytes(data: bytes) -> OtaPackageInfo:
    """解析并完整校验 .ota 固件包（512 B 头 + 向量表 + CRC32 + SHA-256）。"""
    if len(data) < OTA_IMG_HEADER_SIZE + OTA_PAYLOAD_MIN_SIZE:
        raise ValueError(f"文件过短（{len(data)} B），不足最小 OTA 镜像尺寸")
    if len(data) > OTA_FLASH_SLOT_SIZE:
        raise ValueError(f"文件过大（{len(data)} B），超出 384 KB Slot 容量")

    core = data[:HEADER_CORE_SIZE]
    (hdr_crc,) = struct.unpack_from("<I", data, HEADER_CORE_SIZE)
    calc_hdr_crc = zlib.crc32(core) & 0xFFFFFFFF
    if calc_hdr_crc != hdr_crc:
        raise ValueError(f"镜像头 CRC32 校验失败：期望 0x{hdr_crc:08X}，实际 0x{calc_hdr_crc:08X}")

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
        raise ValueError(f"非法魔数 0x{magic:08X}（应为 SEOT 0x{OTA_IMG_MAGIC:08X}）")
    if header_ver != OTA_IMG_HEADER_VER or header_size != OTA_IMG_HEADER_SIZE:
        raise ValueError(f"非法头版本/长度：ver={header_ver}, size={header_size}")
    if hw_id != OTA_HW_ID_F407:
        raise ValueError(f"目标芯片不匹配：0x{hw_id:08X}（应为 F407）")
    if load_addr != OTA_FLASH_SLOT_A_ADDR or vtor_addr != OTA_FLASH_SLOT_A_VTOR:
        raise ValueError(f"非法地址字段：load=0x{load_addr:08X}, vtor=0x{vtor_addr:08X}")
    if img_size < OTA_PAYLOAD_MIN_SIZE or img_size > OTA_PAYLOAD_MAX_SIZE:
        raise ValueError(f"非法 image_size={img_size}")
    if len(data) != OTA_IMG_HEADER_SIZE + img_size:
        raise ValueError(f"文件总长不匹配：实际 {len(data)} B，声明 {OTA_IMG_HEADER_SIZE + img_size} B")

    payload = data[OTA_IMG_HEADER_SIZE:]
    msp, reset_fn = validate_vector_table(payload)

    calc_crc = zlib.crc32(payload) & 0xFFFFFFFF
    if calc_crc != img_crc:
        raise ValueError(f"载荷 CRC32 校验失败：期望 0x{img_crc:08X}，实际 0x{calc_crc:08X}")
    calc_sha = hashlib.sha256(payload).digest()
    if calc_sha != img_sha:
        raise ValueError("载荷 SHA-256 摘要校验失败")

    git_rev = git_raw.split(b"\x00", 1)[0].decode("ascii", errors="replace")
    return OtaPackageInfo(
        version=f"{fw_maj}.{fw_min}.{fw_pat}",
        fw_major=fw_maj,
        fw_minor=fw_min,
        fw_patch=fw_pat,
        flags=flags,
        build_timestamp=build_ts,
        image_size=img_size,
        total_size=len(data),
        load_addr=load_addr,
        vtor_addr=vtor_addr,
        msp=msp,
        reset_handler=reset_fn,
        image_crc32=img_crc,
        image_sha256=img_sha.hex(),
        git_rev=git_rev,
    )


def pack_ota_frame(
    cmd: int,
    seq: int,
    arg0: int = 0,
    payload: bytes = b"",
    status: int = 0,
    flags: int = 0,
) -> bytes:
    """按 App/Inc/app_ota_net.h 编码单帧并追加 4 B IEEE CRC32。"""
    if len(payload) > OTA_NET_MAX_PAYLOAD:
        raise ValueError(f"载荷超限：{len(payload)} > {OTA_NET_MAX_PAYLOAD}")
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
    """严格读取 n 字节；零字节超时抛 TimeoutError，半帧超时抛 StreamDesyncError。"""
    buf = bytearray()
    while len(buf) < n:
        try:
            chunk = sock.recv(n - len(buf))
        except (TimeoutError, socket.timeout) as exc:
            if len(buf) > 0:
                raise StreamDesyncError(
                    f"接收半帧后超时（已读 {len(buf)}/{n} B），字节流已失步"
                ) from exc
            raise
        if not chunk:
            raise ConnectionError("对端关闭 TCP 连接")
        buf.extend(chunk)
    return bytes(buf)


def recv_ota_frame(sock: socket.socket) -> tuple[int, int, int, int, int, bytes]:
    """从 TCP 流接收并校验一帧 OTA 协议帧。"""
    hdr_bytes = recv_exact(sock, OTA_NET_HDR_SIZE)
    magic, ver, cmd, status, flags, seq, payload_len, arg0 = struct.unpack(
        OTA_NET_HDR_FMT, hdr_bytes
    )
    if magic != OTA_NET_MAGIC or ver != OTA_NET_PROTO_VER:
        raise StreamDesyncError(f"非法帧头：magic=0x{magic:08X}, ver={ver}")
    if payload_len > OTA_NET_MAX_PAYLOAD:
        raise StreamDesyncError(f"载荷长度越界：{payload_len}")

    try:
        tail = recv_exact(sock, payload_len + OTA_NET_CRC_SIZE)
    except (TimeoutError, socket.timeout) as exc:
        raise StreamDesyncError("已读帧头但尾部接收超时，字节流已失步") from exc

    payload = tail[:payload_len]
    (rx_crc,) = struct.unpack_from("<I", tail, payload_len)
    calc_crc = zlib.crc32(hdr_bytes + payload) & 0xFFFFFFFF
    if rx_crc != calc_crc:
        raise FrameCrcError(f"帧 CRC32 错误：期望 0x{rx_crc:08X}，实际 0x{calc_crc:08X}")
    return cmd, status, flags, seq, arg0, payload


def parse_query_response(payload: bytes) -> OtaDeviceInfo:
    """解析 CMD_QUERY 48 字节响应载荷。"""
    if len(payload) != QUERY_RESP_SIZE:
        raise ValueError(f"CMD_QUERY 长度异常：{len(payload)} != {QUERY_RESP_SIZE}")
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
    return OtaDeviceInfo(
        hw_id=hw_id,
        version=f"{fw_maj}.{fw_min}.{fw_pat}",
        is_ota_build=bool(is_ota),
        meta_state=meta_st,
        meta_state_str=META_STATE_NAMES.get(meta_st, f"UNKNOWN({meta_st})"),
        boot_attempts=attempts,
        active_owner=owner,
        active_owner_str=OWNER_NAMES.get(owner, f"UNKNOWN({owner})"),
        last_source_str=SOURCE_NAMES.get(last_src, f"UNKNOWN({last_src})"),
        meta_seq=meta_seq,
        slot_max_size=slot_max,
        chunk_size=chunk_size,
        modbus_status=mb_status,
        uptime_sec=uptime_sec,
        session_offset=sess_off,
        git_rev=git_rev,
    )


class OtaTcpClient:
    """SmartEdge_F407 端口 5020 以太网 OTA 客户端（支持迟到 ACK 排空与安全重传）。"""

    def __init__(self, host: str, port: int = OTA_NET_DEFAULT_PORT, timeout: float = 5.0) -> None:
        self.host = host
        self.port = port
        self.timeout = timeout
        self.sock: socket.socket | None = None
        self._sock_lock = threading.Lock()
        self._closed = False
        self._seq = 0

    def __enter__(self) -> OtaTcpClient:
        self.connect()
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()

    def connect(self) -> None:
        infos = socket.getaddrinfo(self.host, self.port, 0, socket.SOCK_STREAM)
        last_err: OSError | None = None
        for af, socktype, proto, _canon, sa in infos:
            sock = socket.socket(af, socktype, proto)
            try:
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                sock.settimeout(self.timeout)
                with self._sock_lock:
                    if self._closed:
                        sock.close()
                        raise InterruptedError("OTA 连接已被取消")
                    self.sock = sock
                sock.connect(sa)
                return
            except OSError as exc:
                last_err = exc
                with self._sock_lock:
                    if self.sock is sock:
                        self.sock = None
                try:
                    sock.close()
                except OSError:
                    pass
                with self._sock_lock:
                    if self._closed:
                        raise InterruptedError("OTA 连接已被取消") from exc
        if last_err is not None:
            raise last_err
        raise OSError(f"无法解析目标地址：{self.host}:{self.port}")

    def close(self) -> None:
        with self._sock_lock:
            self._closed = True
            sock = self.sock
            self.sock = None
        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                sock.close()
            except OSError:
                pass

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
        if self.sock is None:
            raise RuntimeError("OTA Socket 未连接")
        seq = self._next_seq()
        frame = pack_ota_frame(cmd, seq, arg0=arg0, payload=payload, flags=flags)
        old_tmo = self.sock.gettimeout()
        if timeout is not None:
            self.sock.settimeout(timeout)
        try:
            self.sock.sendall(frame)
            rcmd, rstatus, _rf, rseq, rarg0, rpayload = recv_ota_frame(self.sock)
        finally:
            if timeout is not None and self.sock is not None:
                self.sock.settimeout(old_tmo)

        expect_cmd = cmd | OTA_NET_RESP_BIT
        if rcmd != expect_cmd or rseq != seq:
            raise StreamDesyncError(
                f"响应不匹配：cmd=0x{rcmd:02X}(期望 0x{expect_cmd:02X}), seq={rseq}(期望 {seq})"
            )
        return rstatus, rarg0, rpayload

    def query(self) -> OtaDeviceInfo:
        st, _arg0, payload = self.request(CMD_QUERY, timeout=3.0)
        if st != ST_OK:
            raise RuntimeError(f"CMD_QUERY 失败：{OTA_STATUS_NAMES.get(st, st)}")
        return parse_query_response(payload)

    def begin(self, header_512: bytes, total_size: int) -> int:
        st, max_chunk, _ = self.request(CMD_BEGIN, arg0=total_size, payload=header_512, timeout=5.0)
        if st != ST_OK:
            raise RuntimeError(f"CMD_BEGIN 被拒绝：{OTA_STATUS_NAMES.get(st, st)} ({st})")
        return max_chunk if max_chunk > 0 else OTA_NET_MAX_PAYLOAD

    def send_chunk(
        self, offset: int, chunk: bytes, retries: int = 3, chunk_timeout: float = 8.0
    ) -> tuple[int, int]:
        if self.sock is None:
            raise RuntimeError("OTA Socket 未连接")
        expect_cmd = CMD_DATA | OTA_NET_RESP_BIT
        sent_seqs: set[int] = set()
        last_err: Exception | None = None
        old_tmo = self.sock.gettimeout()
        self.sock.settimeout(chunk_timeout)

        try:
            for _attempt in range(retries):
                cur_seq = self._next_seq()
                sent_seqs.add(cur_seq)
                self.sock.sendall(pack_ota_frame(CMD_DATA, cur_seq, arg0=offset, payload=chunk))

                while True:
                    try:
                        rcmd, rstatus, _rf, rseq, next_off, _rp = recv_ota_frame(self.sock)
                    except (TimeoutError, socket.timeout) as exc:
                        last_err = exc
                        break
                    except FrameCrcError as exc:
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
                        sent_seqs.discard(rseq)
                        continue
                    if rseq != cur_seq:
                        raise StreamDesyncError(f"响应序号错拍：{rseq} != {cur_seq}")

                    sent_seqs.discard(cur_seq)
                    if rstatus in (ST_OK, ST_BAD_OFFSET):
                        return rstatus, next_off
                    if rstatus == ST_BAD_CRC:
                        last_err = RuntimeError("设备报告帧 CRC32 错误")
                        break
                    raise RuntimeError(
                        f"CMD_DATA 失败 (offset={offset})："
                        f"{OTA_STATUS_NAMES.get(rstatus, rstatus)} ({rstatus})"
                    )
        finally:
            if self.sock is not None:
                self.sock.settimeout(old_tmo)

        raise RuntimeError(f"分片 offset={offset} 重试 {retries} 次仍失败：{last_err}")

    def finish(self) -> int:
        st, meta_seq, _ = self.request(CMD_FINISH, timeout=12.0)
        if st != ST_OK:
            raise RuntimeError(f"CMD_FINISH 失败：{OTA_STATUS_NAMES.get(st, st)} ({st})")
        return meta_seq

    def reboot(self, enter_ymodem: bool = False) -> int:
        flags = OTA_NET_REBOOT_FLAG_YMODEM if enter_ymodem else 0
        st, delay_ms, _ = self.request(CMD_REBOOT, flags=flags, timeout=5.0)
        if st != ST_OK:
            raise RuntimeError(f"CMD_REBOOT 失败：{OTA_STATUS_NAMES.get(st, st)} ({st})")
        return delay_ms

    def abort(self) -> None:
        try:
            self.request(CMD_ABORT, timeout=2.0)
        except Exception:
            pass


def push_ota_via_tcp(
    host: str,
    port: int,
    ota_bytes: bytes,
    *,
    auto_reboot: bool = True,
    wait_confirm: bool = True,
    chunk_size: int = OTA_NET_MAX_PAYLOAD,
    retries: int = 3,
    confirm_timeout_s: float = 45.0,
    confirm_poll_interval_s: float = 2.0,
    cancel_evt: threading.Event | None = None,
    on_client_change: Callable[[OtaTcpClient | None], None] | None = None,
    progress_cb: Callable[[int, int, float], None] | None = None,
    log_cb: Callable[[str], None] | None = None,
) -> OtaDeviceInfo | None:
    """执行完整的以太网 TCP OTA 升级（支持取消即时打断 Socket、进度回调与自动确认轮询）。"""
    log = log_cb or (lambda _m: None)
    notify_cli = on_client_change or (lambda _c: None)
    pkg = parse_ota_bytes(ota_bytes)
    total_size = len(ota_bytes)

    if cancel_evt is not None and cancel_evt.is_set():
        raise InterruptedError("以太网 OTA 升级已取消")

    cli = OtaTcpClient(host, port, timeout=5.0)
    notify_cli(cli)
    try:
        cli.connect()
        log(f"连接 {host}:{port} 查询目标设备状态...")
        dev = cli.query()
        log(f"设备当前：v{dev.version} [{'OTA-SLOT-A' if dev.is_ota_build else 'SINGLE-APP'}], "
            f"状态={dev.meta_state_str}, seq={dev.meta_seq}")
        if not dev.is_ota_build:
            raise RuntimeError("目标设备运行单工程直烧固件，请先通过 ST-Link 烧录 factory.bin")

        log(f"发送 CMD_BEGIN 预检 512 B 镜像头（目标 v{pkg.version}, {total_size} B）...")
        dev_chunk = cli.begin(ota_bytes[:OTA_IMG_HEADER_SIZE], total_size)
        eff_chunk = min(chunk_size, dev_chunk, OTA_NET_MAX_PAYLOAD)
        eff_chunk = max(4, eff_chunk - (eff_chunk % 4))

        t0 = time.monotonic()
        offset = 0
        resync_cnt = 0
        while offset < total_size:
            if cancel_evt is not None and cancel_evt.is_set():
                log("用户请求取消，发送 CMD_ABORT 释放设备 OTA 锁...")
                cli.abort()
                raise InterruptedError("以太网 OTA 升级已取消")

            chunk = ota_bytes[offset : offset + eff_chunk]
            st, next_off = cli.send_chunk(offset, chunk, retries=retries)
            if st == ST_BAD_OFFSET:
                resync_cnt += 1
                bad_align = (next_off < total_size) and ((next_off % 4) != 0)
                if resync_cnt > 8 or next_off > total_size or bad_align:
                    raise RuntimeError(f"偏移重同步失败（next_offset={next_off}）")
                log(f"偏移重同步：{offset} -> {next_off}")
                offset = next_off
                continue
            if next_off <= offset or next_off > total_size:
                raise RuntimeError(f"设备返回异常进度偏移：{offset} -> {next_off}")
            resync_cnt = 0
            offset = next_off
            elapsed = max(time.monotonic() - t0, 1e-3)
            if progress_cb is not None:
                progress_cb(offset, total_size, (offset / 1024.0) / elapsed)

        elapsed = time.monotonic() - t0
        log(f"传输完成（{elapsed:.2f} s），正在执行 Slot B 全量 SHA-256 校验与元数据提交...")
        commit_seq = cli.finish()
        log(f"Slot B 校验通过，PENDING_INSTALL 已提交（meta seq={commit_seq}）。")

        if not auto_reboot:
            log("未勾选自动重启，下次设备复位时将自动安装 Slot B 固件。")
            return None

        delay_ms = cli.reboot(enter_ymodem=False)
        log(f"设备已应答重启指令，将在 {delay_ms} ms 后停机并由 Bootloader 搬运安装...")
    except OSError as exc:
        if cancel_evt is not None and cancel_evt.is_set():
            raise InterruptedError("以太网 OTA 升级已取消") from exc
        raise
    finally:
        notify_cli(None)
        cli.close()

    if not wait_confirm:
        return None

    log(f"等待新固件 v{pkg.version} 启动并运行满 15 s 自动确认（上限 {confirm_timeout_s:.0f} s）...")
    deadline = time.monotonic() + confirm_timeout_s
    first_wait = min(2.0, confirm_poll_interval_s)
    if cancel_evt is not None:
        if cancel_evt.wait(first_wait):
            raise InterruptedError("等待确认已取消")
    else:
        time.sleep(first_wait)

    last_line = ""
    while time.monotonic() < deadline:
        if cancel_evt is not None and cancel_evt.is_set():
            raise InterruptedError("等待确认已取消")
        poll_cli = OtaTcpClient(host, port, timeout=2.5)
        notify_cli(poll_cli)
        try:
            poll_cli.connect()
            info = poll_cli.query()
            line = f"回连状态：v{info.version} | {info.meta_state_str} | seq={info.meta_seq}"
            if line != last_line:
                log(line)
                last_line = line
            git_ok = (not pkg.git_rev) or (info.git_rev == pkg.git_rev)
            if (
                info.version == pkg.version
                and info.meta_state_str == "CONFIRMED"
                and info.meta_seq >= commit_seq + 2
                and git_ok
            ):
                log(f"升级验收成功！设备已稳定运行 v{info.version} (CONFIRMED)。")
                return info
        except InterruptedError:
            raise
        except (OSError, ValueError, RuntimeError):
            if cancel_evt is not None and cancel_evt.is_set():
                raise InterruptedError("等待确认已取消")
        finally:
            notify_cli(None)
            poll_cli.close()

        if cancel_evt is not None:
            if cancel_evt.wait(confirm_poll_interval_s):
                raise InterruptedError("等待确认已取消")
        else:
            time.sleep(confirm_poll_interval_s)

    raise TimeoutError(f"等待 {confirm_timeout_s:.0f} s 后仍未检测到 v{pkg.version} 进入 CONFIRMED")


class MockOtaTcpServer:
    """本地环回 Mock OTA TCP 服务端（完整仿真 :5020 状态机、SHA-256 校验与 Trial->Confirmed）。"""

    def __init__(
        self,
        *,
        is_ota_build: bool = True,
        version: tuple[int, int, int] = (1, 1, 0),
        git_rev: str = "mock0001",
        confirm_delay_s: float = 0.25,
    ) -> None:
        self._lock = threading.Lock()
        self.is_ota_build = is_ota_build
        self.version = version
        self.git_rev = git_rev
        self.confirm_delay_s = confirm_delay_s

        self.meta_state = 3 if is_ota_build else 0  # CONFIRMED or IDLE
        self.meta_seq = 2 if is_ota_build else 0
        self.boot_attempts = 0
        self.last_source = 1  # ETH
        self._boot_mono = time.monotonic()

        self._session_active = False
        self._total_size = 0
        self._slot_b = bytearray()
        self._last_offset = 0
        self._last_len = 0
        self._pending_pkg: OtaPackageInfo | None = None
        self.reboot_requests: list[bool] = []

        self._sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind(("127.0.0.1", 0))
        self.port: int = self._sock.getsockname()[1]
        self._sock.listen(4)

        self._stop_evt = threading.Event()
        self._thread = threading.Thread(target=self._serve_loop, daemon=True)
        self._thread.start()

    def close(self) -> None:
        self._stop_evt.set()
        try:
            self._sock.close()
        except OSError:
            pass
        self._thread.join(timeout=2.0)

    def _serve_loop(self) -> None:
        self._sock.settimeout(0.2)
        while not self._stop_evt.is_set():
            try:
                conn, _ = self._sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            with conn:
                conn.settimeout(2.0)
                while not self._stop_evt.is_set():
                    try:
                        cmd, _st, flags, seq, arg0, payload = recv_ota_frame(conn)
                    except (ConnectionError, OSError, StreamDesyncError):
                        with self._lock:
                            self._session_active = False
                        break
                    except FrameCrcError:
                        break
                    resp = self._dispatch(cmd, flags, seq, arg0, payload)
                    try:
                        conn.sendall(resp)
                    except OSError:
                        break

    def _simulate_install_and_confirm(self, pkg: OtaPackageInfo) -> None:
        time.sleep(self.confirm_delay_s)
        with self._lock:
            self.version = (pkg.fw_major, pkg.fw_minor, pkg.fw_patch)
            self.git_rev = pkg.git_rev
            self.meta_state = 2  # TRIAL_BOOT
            self.meta_seq += 1
            self.last_source = 1
            self._boot_mono = time.monotonic()
        time.sleep(self.confirm_delay_s)
        with self._lock:
            self.meta_state = 3  # CONFIRMED
            self.meta_seq += 1

    def _dispatch(self, cmd: int, flags: int, seq: int, arg0: int, payload: bytes) -> bytes:
        rcmd = cmd | OTA_NET_RESP_BIT
        with self._lock:
            if cmd == CMD_QUERY:
                if payload:
                    return pack_ota_frame(rcmd, seq, status=ST_BAD_PARAM)
                uptime = int(time.monotonic() - self._boot_mono) & 0xFFFFFFFF
                owner = 1 if self._session_active else 0
                mb_st = 0 if not self.is_ota_build else (3 if owner else (1 if self.meta_state == 2 else 2))
                q = struct.pack(
                    QUERY_RESP_FMT,
                    OTA_HW_ID_F407,
                    self.version[0],
                    self.version[1],
                    self.version[2],
                    1 if self.is_ota_build else 0,
                    self.meta_state,
                    self.boot_attempts,
                    owner,
                    self.last_source,
                    self.meta_seq,
                    OTA_FLASH_SLOT_SIZE,
                    OTA_NET_MAX_PAYLOAD,
                    mb_st,
                    uptime,
                    len(self._slot_b) if self._session_active else 0,
                    self.git_rev.encode("ascii", errors="replace")[:15].ljust(16, b"\x00"),
                )
                return pack_ota_frame(rcmd, seq, payload=q, status=ST_OK)

            if cmd == CMD_BEGIN:
                if not self.is_ota_build:
                    return pack_ota_frame(rcmd, seq, status=ST_NOT_OTA)
                if len(payload) != OTA_IMG_HEADER_SIZE:
                    return pack_ota_frame(rcmd, seq, status=ST_BAD_PARAM)
                core = payload[:HEADER_CORE_SIZE]
                (hdr_crc,) = struct.unpack_from("<I", payload, HEADER_CORE_SIZE)
                if (zlib.crc32(core) & 0xFFFFFFFF) != hdr_crc:
                    return pack_ota_frame(rcmd, seq, status=ST_BAD_HDR)
                self._session_active = True
                self._total_size = arg0
                self._slot_b = bytearray()
                self._last_offset = 0
                self._last_len = 0
                return pack_ota_frame(rcmd, seq, arg0=OTA_NET_MAX_PAYLOAD, status=ST_OK)

            if cmd == CMD_DATA:
                if not self._session_active:
                    return pack_ota_frame(rcmd, seq, status=ST_BAD_STATE)
                if self._last_len > 0 and arg0 == self._last_offset and len(payload) == self._last_len:
                    if bytes(self._slot_b[arg0 : arg0 + len(payload)]) == payload:
                        return pack_ota_frame(rcmd, seq, arg0=len(self._slot_b), status=ST_OK)
                if arg0 != len(self._slot_b):
                    return pack_ota_frame(rcmd, seq, arg0=len(self._slot_b), status=ST_BAD_OFFSET)
                self._slot_b.extend(payload)
                self._last_offset = arg0
                self._last_len = len(payload)
                return pack_ota_frame(rcmd, seq, arg0=len(self._slot_b), status=ST_OK)

            if cmd == CMD_FINISH:
                if not self._session_active or len(self._slot_b) != self._total_size:
                    return pack_ota_frame(rcmd, seq, arg0=len(self._slot_b), status=ST_BAD_STATE)
                self._session_active = False
                try:
                    pkg = parse_ota_bytes(bytes(self._slot_b))
                except ValueError:
                    return pack_ota_frame(rcmd, seq, status=ST_VERIFY_FAIL)
                self._pending_pkg = pkg
                self.meta_state = 1  # PENDING_INSTALL
                self.meta_seq += 1
                return pack_ota_frame(rcmd, seq, arg0=self.meta_seq, status=ST_OK)

            if cmd == CMD_REBOOT:
                if not self.is_ota_build:
                    return pack_ota_frame(rcmd, seq, status=ST_NOT_OTA)
                if payload or (flags & ~OTA_NET_REBOOT_FLAG_YMODEM):
                    return pack_ota_frame(rcmd, seq, status=ST_BAD_PARAM)
                if self._session_active:
                    return pack_ota_frame(rcmd, seq, status=ST_BAD_STATE)
                enter_ymodem = bool(flags & OTA_NET_REBOOT_FLAG_YMODEM)
                if not enter_ymodem and self.meta_state != 1:
                    return pack_ota_frame(rcmd, seq, status=ST_BAD_STATE)
                self.reboot_requests.append(enter_ymodem)
                if not enter_ymodem and self._pending_pkg is not None:
                    pkg = self._pending_pkg
                    self._pending_pkg = None
                    threading.Thread(
                        target=self._simulate_install_and_confirm, args=(pkg,), daemon=True
                    ).start()
                return pack_ota_frame(rcmd, seq, arg0=200, flags=flags, status=ST_OK)

            if cmd == CMD_ABORT:
                self._session_active = False
                self._slot_b = bytearray()
                return pack_ota_frame(rcmd, seq, status=ST_OK)

            return pack_ota_frame(rcmd, seq, status=ST_BAD_CMD)
