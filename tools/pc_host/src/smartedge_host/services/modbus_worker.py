"""Modbus TCP 后台工作线程（QThread）。

职责：
1. 在独立线程中持有真机 ModbusTcpClient 或本地 MockSmartEdgeDevice，绝不阻塞 Qt UI 主线程；
2. 定时轮询 0x04(0x0000 x 12) + 0x03(0x0100 x 6) 并推送 DeviceSnapshot；
3. 通过指令队列将写寄存器、手动发包、一键 10 项自检与模拟 CLI 串行调度，写后立即触发一次刷新；
4. 真机通信异常时自动断开并以退避间隔重连（适配下位机网线拔插与重启）。
"""

from __future__ import annotations

import queue
import threading
import time
from dataclasses import dataclass
from typing import Any, Sequence

from PySide6.QtCore import QThread, Signal

from smartedge_host.protocol.codec import (
    ModbusExceptionError,
    ModbusProtocolError,
    decode_snapshot,
    from_int16,
)
from smartedge_host.protocol.mock_device import MockSmartEdgeDevice
from smartedge_host.protocol.modbus_tcp import (
    ModbusTcpClient,
    ModbusTransport,
    ModbusTransportError,
)
from smartedge_host.protocol.models import (
    REG_RO_COUNT,
    REG_RO_START,
    REG_RW_COUNT,
    REG_RW_START,
)
from smartedge_host.protocol.selftest import run_modbus_selftest


@dataclass(frozen=True)
class _WorkerCmd:
    kind: str
    payload: Any = None


class ModbusWorker(QThread):
    """串行化执行 Modbus TCP 轮询、写指令与自动化自检的后台线程。"""

    connection_changed = Signal(bool, str)
    snapshot_ready = Signal(object)  # DeviceSnapshot
    trace_ready = Signal(object)  # FrameTrace
    write_result = Signal(bool, str)
    manual_result = Signal(bool, str)
    selftest_finished = Signal(object)  # list[SelfTestItem]
    mock_cli_reply = Signal(str)

    def __init__(
        self,
        *,
        use_mock: bool,
        host: str,
        port: int,
        poll_interval_ms: int = 500,
        timeout_sec: float = 1.5,
        parent=None,
    ) -> None:
        super().__init__(parent)
        self._use_mock = use_mock
        self._host = host
        self._port = port
        self._poll_sec = max(0.1, poll_interval_ms / 1000.0)
        self._timeout_sec = timeout_sec

        self._stop_evt = threading.Event()
        self._wake_evt = threading.Event()
        self._cmd_queue: queue.Queue[_WorkerCmd] = queue.Queue()
        self._transport: ModbusTransport | None = None
        self._mock_dev: MockSmartEdgeDevice | None = None

    @property
    def is_mock(self) -> bool:
        return self._use_mock

    def set_poll_interval_ms(self, interval_ms: int) -> None:
        self._poll_sec = max(0.1, interval_ms / 1000.0)
        self._wake_evt.set()

    def stop(self) -> None:
        """优雅终止后台线程并立即唤醒阻塞中的网络读取。"""
        self._stop_evt.set()
        self._wake_evt.set()
        if self._transport is not None:
            try:
                self._transport.close()
            except Exception:
                pass
        self.wait(3000)

    def enqueue_write_single(self, addr: int, value: int, label: str = "") -> None:
        self._cmd_queue.put(_WorkerCmd("write_single", (addr, value, label)))
        self._wake_evt.set()

    def enqueue_write_multi(
        self, start_addr: int, values: Sequence[int], label: str = ""
    ) -> None:
        self._cmd_queue.put(_WorkerCmd("write_multi", (start_addr, list(values), label)))
        self._wake_evt.set()

    def enqueue_write_thresholds(self, t_start_x10: int, t_stop_x10: int) -> None:
        vals = [from_int16(t_start_x10), from_int16(t_stop_x10)]
        self.enqueue_write_multi(
            0x0103,
            vals,
            label=f"原子更新阈值 {t_start_x10/10:.1f}/{t_stop_x10/10:.1f} °C",
        )

    def enqueue_manual_op(
        self, fc: int, addr: int, qty_or_val: int, multi_vals: list[int] | None = None
    ) -> None:
        self._cmd_queue.put(_WorkerCmd("manual_op", (fc, addr, qty_or_val, multi_vals)))
        self._wake_evt.set()

    def enqueue_selftest(self) -> None:
        self._cmd_queue.put(_WorkerCmd("selftest"))
        self._wake_evt.set()

    def enqueue_mock_cli(self, cmd: str) -> None:
        self._cmd_queue.put(_WorkerCmd("mock_cli", cmd))
        self._wake_evt.set()

    def _create_transport(self) -> ModbusTransport:
        if self._use_mock:
            dev = MockSmartEdgeDevice()
            self._mock_dev = dev
            t: ModbusTransport = dev
        else:
            t = ModbusTcpClient(self._host, self._port, timeout_sec=self._timeout_sec)
        t.set_trace_callback(lambda tr: self.trace_ready.emit(tr))
        return t

    def _poll_once(self, transport: ModbusTransport) -> None:
        ro, rtt_ro = transport.read_input_registers(REG_RO_START, REG_RO_COUNT)
        rw, rtt_rw = transport.read_holding_registers(REG_RW_START, REG_RW_COUNT)
        snap = decode_snapshot(ro, rw, rtt_ms=(rtt_ro + rtt_rw) / 2.0)
        self.snapshot_ready.emit(snap)

    def _handle_command(self, transport: ModbusTransport, cmd: _WorkerCmd) -> bool:
        """处理单条队列命令；返回 True 表示执行后应立即补一次状态刷新。"""
        if cmd.kind == "mock_cli":
            if self._mock_dev is not None:
                reply = self._mock_dev.inject_cli_command(str(cmd.payload))
                self.mock_cli_reply.emit(reply)
                return True
            self.mock_cli_reply.emit("[提示] 当前为真机模式，模拟 CLI 仅在本地模拟模式下生效。")
            return False

        if cmd.kind == "selftest":
            items = run_modbus_selftest(transport)
            self.selftest_finished.emit(items)
            return True

        if cmd.kind == "write_single":
            addr, value, label = cmd.payload
            try:
                rtt = transport.write_single_register(addr, value)
                desc = label or f"0x06 写 0x{addr:04X}={value}"
                self.write_result.emit(True, f"{desc} 成功 ({rtt:.1f} ms)")
                return True
            except ModbusExceptionError as exc:
                self.write_result.emit(False, f"{label or f'写 0x{addr:04X}'} 被拒绝: {exc}")
                return False
            except (ModbusProtocolError, ModbusTransportError) as exc:
                self.write_result.emit(False, f"写入通信失败: {exc}")
                raise

        if cmd.kind == "write_multi":
            start_addr, values, label = cmd.payload
            try:
                rtt = transport.write_multiple_registers(start_addr, values)
                desc = label or f"0x10 写 0x{start_addr:04X} x {len(values)}"
                self.write_result.emit(True, f"{desc} 成功 ({rtt:.1f} ms)")
                return True
            except ModbusExceptionError as exc:
                self.write_result.emit(False, f"{label or '批量写入'} 被拒绝: {exc}")
                return False
            except (ModbusProtocolError, ModbusTransportError) as exc:
                self.write_result.emit(False, f"批量写入通信失败: {exc}")
                raise

        if cmd.kind == "manual_op":
            fc, addr, qty_or_val, multi_vals = cmd.payload
            try:
                if fc == 0x04:
                    regs, rtt = transport.read_input_registers(addr, qty_or_val)
                    hex_str = ", ".join(f"0x{v:04X}({v})" for v in regs)
                    self.manual_result.emit(True, f"0x04 读取成功 ({rtt:.1f} ms): [{hex_str}]")
                elif fc == 0x03:
                    regs, rtt = transport.read_holding_registers(addr, qty_or_val)
                    hex_str = ", ".join(f"0x{v:04X}({v})" for v in regs)
                    self.manual_result.emit(True, f"0x03 读取成功 ({rtt:.1f} ms): [{hex_str}]")
                elif fc == 0x06:
                    rtt = transport.write_single_register(addr, qty_or_val)
                    self.manual_result.emit(
                        True, f"0x06 写入成功 ({rtt:.1f} ms): 0x{addr:04X} = {qty_or_val}"
                    )
                    return True
                elif fc == 0x10:
                    vals = multi_vals if multi_vals is not None else [qty_or_val]
                    rtt = transport.write_multiple_registers(addr, vals)
                    self.manual_result.emit(
                        True,
                        f"0x10 批量写入成功 ({rtt:.1f} ms): 0x{addr:04X} x {len(vals)}",
                    )
                    return True
                else:
                    self.manual_result.emit(False, f"不支持的手动调试功能码: 0x{fc:02X}")
            except ModbusExceptionError as exc:
                self.manual_result.emit(False, str(exc))
            except (ModbusProtocolError, ModbusTransportError) as exc:
                self.manual_result.emit(False, f"通信错误: {exc}")
                raise
            return False

        return False

    def run(self) -> None:
        transport = self._create_transport()
        self._transport = transport
        target_desc = "本地模拟设备 (Mock)" if self._use_mock else f"{self._host}:{self._port}"
        retry_backoff = 1.5

        while not self._stop_evt.is_set():
            if not transport.is_connected:
                try:
                    transport.connect()
                    retry_backoff = 1.5
                    self.connection_changed.emit(True, f"已连接 {target_desc}")
                except ModbusTransportError as exc:
                    self.connection_changed.emit(
                        False, f"等待重连 {target_desc}（{exc}）"
                    )
                    self._wake_evt.wait(timeout=retry_backoff)
                    self._wake_evt.clear()
                    retry_backoff = min(5.0, retry_backoff + 0.5)
                    continue

            try:
                # 先优先处理全部挂起的用户写指令/自检请求
                need_immediate_poll = False
                while not self._stop_evt.is_set():
                    try:
                        cmd = self._cmd_queue.get_nowait()
                    except queue.Empty:
                        break
                    if self._handle_command(transport, cmd):
                        need_immediate_poll = True

                if self._stop_evt.is_set():
                    break

                # 执行一次完整遥测 + 控制区轮询
                self._poll_once(transport)

                # 若刚才有写命令且队列空了，直接进入下一轮等待周期
                if need_immediate_poll and not self._cmd_queue.empty():
                    continue

                deadline = time.monotonic() + self._poll_sec
                while not self._stop_evt.is_set():
                    if not self._cmd_queue.empty():
                        break
                    rem = deadline - time.monotonic()
                    if rem <= 0:
                        break
                    self._wake_evt.wait(timeout=min(rem, 0.1))
                    self._wake_evt.clear()

            except (ModbusTransportError, ModbusProtocolError) as exc:
                transport.close()
                if not self._stop_evt.is_set():
                    self.connection_changed.emit(False, f"连接中断，准备重连: {exc}")
                    self._wake_evt.wait(timeout=retry_backoff)
                    self._wake_evt.clear()
            except ModbusExceptionError as exc:
                # 轮询阶段收到异常不应断开 TCP，仅通知上层
                self.write_result.emit(False, f"轮询收到异常响应: {exc}")
                self._wake_evt.wait(timeout=self._poll_sec)
                self._wake_evt.clear()

        transport.close()
        self.connection_changed.emit(False, "已断开")
