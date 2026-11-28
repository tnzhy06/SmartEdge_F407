"""CSV 录制/M5 日志解析测试与无头 PySide6 主窗口冒烟测试。"""

from __future__ import annotations

import os
from datetime import datetime
from pathlib import Path

import pytest

from smartedge_host.protocol.models import (
    CtrlMode,
    DeviceSnapshot,
    FanState,
    FaultFlag,
    FrameTrace,
    ResetReason,
    SysStatusFlag,
)
from smartedge_host.services.csv_service import CsvRecorder, load_csv_log


def _make_snapshot(
    temp_x10: int = 265,
    fault: FaultFlag = FaultFlag.NONE,
    mode: CtrlMode = CtrlMode.AUTO,
    rtc_unix: int = 1795910756,
) -> DeviceSnapshot:
    return DeviceSnapshot(
        captured_at=datetime(2026, 11, 29, 0, 5, 56),
        rtt_ms=2.3,
        temp_x10=temp_x10,
        humi_x10=452,
        status_flags=SysStatusFlag.SENSOR_VALID | SysStatusFlag.SNTP_SYNCED,
        fan_state=FanState.FAULT if fault else FanState.AUTO_RUN,
        target_rpm=1800,
        actual_rpm=0 if fault else 1790,
        fault_mask=fault,
        reset_reason=ResetReason.NRST,
        uptime_sec=120,
        rtc_local_unix=rtc_unix,
        ctrl_mode=mode,
        manual_run=False,
        manual_target_rpm=1800,
        temp_start_x10=300,
        temp_stop_x10=270,
        backlight_pct=80,
        raw_ro=(temp_x10 & 0xFFFF, 452, 5, 1, 1800, 1790, int(fault), 2, 0, 120, rtc_unix >> 16, rtc_unix & 0xFFFF),
        raw_rw=(int(mode), 0, 1800, 300, 270, 80),
    )


def test_csv_recorder_and_m5_tf_log_replay(tmp_path: Path) -> None:
    # 1. 上位机 CsvRecorder 录制 + 回读
    rec_file = tmp_path / "rec.csv"
    rec = CsvRecorder(rec_file)
    rec.write_snapshot(_make_snapshot(265, FaultFlag.NONE, CtrlMode.AUTO, 1795910750))
    rec.write_snapshot(_make_snapshot(312, FaultFlag.CAN_STALL, CtrlMode.AUTO, 1795910760))
    rec.write_snapshot(_make_snapshot(305, FaultFlag.NONE, CtrlMode.MANUAL, 1795910770))
    rec.close()
    assert rec.row_count == 3

    loaded = load_csv_log(rec_file)
    assert len(loaded.times_sec) == 3
    assert loaded.times_sec == [0.0, 10.0, 20.0]
    assert loaded.temps_c == [26.5, 31.2, 30.5]
    assert loaded.fault_masks == [0, int(FaultFlag.CAN_STALL), 0]
    assert [ev[1] for ev in loaded.events] == ["FAULT_SET", "FAULT_CLEAR"]

    # 2. 兼容 SRS 4.6 节标准 M5 TF 卡 CSV（CRLF + 十六进制 fault_mask）
    m5_csv = tmp_path / "20261129.csv"
    m5_csv.write_text(
        "timestamp,temp_c,humi_rh,sensor_valid,mode,fan_state,target_rpm,actual_rpm,fault_mask,event,reset_reason\r\n"
        "2026-11-29 14:30:00,26.4,52.1,1,AUTO,STOP,0,0,0x0000,BOOT,POR\r\n"
        "2026-11-29 14:30:10,30.2,51.8,1,AUTO,RUN,1800,1790,0x0000,PERIODIC,NONE\r\n"
        "2026-11-29 14:31:05,30.3,51.7,1,AUTO,FAULT,1800,0,0x0002,FAULT_CAN_STALL_SET,NONE\r\n",
        encoding="utf-8",
    )
    m5_data = load_csv_log(m5_csv)
    assert len(m5_data.times_sec) == 3
    assert m5_data.times_sec[-1] == pytest.approx(65.0)
    assert m5_data.fault_masks[-1] == 0x0002
    assert len(m5_data.events) == 2


def test_mainwindow_headless_smoke(tmp_path: Path) -> None:
    """使用 offscreen 平台验证主窗口、全部 4 页渲染、故障横幅与 Mock Worker 生命周期。"""
    os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
    from PySide6.QtWidgets import QApplication

    from smartedge_host.ui.main_window import MainWindow
    from smartedge_host.ui.theme import DARK_INDUSTRIAL_QSS, configure_pyqtgraph_theme

    configure_pyqtgraph_theme()
    app = QApplication.instance() or QApplication([])
    app.setStyleSheet(DARK_INDUSTRIAL_QSS)

    win = MainWindow()
    assert win._tabs.count() == 4

    # 注入含故障快照，验证四页与告警横幅正常刷新
    snap_fault = _make_snapshot(325, FaultFlag.CAN_STALL)
    win._on_snapshot(snap_fault)
    assert win._fault_banner.isHidden() is False

    # 注入抓包记录
    win._on_trace(
        FrameTrace(
            timestamp=datetime.now(),
            tx_id=1,
            func_code=0x04,
            tx_hex="00 01 00 00 00 06 01 04 00 00 00 0C",
            rx_hex="00 01 00 00 00 1B 01 04 18 00 ...",
            rtt_ms=1.8,
            ok=True,
            summary="0x04 读 0x0000 x 12",
        )
    )
    assert win._tab_inspector._trace_table.rowCount() == 1

    # 测试离线 CSV 回放加载
    sample_csv = tmp_path / "sample.csv"
    sample_csv.write_text(
        "timestamp,temp_c,humi_rh,sensor_valid,mode,fan_state,target_rpm,actual_rpm,fault_mask,event,reset_reason\n"
        "2026-11-29 10:00:00,25.0,45.0,1,AUTO,STOP,0,0,0x0000,BOOT,NRST\n"
        "2026-11-29 10:00:10,31.0,44.0,1,AUTO,AUTO_RUN,1020,980,0x0000,PERIODIC,NRST\n",
        encoding="utf-8",
    )
    win._tab_trend.load_replay_data(load_csv_log(sample_csv))
    assert win._tab_trend._replay_mode is True
    win._tab_trend._exit_replay_mode()
    assert win._tab_trend._replay_mode is False

    # 切为本地模拟模式并启动/关闭后台线程，验证优雅退出无卡死
    win._conn_mode_combo.setCurrentIndex(1)
    win._toggle_modbus()
    for _ in range(25):
        app.processEvents()
        if win._modbus_connected:
            break
        import time

        time.sleep(0.05)
    assert win._modbus_connected is True

    win.close()
    app.processEvents()
