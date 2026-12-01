"""标准 YMODEM-1K 串口发送器实现（严格对齐 Bootloader/Src/boot_ymodem.c）。

支持：
- SOH (128 B) 与 STX (1024 B) 帧封装与 CRC16-XMODEM（poly=0x1021, init=0x0000）；
- Packet 0（文件名 + 十进制长度）握手、6 s 扇区擦除 ACK 容忍、NAK 自动重传与 CAN 取消；
- 双 EOT + 空批次结束 Packet 0 收尾流程；
- 面向抽象 ByteStream 接口，便于真机 pyserial 与单元测试内存管道无缝复用。
"""

from __future__ import annotations

import threading
import time
from typing import Callable, Protocol

YMODEM_SOH = 0x01
YMODEM_STX = 0x02
YMODEM_EOT = 0x04
YMODEM_ACK = 0x06
YMODEM_NAK = 0x15
YMODEM_CAN = 0x18
YMODEM_CRC = 0x43  # 'C'
YMODEM_SUB = 0x1A  # 末块填充字节


class ByteStream(Protocol):
    """最小串口字节流抽象接口（兼容 serial.Serial 与内存测试管道）。"""

    def read(self, size: int = 1) -> bytes: ...
    def write(self, data: bytes) -> int | None: ...
    def flush(self) -> None: ...


def crc16_xmodem(data: bytes) -> int:
    """计算标准 CRC16-XMODEM（poly=0x1021, init=0x0000，与 Common/Src/ota_crc.c 一致）。"""
    crc = 0x0000
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def build_ymodem_packet(seq: int, payload: bytes, use_1k: bool) -> bytes:
    """封装单个 YMODEM SOH(128 B) 或 STX(1024 B) 数据帧。"""
    block_size = 1024 if use_1k else 128
    if len(payload) > block_size:
        raise ValueError(f"载荷超长：{len(payload)} > {block_size}")
    padded = payload.ljust(block_size, bytes([YMODEM_SUB])) if len(payload) < block_size else payload
    crc = crc16_xmodem(padded)
    header = bytes([YMODEM_STX if use_1k else YMODEM_SOH, seq & 0xFF, (~seq) & 0xFF])
    return header + padded + bytes([(crc >> 8) & 0xFF, crc & 0xFF])


def build_packet0(filename: str, file_size: int) -> bytes:
    """构造 YMODEM Packet 0（文件名 + NUL + 十进制字节数 + 零填充至 128 B）。"""
    meta = f"{filename}\x00{file_size}\x00".encode("ascii", errors="replace")
    if len(meta) > 128:
        raise ValueError("Packet 0 文件名与大小信息超过 128 字节")
    padded = meta.ljust(128, b"\x00")
    crc = crc16_xmodem(padded)
    return bytes([YMODEM_SOH, 0x00, 0xFF]) + padded + bytes([(crc >> 8) & 0xFF, crc & 0xFF])


def build_empty_end_packet() -> bytes:
    """构造批次结束空 Packet 0（128 字节全 0）。"""
    padded = b"\x00" * 128
    crc = crc16_xmodem(padded)
    return bytes([YMODEM_SOH, 0x00, 0xFF]) + padded + bytes([(crc >> 8) & 0xFF, crc & 0xFF])


class YmodemError(RuntimeError):
    """YMODEM 串口传输异常。"""


class YmodemSender:
    """标准 YMODEM-1K 发送端。"""

    def __init__(
        self,
        stream: ByteStream,
        *,
        handshake_timeout_s: float = 20.0,
        ack_timeout_s: float = 6.0,
        max_retries: int = 10,
        auto_send_menu_1: bool = False,
        cancel_evt: threading.Event | None = None,
        progress_cb: Callable[[int, int, float], None] | None = None,
        log_cb: Callable[[str], None] | None = None,
    ) -> None:
        self._stream = stream
        self._handshake_tmo = handshake_timeout_s
        self._ack_tmo = ack_timeout_s
        self._max_retries = max_retries
        self._auto_menu_1 = auto_send_menu_1
        self._cancel_evt = cancel_evt
        self._progress_cb = progress_cb
        self._log = log_cb or (lambda _m: None)

    def _check_cancel(self) -> None:
        if self._cancel_evt is not None and self._cancel_evt.is_set():
            self._send_cancel()
            raise InterruptedError("YMODEM 刷机已由用户取消")

    def _send_cancel(self) -> None:
        try:
            self._stream.write(bytes([YMODEM_CAN, YMODEM_CAN, YMODEM_CAN]))
            self._stream.flush()
        except Exception:
            pass

    def _read_byte(self, timeout_s: float) -> int | None:
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            self._check_cancel()
            raw = self._stream.read(1)
            if raw:
                return raw[0]
        return None

    def _wait_char(self, targets: tuple[int, ...], timeout_s: float) -> int:
        deadline = time.monotonic() + timeout_s
        can_count = 0
        while time.monotonic() < deadline:
            b = self._read_byte(min(0.2, max(0.02, deadline - time.monotonic())))
            if b is None:
                continue
            if b == YMODEM_CAN:
                can_count += 1
                if can_count >= 2:
                    raise YmodemError("对端发送 CAN 取消传输")
                continue
            can_count = 0
            if b in targets:
                return b
        raise YmodemError(
            f"等待控制字节 {[hex(x) for x in targets]} 超时 ({timeout_s:.1f} s)"
        )

    def _wait_handshake(self) -> None:
        """等待 Bootloader 发出真实 YMODEM 'C'（过滤日志/横幅中的 ASCII 'C'，精确识别菜单提示）。"""
        self._log("等待 Bootloader 发送握手字符 'C'...")
        deadline = time.monotonic() + self._handshake_tmo
        rx_tail = bytearray()
        ymodem_wait_seen = False
        ymodem_ready = False
        menu_send_cnt = 0
        last_menu_send = 0.0
        last_rx_ts = time.monotonic()
        prev_byte: int | None = None
        prev_rx_ts = 0.0

        def _append_rx(byte_val: int) -> None:
            nonlocal ymodem_wait_seen, ymodem_ready
            rx_tail.append(byte_val)
            if len(rx_tail) > 512:
                del rx_tail[: len(rx_tail) - 512]
            if not ymodem_wait_seen and b"[YMODEM] Waiting" in rx_tail:
                ymodem_wait_seen = True
            if ymodem_wait_seen and not ymodem_ready and byte_val == 0x0A:
                ymodem_ready = True

        def _try_trigger_menu(reason: str) -> None:
            nonlocal menu_send_cnt, last_menu_send, last_rx_ts
            now = time.monotonic()
            if not self._auto_menu_1 or ymodem_wait_seen:
                return
            if menu_send_cnt >= 3 or (now - last_menu_send) < 1.5:
                return
            self._log(f"{reason}，向 Bootloader 菜单发送 '1' 进入 YMODEM 模式...")
            self._stream.write(b"1")
            self._stream.flush()
            menu_send_cnt += 1
            last_menu_send = now
            last_rx_ts = now
            rx_tail.clear()

        while time.monotonic() < deadline:
            b = self._read_byte(0.15)
            now = time.monotonic()
            if b is None:
                # 场景：设备打开串口前已静默停留在菜单 "Select (1-4): "（已超过 1.2 s 无任何输出与 'C'）
                if menu_send_cnt == 0 and (now - last_rx_ts) >= 1.2:
                    _try_trigger_menu("串口静默 1.2 s 未检测到 'C'")
                continue

            last_rx_ts = now
            if b == YMODEM_CRC:
                if ymodem_ready:
                    return
                # 防误判：若紧邻前导为正文字符（如 SYSCLK / CSR / RECOVERY / CONFIRMED），必非孤立握手 'C'
                glued_prev = (
                    prev_byte is not None
                    and prev_byte not in (0x0A, 0x0D, YMODEM_CRC)
                    and (now - prev_rx_ts) < 0.15
                )
                if not glued_prev:
                    # 再做 80 ms 前瞻，确认不是行首单词或连续文本（真机 YMODEM 'C' 间隔 1 s，80 ms 内必无后续字节）
                    nxt = self._read_byte(0.08)
                    if nxt is None:
                        return
                    _append_rx(b)
                    _append_rx(nxt)
                    prev_byte = nxt
                    prev_rx_ts = time.monotonic()
                else:
                    _append_rx(b)
                    prev_byte = b
                    prev_rx_ts = now
            else:
                _append_rx(b)
                prev_byte = b
                prev_rx_ts = now

            # 精确识别 Bootloader 菜单已打印完毕等待输入（对齐 boot_main.c:438）
            if b"Select (1-4): " in rx_tail or (
                b"[1] YMODEM" in rx_tail and rx_tail.endswith(b"> ")
            ):
                _try_trigger_menu("检测到 Bootloader 救砖菜单提示")

        raise YmodemError("等待 Bootloader 'C' 握手超时，请确认设备已进入 Bootloader YMODEM 模式")

    def send(self, data: bytes, filename: str = "app.ota") -> None:
        """执行完整 YMODEM-1K 文件发送流程。"""
        total_size = len(data)
        if total_size == 0:
            raise ValueError("待发送数据为空")

        # 1. 等待 Bootloader 发出真实握手字符 'C'（过滤横幅文本中的 'C'，精确检测菜单后发 '1'）
        self._wait_handshake()

        # 2. 发送 Packet 0（文件名 + 长度）并等待 ACK + 'C'
        pkt0 = build_packet0(filename, total_size)
        for attempt in range(self._max_retries):
            self._check_cancel()
            self._stream.write(pkt0)
            self._stream.flush()
            resp = self._wait_char((YMODEM_ACK, YMODEM_NAK), self._ack_tmo)
            if resp == YMODEM_ACK:
                self._wait_char((YMODEM_CRC,), self._ack_tmo)
                break
            if attempt + 1 == self._max_retries:
                self._send_cancel()
                raise YmodemError("Packet 0 连续被 NAK 拒绝")

        self._log(f"握手成功，开始 YMODEM-1K 传输：{filename} ({total_size} B)...")

        # 3. 逐块发送固件数据（seq 从 1 递增回绕 256）
        t0 = time.monotonic()
        offset = 0
        seq = 1
        while offset < total_size:
            remain = total_size - offset
            use_1k = remain > 128
            block_size = 1024 if use_1k else 128
            chunk = data[offset : offset + min(remain, block_size)]
            pkt = build_ymodem_packet(seq, chunk, use_1k=use_1k)

            acked = False
            # 首块（offset == 0）超时时 boot_ymodem.c 会重发 'C'，须与 NAK 同等触发重传
            wait_targets = (
                (YMODEM_ACK, YMODEM_NAK, YMODEM_CRC)
                if offset == 0
                else (YMODEM_ACK, YMODEM_NAK)
            )
            for _attempt in range(self._max_retries):
                self._check_cancel()
                self._stream.write(pkt)
                self._stream.flush()
                resp = self._wait_char(wait_targets, self._ack_tmo)
                if resp == YMODEM_ACK:
                    acked = True
                    break
            if not acked:
                self._send_cancel()
                raise YmodemError(f"数据块 seq={seq} (offset={offset}) 重试 {self._max_retries} 次仍失败")

            offset += len(chunk)
            seq = (seq + 1) & 0xFF
            elapsed = max(time.monotonic() - t0, 1e-3)
            if self._progress_cb is not None:
                self._progress_cb(offset, total_size, (offset / 1024.0) / elapsed)

        # 4. 标准双 EOT 收尾 + 发送空 Packet 0 结束会话
        self._log("数据块发送完毕，执行 YMODEM EOT 结束握手...")
        self._stream.write(bytes([YMODEM_EOT]))
        self._stream.flush()
        resp = self._wait_char((YMODEM_NAK, YMODEM_ACK), self._ack_tmo)
        if resp == YMODEM_NAK:
            self._stream.write(bytes([YMODEM_EOT]))
            self._stream.flush()
            self._wait_char((YMODEM_ACK,), self._ack_tmo)

        self._wait_char((YMODEM_CRC,), self._ack_tmo)
        self._stream.write(build_empty_end_packet())
        self._stream.flush()
        self._wait_char((YMODEM_ACK,), self._ack_tmo)
        self._log(f"YMODEM 传输全部完成（耗时 {time.monotonic() - t0:.2f} s），Bootloader 即将校验并搬运至 Slot A。")
