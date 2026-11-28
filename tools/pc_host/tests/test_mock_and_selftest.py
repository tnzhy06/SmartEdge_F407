"""本地模拟设备仿真、10 项自动化验收与真实回环 TCP 分包传输集成测试。"""

from __future__ import annotations

import socket
import struct
import threading

from smartedge_host.protocol.codec import decode_snapshot
from smartedge_host.protocol.mock_device import MockSmartEdgeDevice
from smartedge_host.protocol.modbus_tcp import ModbusTcpClient
from smartedge_host.protocol.models import (
    CtrlMode,
    FanState,
    FaultFlag,
    REG_RO_COUNT,
    REG_RO_START,
    REG_RW_COUNT,
    REG_RW_START,
)
from smartedge_host.protocol.selftest import run_modbus_selftest


def test_selftest_passes_and_restores_auto_with_cached_manual_run() -> None:
    """验证特殊边界：初始为 AUTO 且 manual_run=True 时，自检 10 项全通过且无 0x04 还原异常。"""
    dev = MockSmartEdgeDevice()
    dev.ctrl_mode = CtrlMode.AUTO
    dev.manual_run = True
    dev.manual_target_rpm = 2100
    dev.temp_start_x10 = 310
    dev.temp_stop_x10 = 260
    dev.backlight_pct = 65
    dev.connect()

    items = run_modbus_selftest(dev)
    assert len(items) == 10
    assert all(item.passed for item in items), [i for i in items if not i.passed]

    # 验证原始运行参数已完整还原
    assert dev.ctrl_mode == CtrlMode.AUTO
    assert dev.manual_target_rpm == 2100
    assert dev.temp_start_x10 == 310
    assert dev.temp_stop_x10 == 260
    assert dev.backlight_pct == 65


def test_selftest_passes_on_low_thresholds_upward_dr07() -> None:
    """原阈值偏低（5.0/2.0 °C）时，DR-07 跨区间测试应自动向上跨区并还原。"""
    dev = MockSmartEdgeDevice()
    dev.ctrl_mode = CtrlMode.MANUAL
    dev.manual_run = False
    dev.temp_start_x10 = 50
    dev.temp_stop_x10 = 20
    dev.connect()

    items = run_modbus_selftest(dev)
    assert len(items) == 10
    assert all(item.passed for item in items), [i for i in items if not i.passed]
    assert dev.ctrl_mode == CtrlMode.MANUAL
    assert dev.temp_start_x10 == 50
    assert dev.temp_stop_x10 == 20


def test_tcp_client_fragmented_recv_over_real_loopback_socket() -> None:
    """通过真实本机回环 TCP Socket 按 1 字节拆包返回，压测 ModbusTcpClient._recv_exact 与全套自检。"""
    mock = MockSmartEdgeDevice()
    mock.connect()

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.bind(("127.0.0.1", 0))
    srv.listen(1)
    port = srv.getsockname()[1]
    stop_flag = threading.Event()

    def server_loop() -> None:
        srv.settimeout(2.0)
        try:
            conn, _ = srv.accept()
        except OSError:
            return
        with conn:
            conn.settimeout(2.0)
            while not stop_flag.is_set():
                try:
                    hdr = conn.recv(6)
                    if len(hdr) < 6:
                        break
                    _, _, mbap_len = struct.unpack(">HHH", hdr)
                    body = b""
                    while len(body) < mbap_len:
                        chunk = conn.recv(mbap_len - len(body))
                        if not chunk:
                            return
                        body += chunk
                    resp = mock._exchange_frame(hdr + body)
                    # 故意按 1 字节逐字节发送，验证客户端完整拼包能力
                    for b in resp:
                        conn.sendall(bytes([b]))
                except OSError:
                    break

    t = threading.Thread(target=server_loop, daemon=True)
    t.start()

    client = ModbusTcpClient("127.0.0.1", port, timeout_sec=2.0)
    traces = []
    client.set_trace_callback(traces.append)
    try:
        client.connect()
        items = run_modbus_selftest(client)
        assert len(items) == 10
        assert all(item.passed for item in items), [i for i in items if not i.passed]
        assert len(traces) >= 12
    finally:
        stop_flag.set()
        client.close()
        srv.close()
        t.join(timeout=2.0)


def test_mock_physics_fault_injection_and_recovery() -> None:
    """验证模拟设备的自动升温启停、传感器失效安全降级（1500 RPM）与 CAN 堵转故障注入。"""
    dev = MockSmartEdgeDevice()
    dev.connect()

    # 1. 升温到 34°C -> 自动启动风扇
    dev.inject_cli_command("temp 34.0")
    ro, _ = dev.read_input_registers(REG_RO_START, REG_RO_COUNT)
    rw, _ = dev.read_holding_registers(REG_RW_START, REG_RW_COUNT)
    snap = decode_snapshot(ro, rw, 0.5)
    assert snap.fan_state == FanState.AUTO_RUN
    assert snap.target_rpm >= 800

    # 2. 注入传感器断线 -> 1500 RPM 安全降级 + SENSOR_OFFLINE 位
    dev.inject_cli_command("fault sensor on")
    ro, _ = dev.read_input_registers(REG_RO_START, REG_RO_COUNT)
    rw, _ = dev.read_holding_registers(REG_RW_START, REG_RW_COUNT)
    snap = decode_snapshot(ro, rw, 0.5)
    assert snap.fan_state == FanState.FAILSAFE
    assert snap.target_rpm == 1500
    assert bool(snap.fault_mask & FaultFlag.SENSOR_OFFLINE)

    # 3. 叠加 CAN 堵转 -> FAULT 态且故障位同时保留
    dev.inject_cli_command("fault stall on")
    ro, _ = dev.read_input_registers(REG_RO_START, REG_RO_COUNT)
    rw, _ = dev.read_holding_registers(REG_RW_START, REG_RW_COUNT)
    snap = decode_snapshot(ro, rw, 0.5)
    assert snap.fan_state == FanState.FAULT
    assert bool(snap.fault_mask & FaultFlag.CAN_STALL)

    # 4. 清除全部故障 -> 恢复正常
    dev.inject_cli_command("fault clear")
    ro, _ = dev.read_input_registers(REG_RO_START, REG_RO_COUNT)
    rw, _ = dev.read_holding_registers(REG_RW_START, REG_RW_COUNT)
    snap = decode_snapshot(ro, rw, 0.5)
    assert snap.fault_mask == FaultFlag.NONE
    assert snap.sensor_valid is True
