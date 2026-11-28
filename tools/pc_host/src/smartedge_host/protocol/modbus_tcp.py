"""纯 Python 标准库 socket 实现的轻量级 Modbus TCP 客户端。

设计目标：
1. 零第三方协议库依赖，彻底规避不同版本 API 漂移；
2. 单条 TCP 长连接 + TCP_NODELAY + 精确分包读取，对 MCU LwIP 内存池极度友好；
3. 每次事务均生成 FrameTrace（完整 TX/RX Hex、RTT、异常码），供协议监视页实时展示。
"""

from __future__ import annotations

import socket
import struct
import time
from abc import ABC, abstractmethod
from datetime import datetime
from typing import Callable, Sequence

from .codec import (
    ModbusExceptionError,
    ModbusProtocolError,
    build_mbap_frame,
    build_read_pdu,
    build_write_multi_pdu,
    build_write_single_pdu,
    describe_fc,
    format_hex,
    parse_mbap_response,
    parse_read_registers_pdu,
    parse_write_multi_pdu,
    parse_write_single_pdu,
)
from .models import (
    DEFAULT_PORT,
    DEFAULT_UNIT_ID,
    EXC_NAMES,
    FC_READ_HOLDING,
    FC_READ_INPUT,
    FC_WRITE_MULTI,
    FC_WRITE_SINGLE,
    FrameTrace,
)

TraceCallback = Callable[[FrameTrace], None]


class ModbusTransportError(Exception):
    """底层 TCP 连接、超时或对端断开异常。"""


class ModbusTransport(ABC):
    """真机 ModbusTcpClient 与本地 MockSmartEdgeDevice 共享的统一传输接口。"""

    def __init__(self, unit_id: int = DEFAULT_UNIT_ID) -> None:
        self.unit_id = unit_id
        self._tx_id = 0
        self._trace_cb: TraceCallback | None = None

    def set_trace_callback(self, cb: TraceCallback | None) -> None:
        self._trace_cb = cb

    def _next_tx_id(self) -> int:
        self._tx_id = (self._tx_id + 1) & 0xFFFF
        if self._tx_id == 0:
            self._tx_id = 1
        return self._tx_id

    def _emit_trace(self, trace: FrameTrace) -> None:
        if self._trace_cb is not None:
            self._trace_cb(trace)

    @abstractmethod
    def connect(self) -> None:
        """建立连接。"""

    @abstractmethod
    def close(self) -> None:
        """关闭连接。"""

    @property
    @abstractmethod
    def is_connected(self) -> bool:
        """当前是否处于已连接状态。"""

    @abstractmethod
    def _exchange_frame(self, tx_frame: bytes) -> bytes:
        """发送完整 MBAP+PDU 帧并返回完整响应帧。"""

    def transact_pdu(
        self, pdu: bytes, summary: str = "", is_write: bool = False
    ) -> tuple[bytes, float]:
        """执行一次标准 Modbus TCP 事务，记录 FrameTrace 并返回 (响应 PDU, RTT_ms)。"""
        if not pdu:
            raise ValueError("PDU 不能为空")
        tx_id = self._next_tx_id()
        fc = pdu[0]
        tx_frame = build_mbap_frame(tx_id, self.unit_id, pdu)
        t0 = time.perf_counter()
        rx_frame = b""
        try:
            rx_frame = self._exchange_frame(tx_frame)
            rtt_ms = (time.perf_counter() - t0) * 1000.0
            rx_pdu = parse_mbap_response(tx_id, fc, rx_frame)
            self._emit_trace(
                FrameTrace(
                    timestamp=datetime.now(),
                    tx_id=tx_id,
                    func_code=fc,
                    tx_hex=format_hex(tx_frame),
                    rx_hex=format_hex(rx_frame),
                    rtt_ms=rtt_ms,
                    ok=True,
                    summary=summary or describe_fc(fc),
                    is_write=is_write,
                )
            )
            return rx_pdu, rtt_ms
        except ModbusExceptionError as exc:
            rtt_ms = (time.perf_counter() - t0) * 1000.0
            self._emit_trace(
                FrameTrace(
                    timestamp=datetime.now(),
                    tx_id=tx_id,
                    func_code=fc,
                    tx_hex=format_hex(tx_frame),
                    rx_hex=format_hex(rx_frame),
                    rtt_ms=rtt_ms,
                    ok=False,
                    summary=f"{summary or describe_fc(fc)} -> {EXC_NAMES.get(exc.exc_code, hex(exc.exc_code))}",
                    exception_code=exc.exc_code,
                    is_write=is_write,
                )
            )
            raise
        except (ModbusProtocolError, ModbusTransportError) as exc:
            rtt_ms = (time.perf_counter() - t0) * 1000.0
            self._emit_trace(
                FrameTrace(
                    timestamp=datetime.now(),
                    tx_id=tx_id,
                    func_code=fc,
                    tx_hex=format_hex(tx_frame),
                    rx_hex=format_hex(rx_frame),
                    rtt_ms=rtt_ms,
                    ok=False,
                    summary=f"{summary or describe_fc(fc)} -> 通信错误: {exc}",
                    is_write=is_write,
                )
            )
            raise

    def read_input_registers(self, start_addr: int, count: int) -> tuple[list[int], float]:
        """FC 0x04 读输入寄存器。"""
        pdu = build_read_pdu(FC_READ_INPUT, start_addr, count)
        rx_pdu, rtt = self.transact_pdu(
            pdu, summary=f"0x04 读 0x{start_addr:04X} x {count}", is_write=False
        )
        return parse_read_registers_pdu(rx_pdu, count), rtt

    def read_holding_registers(self, start_addr: int, count: int) -> tuple[list[int], float]:
        """FC 0x03 读保持寄存器。"""
        pdu = build_read_pdu(FC_READ_HOLDING, start_addr, count)
        rx_pdu, rtt = self.transact_pdu(
            pdu, summary=f"0x03 读 0x{start_addr:04X} x {count}", is_write=False
        )
        return parse_read_registers_pdu(rx_pdu, count), rtt

    def write_single_register(self, addr: int, value: int) -> float:
        """FC 0x06 写单个保持寄存器。"""
        pdu = build_write_single_pdu(addr, value)
        rx_pdu, rtt = self.transact_pdu(
            pdu, summary=f"0x06 写 0x{addr:04X} = {value & 0xFFFF}", is_write=True
        )
        parse_write_single_pdu(rx_pdu, addr, value)
        return rtt

    def write_multiple_registers(self, start_addr: int, values: Sequence[int]) -> float:
        """FC 0x10 批量写多个保持寄存器。"""
        pdu = build_write_multi_pdu(start_addr, values)
        vals_str = ",".join(str(v & 0xFFFF) for v in values)
        rx_pdu, rtt = self.transact_pdu(
            pdu,
            summary=f"0x10 批量写 0x{start_addr:04X} x {len(values)} [{vals_str}]",
            is_write=True,
        )
        parse_write_multi_pdu(rx_pdu, start_addr, len(values))
        return rtt


class ModbusTcpClient(ModbusTransport):
    """基于 TCP Socket 的真实 Modbus TCP 主站客户端。"""

    def __init__(
        self,
        host: str,
        port: int = DEFAULT_PORT,
        timeout_sec: float = 1.5,
        unit_id: int = DEFAULT_UNIT_ID,
    ) -> None:
        super().__init__(unit_id=unit_id)
        self.host = host
        self.port = port
        self.timeout_sec = timeout_sec
        self._sock: socket.socket | None = None

    @property
    def is_connected(self) -> bool:
        return self._sock is not None

    def connect(self) -> None:
        self.close()
        try:
            sock = socket.create_connection((self.host, self.port), timeout=self.timeout_sec)
            sock.settimeout(self.timeout_sec)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self._sock = sock
        except OSError as exc:
            self._sock = None
            raise ModbusTransportError(f"连接 {self.host}:{self.port} 失败: {exc}") from exc

    def close(self) -> None:
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None

    def _recv_exact(self, length: int) -> bytes:
        assert self._sock is not None
        chunks: list[bytes] = []
        remaining = length
        while remaining > 0:
            try:
                chunk = self._sock.recv(remaining)
            except socket.timeout as exc:
                raise ModbusTransportError("接收响应超时") from exc
            except OSError as exc:
                self.close()
                raise ModbusTransportError(f"接收失败: {exc}") from exc
            if not chunk:
                self.close()
                raise ModbusTransportError("对端已断开 TCP 连接")
            chunks.append(chunk)
            remaining -= len(chunk)
        return b"".join(chunks)

    def _exchange_frame(self, tx_frame: bytes) -> bytes:
        if self._sock is None:
            raise ModbusTransportError("TCP 尚未连接")
        try:
            self._sock.sendall(tx_frame)
        except OSError as exc:
            self.close()
            raise ModbusTransportError(f"发送失败: {exc}") from exc

        # 先精确读取 6 字节 MBAP 前缀（TxID + ProtoID + Length），再按 Length 读满余下字节
        header6 = self._recv_exact(6)
        _tx_id, _proto_id, mbap_len = struct.unpack(">HHH", header6)
        if mbap_len < 2 or mbap_len > 260:
            self.close()
            raise ModbusProtocolError(f"非法 MBAP 长度域: {mbap_len}")
        body = self._recv_exact(mbap_len)
        return header6 + body
