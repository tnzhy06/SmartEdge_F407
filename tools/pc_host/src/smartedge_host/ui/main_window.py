"""SmartEdge_F407 PC 上位机主窗口。"""

from __future__ import annotations

from pathlib import Path

from PySide6.QtCore import QSettings, Qt
from PySide6.QtGui import QCloseEvent
from PySide6.QtWidgets import (
    QComboBox,
    QFrame,
    QHBoxLayout,
    QLabel,
    QLineEdit,
    QMainWindow,
    QPushButton,
    QSpinBox,
    QStatusBar,
    QTabWidget,
    QVBoxLayout,
    QWidget,
)

from smartedge_host import __version__
from smartedge_host.protocol.models import (
    DEFAULT_IP,
    DEFAULT_PORT,
    DeviceSnapshot,
    FrameTrace,
    REG_OTA_CTRL,
    REG_OTA_MAGIC,
    REG_RW_BACKLIGHT,
    REG_RW_MANUAL_RPM,
    REG_RW_MANUAL_RUN,
    REG_RW_MODE,
    SelfTestItem,
)
from smartedge_host.protocol.ota_protocol import MockOtaTcpServer
from smartedge_host.services.modbus_worker import ModbusWorker
from smartedge_host.services.ota_worker import OtaWorker
from smartedge_host.services.serial_worker import SerialWorker, enumerate_serial_ports
from .tab_cli import CliTab
from .tab_dashboard import DashboardTab
from .tab_inspector import InspectorTab
from .tab_ota import OtaTab
from .tab_trend import TrendTab
from .widgets import FaultBanner, StatusBadge


class MainWindow(QMainWindow):
    """集成顶部双通道连接栏、全局故障告警横幅与 5 大功能标签页的主窗口。"""

    def __init__(self) -> None:
        super().__init__()
        self.setWindowTitle(f"SmartEdge_F407 上位机 v{__version__}")
        self.resize(1280, 780)

        self._settings = QSettings("SmartEdge", "SmartEdge_F407_Host")
        self._modbus_worker: ModbusWorker | None = None
        self._serial_worker: SerialWorker | None = None
        self._ota_worker: OtaWorker | None = None
        self._mock_ota_server: MockOtaTcpServer | None = None
        self._serial_reopen_after_ymodem = False
        self._ymodem_locking_serial = False
        self._tx_ok_cnt = 0
        self._tx_err_cnt = 0
        self._modbus_connected = False
        self._serial_connected = False

        # 默认录制目录位于 tools/pc_host/recordings（已被 .gitignore 忽略）
        self._recordings_dir = Path(__file__).resolve().parents[3] / "recordings"

        self._build_ui()
        self._restore_settings()
        self._refresh_serial_ports()
        self._sync_cli_channel_hint()
        self._sync_ota_context()

    def _build_ui(self) -> None:
        central = QWidget()
        self.setCentralWidget(central)
        root = QVBoxLayout(central)
        root.setContentsMargins(0, 0, 0, 0)
        root.setSpacing(6)

        # ==================== 顶部常驻双通道连接栏 ====================
        top_bar = QFrame()
        top_bar.setObjectName("TopBar")
        tb = QHBoxLayout(top_bar)
        tb.setContentsMargins(10, 7, 10, 7)
        tb.setSpacing(6)

        tb.addWidget(QLabel("模式:"))
        self._conn_mode_combo = QComboBox()
        self._conn_mode_combo.addItem("真机 TCP", False)
        self._conn_mode_combo.addItem("本地模拟", True)
        self._conn_mode_combo.currentIndexChanged.connect(self._on_conn_mode_changed)
        tb.addWidget(self._conn_mode_combo)

        tb.addWidget(QLabel("IP:"))
        self._ip_edit = QLineEdit(DEFAULT_IP)
        self._ip_edit.setMinimumWidth(112)
        self._ip_edit.setMaximumWidth(132)
        self._ip_edit.textChanged.connect(lambda _t: self._sync_ota_context())
        tb.addWidget(self._ip_edit)

        tb.addWidget(QLabel("端口:"))
        self._port_spin = QSpinBox()
        self._port_spin.setRange(1, 65535)
        self._port_spin.setValue(DEFAULT_PORT)
        self._port_spin.setMinimumWidth(86)
        self._port_spin.setMaximumWidth(96)
        tb.addWidget(self._port_spin)

        tb.addWidget(QLabel("轮询:"))
        self._poll_combo = QComboBox()
        self._poll_combo.addItem("200 ms", 200)
        self._poll_combo.addItem("500 ms", 500)
        self._poll_combo.addItem("1000 ms", 1000)
        self._poll_combo.setCurrentIndex(1)
        self._poll_combo.currentIndexChanged.connect(self._on_poll_changed)
        tb.addWidget(self._poll_combo)

        self._btn_connect = QPushButton("连接设备")
        self._btn_connect.setObjectName("PrimaryBtn")
        self._btn_connect.clicked.connect(self._toggle_modbus)
        tb.addWidget(self._btn_connect)

        self._net_badge = StatusBadge("TCP 未连接")
        tb.addWidget(self._net_badge)

        # 分隔线
        sep = QFrame()
        sep.setFrameShape(QFrame.Shape.VLine)
        sep.setStyleSheet("color: #DCE2EA;")
        tb.addWidget(sep)

        tb.addWidget(QLabel("串口:"))
        self._com_combo = QComboBox()
        self._com_combo.setMinimumWidth(116)
        self._com_combo.currentIndexChanged.connect(lambda _i: self._sync_ota_context())
        tb.addWidget(self._com_combo)

        self._btn_refresh_com = QPushButton("刷新")
        self._btn_refresh_com.clicked.connect(self._refresh_serial_ports)
        tb.addWidget(self._btn_refresh_com)

        self._btn_serial = QPushButton("打开串口")
        self._btn_serial.clicked.connect(self._toggle_serial)
        tb.addWidget(self._btn_serial)

        self._ser_badge = StatusBadge("串口关闭")
        tb.addWidget(self._ser_badge)
        tb.addStretch(1)

        root.addWidget(top_bar)

        # ==================== 全局故障告警横幅 ====================
        banner_wrap = QWidget()
        bw_lay = QVBoxLayout(banner_wrap)
        bw_lay.setContentsMargins(10, 0, 10, 0)
        self._fault_banner = FaultBanner()
        bw_lay.addWidget(self._fault_banner)
        root.addWidget(banner_wrap)

        # ==================== 5 大功能标签页 ====================
        self._tabs = QTabWidget()
        self._tab_dashboard = DashboardTab()
        self._tab_trend = TrendTab(self._recordings_dir)
        self._tab_inspector = InspectorTab()
        self._tab_cli = CliTab()
        self._tab_ota = OtaTab()

        self._tabs.addTab(self._tab_dashboard, "总览与控制")
        self._tabs.addTab(self._tab_trend, "实时曲线")
        self._tabs.addTab(self._tab_inspector, "协议与自检")
        self._tabs.addTab(self._tab_cli, "串口 CLI")
        self._tabs.addTab(self._tab_ota, "OTA 升级")

        tabs_wrap = QWidget()
        tw_lay = QVBoxLayout(tabs_wrap)
        tw_lay.setContentsMargins(10, 0, 10, 6)
        tw_lay.addWidget(self._tabs)
        root.addWidget(tabs_wrap, 1)

        # ==================== 底部状态栏 ====================
        sb = QStatusBar()
        self.setStatusBar(sb)
        self._sb_conn = QLabel("就绪（可连接真机或切换本地模拟模式）")
        self._sb_stats = QLabel("通信统计: 成功 0 | 异常/错误 0")
        self._sb_rec = QLabel("CSV: 未录制")
        sb.addWidget(self._sb_conn, 1)
        sb.addPermanentWidget(self._sb_rec)
        sb.addPermanentWidget(self._sb_stats)

        # ==================== 连接所有 UI 信号 ====================
        self._tab_dashboard.set_mode_requested.connect(
            lambda m: self._send_write_single(REG_RW_MODE, m, f"切换模式 -> {'手动' if m else '自动'}")
        )
        self._tab_dashboard.set_manual_run_requested.connect(
            lambda r: self._send_write_single(REG_RW_MANUAL_RUN, r, f"手动{'启动' if r else '停止'}风扇")
        )
        self._tab_dashboard.set_atomic_manual_start_requested.connect(
            lambda rpm: self._send_write_multi(
                REG_RW_MODE, [1, 1, rpm], f"原子切手动并启动 ({rpm} RPM)"
            )
        )
        self._tab_dashboard.set_manual_rpm_requested.connect(
            lambda rpm: self._send_write_single(REG_RW_MANUAL_RPM, rpm, f"设置手动转速 {rpm} RPM")
        )
        self._tab_dashboard.set_thresholds_requested.connect(self._send_write_thresholds)
        self._tab_dashboard.set_backlight_requested.connect(
            lambda pct: self._send_write_single(REG_RW_BACKLIGHT, pct, f"设置背光 {pct}%")
        )

        self._tab_inspector.manual_op_requested.connect(self._send_manual_op)
        self._tab_inspector.selftest_requested.connect(self._run_selftest)
        self._tab_cli.command_submitted.connect(self._on_cli_command)
        self._tab_trend.recording_status_changed.connect(
            lambda msg: self._sb_rec.setText(f"CSV: {msg}")
        )

        self._tab_ota.eth_query_requested.connect(self._on_ota_eth_query)
        self._tab_ota.eth_upgrade_requested.connect(self._on_ota_eth_upgrade)
        self._tab_ota.eth_enter_boot_requested.connect(self._on_ota_eth_enter_boot)
        self._tab_ota.modbus_enter_boot_requested.connect(self._on_ota_modbus_enter_boot)
        self._tab_ota.ymodem_flash_requested.connect(self._on_ota_ymodem_flash)
        self._tab_ota.cancel_requested.connect(self._on_ota_cancel)

    def _restore_settings(self) -> None:
        self._ip_edit.setText(str(self._settings.value("net/ip", DEFAULT_IP)))
        self._port_spin.setValue(int(self._settings.value("net/port", DEFAULT_PORT)))
        poll_ms = int(self._settings.value("net/poll_ms", 500))
        idx = self._poll_combo.findData(poll_ms)
        if idx >= 0:
            self._poll_combo.setCurrentIndex(idx)

    def _save_settings(self) -> None:
        self._settings.setValue("net/ip", self._ip_edit.text().strip() or DEFAULT_IP)
        self._settings.setValue("net/port", self._port_spin.value())
        self._settings.setValue("net/poll_ms", int(self._poll_combo.currentData()))

    def _on_conn_mode_changed(self) -> None:
        use_mock = bool(self._conn_mode_combo.currentData())
        running = self._modbus_worker is not None
        self._ip_edit.setEnabled(not use_mock and not running)
        self._port_spin.setEnabled(not use_mock and not running)
        self._sync_ota_context()

    def _on_poll_changed(self) -> None:
        if self._modbus_worker is not None:
            self._modbus_worker.set_poll_interval_ms(int(self._poll_combo.currentData()))

    def _toggle_modbus(self) -> None:
        if self._modbus_worker is not None:
            self._stop_modbus()
            return

        self._save_settings()
        use_mock = bool(self._conn_mode_combo.currentData())
        host = self._ip_edit.text().strip() or DEFAULT_IP
        port = self._port_spin.value()
        poll_ms = int(self._poll_combo.currentData())

        self._tx_ok_cnt = 0
        self._tx_err_cnt = 0
        self._update_stats_bar()

        if use_mock and self._mock_ota_server is None:
            self._mock_ota_server = MockOtaTcpServer(is_ota_build=True, confirm_delay_s=0.35)
            self._tab_ota.append_log(
                f"[Mock] 本地仿真 OTA TCP 服务端已启动：127.0.0.1:{self._mock_ota_server.port}"
            )

        worker = ModbusWorker(
            use_mock=use_mock,
            host=host,
            port=port,
            poll_interval_ms=poll_ms,
            parent=self,
        )
        worker.connection_changed.connect(self._on_modbus_conn_changed)
        worker.snapshot_ready.connect(self._on_snapshot)
        worker.trace_ready.connect(self._on_trace)
        worker.write_result.connect(self._on_write_result)
        worker.manual_result.connect(self._tab_inspector.show_manual_result)
        worker.selftest_finished.connect(self._on_selftest_finished)
        worker.mock_cli_reply.connect(lambda txt: self._tab_cli.append_line(txt))

        self._modbus_worker = worker
        self._conn_mode_combo.setEnabled(False)
        self._ip_edit.setEnabled(False)
        self._port_spin.setEnabled(False)
        self._btn_connect.setText("断开连接")
        self._btn_connect.setObjectName("DangerBtn")
        self._btn_connect.style().unpolish(self._btn_connect)
        self._btn_connect.style().polish(self._btn_connect)
        self._net_badge.set_level("info", "连接中...")
        self._sync_ota_context()
        worker.start()

    def _stop_modbus(self) -> None:
        if (
            self._mock_ota_server is not None
            and self._ota_worker is not None
            and self._ota_worker.mode.startswith("eth_")
        ):
            self._stop_ota_worker()
        if self._modbus_worker is not None:
            self._modbus_worker.stop()
            self._modbus_worker = None
        if self._mock_ota_server is not None:
            self._mock_ota_server.close()
            self._mock_ota_server = None
        self._modbus_connected = False
        self._conn_mode_combo.setEnabled(True)
        self._on_conn_mode_changed()
        self._btn_connect.setText("连接设备")
        self._btn_connect.setObjectName("PrimaryBtn")
        self._btn_connect.style().unpolish(self._btn_connect)
        self._btn_connect.style().polish(self._btn_connect)
        self._net_badge.set_level("muted", "TCP 未连接")
        self._tab_dashboard.set_controls_enabled(False)
        self._tab_inspector.set_actions_enabled(False)
        self._fault_banner.update_faults([], 0)
        self._sync_cli_channel_hint()
        self._sync_ota_context()

    def _on_write_result(self, ok: bool, message: str) -> None:
        self._tab_dashboard.show_write_feedback(ok, message)
        if "0x01F0" in message:
            self._tab_ota.append_log(f"[Modbus] {message}")

    def _on_modbus_conn_changed(self, connected: bool, message: str) -> None:
        self._modbus_connected = connected
        self._sb_conn.setText(message)
        if connected:
            is_mock = self._modbus_worker is not None and self._modbus_worker.is_mock
            self._net_badge.set_level("ok", "Mock 运行中" if is_mock else "TCP 已连接")
        else:
            self._net_badge.set_level(
                "warn" if self._modbus_worker is not None else "muted",
                "重连中..." if self._modbus_worker else "TCP 未连接",
            )
        self._tab_dashboard.set_controls_enabled(connected)
        self._tab_inspector.set_actions_enabled(connected)
        self._sync_cli_channel_hint()
        self._sync_ota_context()

    def _on_snapshot(self, snap: DeviceSnapshot) -> None:
        self._tab_dashboard.update_snapshot(snap)
        self._tab_trend.append_snapshot(snap)
        self._tab_inspector.update_snapshot(snap)
        self._fault_banner.update_faults(snap.fault_mask.active_labels(), int(snap.fault_mask))

    def _on_trace(self, tr: FrameTrace) -> None:
        if tr.ok:
            self._tx_ok_cnt += 1
        else:
            self._tx_err_cnt += 1
        self._update_stats_bar()
        self._tab_inspector.append_trace(tr)

    def _update_stats_bar(self) -> None:
        self._sb_stats.setText(f"通信统计: 成功 {self._tx_ok_cnt} | 异常/错误 {self._tx_err_cnt}")

    def _send_write_single(self, addr: int, val: int, label: str) -> None:
        if self._modbus_worker is not None:
            self._modbus_worker.enqueue_write_single(addr, val, label)

    def _send_write_multi(self, start: int, vals: list[int], label: str) -> None:
        if self._modbus_worker is not None:
            self._modbus_worker.enqueue_write_multi(start, vals, label)

    def _send_write_thresholds(self, t_start_x10: int, t_stop_x10: int) -> None:
        if self._modbus_worker is not None:
            self._modbus_worker.enqueue_write_thresholds(t_start_x10, t_stop_x10)

    def _send_manual_op(self, fc: int, addr: int, qty_or_val: int, multi_vals) -> None:
        if self._modbus_worker is not None:
            self._modbus_worker.enqueue_manual_op(fc, addr, qty_or_val, multi_vals)

    def _run_selftest(self) -> None:
        if self._modbus_worker is not None:
            self._modbus_worker.enqueue_selftest()

    def _on_selftest_finished(self, items: list[SelfTestItem]) -> None:
        self._tab_inspector.show_selftest_results(items)

    # ==================== 可选串口管理 ====================
    def _refresh_serial_ports(self) -> None:
        current = self._com_combo.currentData()
        self._com_combo.clear()
        ports = enumerate_serial_ports()
        if not ports:
            self._com_combo.addItem("未检测到 COM 口", "")
        else:
            for dev, label in ports:
                self._com_combo.addItem(label, dev)
        if current:
            idx = self._com_combo.findData(current)
            if idx >= 0:
                self._com_combo.setCurrentIndex(idx)
        self._sync_ota_context()

    def _toggle_serial(self) -> None:
        if self._serial_worker is not None:
            self._stop_serial()
            return

        port = str(self._com_combo.currentData() or "")
        if not port:
            self._tab_cli.append_line("[提示] 未找到可用 COM 口，请检查 USB 串口连接后点击刷新。")
            return

        sw = SerialWorker(port=port, baudrate=115200, parent=self)
        sw.status_changed.connect(self._on_serial_status)
        sw.line_received.connect(lambda line: self._tab_cli.append_line(line))
        self._serial_worker = sw
        self._com_combo.setEnabled(False)
        self._btn_refresh_com.setEnabled(False)
        self._btn_serial.setText("关闭串口")
        self._btn_serial.setObjectName("DangerBtn")
        self._btn_serial.style().unpolish(self._btn_serial)
        self._btn_serial.style().polish(self._btn_serial)
        sw.start()

    def _stop_serial(self) -> None:
        if self._serial_worker is not None:
            self._serial_worker.stop()
            self._serial_worker = None
        self._serial_connected = False
        if not self._ymodem_locking_serial:
            self._com_combo.setEnabled(True)
            self._btn_refresh_com.setEnabled(True)
            self._btn_serial.setEnabled(True)
        self._btn_serial.setText("打开串口")
        self._btn_serial.setObjectName("")
        self._btn_serial.style().unpolish(self._btn_serial)
        self._btn_serial.style().polish(self._btn_serial)
        self._ser_badge.set_level("muted", "串口关闭")
        self._sync_cli_channel_hint()
        self._sync_ota_context()

    def _on_serial_status(self, opened: bool, message: str) -> None:
        self._serial_connected = opened
        self._tab_cli.append_line(f"[SYS] {message}")
        if opened:
            port = str(self._com_combo.currentData() or "")
            self._ser_badge.set_level("ok", f"{port} 已开")
        else:
            if self._serial_worker is not None and not self._serial_worker.isRunning():
                self._stop_serial()
                return
            self._ser_badge.set_level("muted", "串口关闭")
        self._sync_cli_channel_hint()

    def _sync_cli_channel_hint(self) -> None:
        mock_active = self._modbus_worker is not None and self._modbus_worker.is_mock and self._modbus_connected
        port_info = str(self._com_combo.currentData() or "")
        self._tab_cli.set_channel_mode(
            mock_active=mock_active,
            serial_open=self._serial_connected,
            port_info=port_info,
        )

    def _on_cli_command(self, cmd: str) -> None:
        self._tab_cli.append_line(cmd, prefix="> ")
        if self._serial_worker is not None and self._serial_connected:
            self._serial_worker.send_command(cmd)
        elif self._modbus_worker is not None and self._modbus_worker.is_mock and self._modbus_connected:
            self._modbus_worker.enqueue_mock_cli(cmd)
        else:
            self._tab_cli.append_line("[提示] 未打开串口且未连接本地模拟设备，命令未发送。")

    # ==================== OTA 升级与 YMODEM 调度 ====================
    def _sync_ota_context(self) -> None:
        is_mock = bool(self._conn_mode_combo.currentData())
        mock_port = self._mock_ota_server.port if (is_mock and self._mock_ota_server) else None
        host = "127.0.0.1" if mock_port is not None else (self._ip_edit.text().strip() or DEFAULT_IP)
        com_port = str(self._com_combo.currentData() or "")
        self._tab_ota.set_target_context(
            host=host,
            com_port=com_port,
            is_mock=is_mock,
            modbus_connected=self._modbus_connected,
            mock_ota_port=mock_port,
        )

    def _resolve_ota_tcp_target(self, ui_port: int) -> tuple[str, int, float]:
        is_mock = bool(self._conn_mode_combo.currentData())
        if is_mock and self._mock_ota_server is not None:
            return "127.0.0.1", self._mock_ota_server.port, 0.25
        return self._ip_edit.text().strip() or DEFAULT_IP, ui_port, 2.0

    def _start_ota_worker(self, worker: OtaWorker, label: str) -> None:
        if self._ota_worker is not None:
            self._tab_ota.append_log("[提示] 已有 OTA 任务在执行或正在收尾，请稍候或先点击取消。")
            worker.deleteLater()
            return
        self._ota_worker = worker
        worker.log_message.connect(self._tab_ota.append_log)
        worker.progress_changed.connect(self._tab_ota.update_progress)
        worker.device_info_ready.connect(self._tab_ota.update_device_info)
        worker.finished_result.connect(self._on_ota_result)
        worker.finished.connect(self._on_ota_thread_finished)
        self._tab_ota.set_busy(True, label)
        worker.start()

    def _on_ota_eth_query(self, ota_port: int) -> None:
        host, port, _poll = self._resolve_ota_tcp_target(ota_port)
        worker = OtaWorker("eth_query", host=host, port=port, parent=self)
        self._start_ota_worker(worker, "正在查询设备状态...")

    def _on_ota_eth_upgrade(
        self, ota_port: int, ota_path: Path, auto_reboot: bool, wait_confirm: bool
    ) -> None:
        host, port, poll_s = self._resolve_ota_tcp_target(ota_port)
        worker = OtaWorker(
            "eth_upgrade",
            host=host,
            port=port,
            ota_path=ota_path,
            auto_reboot=auto_reboot,
            wait_confirm=wait_confirm,
            confirm_poll_interval_s=poll_s,
            parent=self,
        )
        self._start_ota_worker(worker, "正在推送以太网 OTA...")

    def _on_ota_eth_enter_boot(self, ota_port: int) -> None:
        host, port, _poll = self._resolve_ota_tcp_target(ota_port)
        worker = OtaWorker("eth_enter_boot", host=host, port=port, parent=self)
        self._start_ota_worker(worker, "正在切入 Bootloader...")

    def _on_ota_modbus_enter_boot(self) -> None:
        if self._modbus_worker is None or not self._modbus_connected:
            self._tab_ota.append_log("[提示] 未连接 Modbus TCP，无法写入 0x01F0。")
            return
        self._tab_ota.append_log("通过 Modbus TCP 写入 0x01F0 = 0xA55A，请求切入 Bootloader...")
        self._send_write_single(REG_OTA_CTRL, REG_OTA_MAGIC, "0x01F0 切入 Bootloader")

    def _on_ota_ymodem_flash(self, ota_path: Path, auto_menu_1: bool) -> None:
        com_port = str(self._com_combo.currentData() or "")
        if not com_port:
            self._tab_ota.append_log("[提示] 未选择目标串口 COM 口，请先在顶部连接栏选择。")
            return
        if self._ota_worker is not None:
            self._tab_ota.append_log("[提示] 已有 OTA 任务在执行或正在收尾。")
            return

        self._ymodem_locking_serial = True
        self._serial_reopen_after_ymodem = self._serial_worker is not None
        if self._serial_worker is not None:
            self._tab_ota.append_log(
                f"[SYS] 暂停 Tab 4 串口监视并释放 {com_port} 供 YMODEM-1K 独占..."
            )
            self._stop_serial()
        self._com_combo.setEnabled(False)
        self._btn_refresh_com.setEnabled(False)
        self._btn_serial.setEnabled(False)

        worker = OtaWorker(
            "ymodem_flash",
            ota_path=ota_path,
            serial_port=com_port,
            baudrate=115200,
            auto_menu_1=auto_menu_1,
            parent=self,
        )
        self._start_ota_worker(worker, f"YMODEM-1K ({com_port})...")

    def _on_ota_cancel(self) -> None:
        if self._ota_worker is not None and self._ota_worker.isRunning():
            self._tab_ota.append_log("正在请求取消当前 OTA 任务...")
            self._ota_worker.cancel()

    def _on_ota_result(self, ok: bool, message: str) -> None:
        if self.sender() is not self._ota_worker:
            return
        self._tab_ota.mark_finished(ok, message)
        self._sb_conn.setText(f"OTA: {message}")

    def _on_ota_thread_finished(self) -> None:
        sender = self.sender()
        if sender is not self._ota_worker:
            return
        worker = self._ota_worker
        self._ota_worker = None
        if worker is not None:
            worker.deleteLater()

        was_ymodem = self._ymodem_locking_serial
        reopen_serial = self._serial_reopen_after_ymodem
        self._ymodem_locking_serial = False
        self._serial_reopen_after_ymodem = False

        if was_ymodem:
            self._com_combo.setEnabled(True)
            self._btn_refresh_com.setEnabled(True)
            self._btn_serial.setEnabled(True)
            if reopen_serial:
                self._tab_ota.append_log("[SYS] YMODEM 结束，自动恢复 Tab 4 串口监视...")
                self._toggle_serial()

        self._tab_ota.set_busy(False)
        self._sync_ota_context()

    def _stop_ota_worker(self) -> None:
        worker = self._ota_worker
        if worker is None:
            return
        was_ymodem = self._ymodem_locking_serial
        self._serial_reopen_after_ymodem = False
        self._ymodem_locking_serial = False

        for sig in (
            worker.log_message,
            worker.progress_changed,
            worker.device_info_ready,
            worker.finished_result,
            worker.finished,
        ):
            try:
                sig.disconnect()
            except (RuntimeError, TypeError):
                pass

        worker.cancel()
        exited = worker.wait(5000)
        self._ota_worker = None
        if exited:
            worker.deleteLater()
        else:
            # 极端内核阻塞兜底：解除父子所有权并延迟到线程自然结束时再析构，防止 Qt 触发 abort
            worker.setParent(None)
            worker.finished.connect(worker.deleteLater)

        if was_ymodem and self._serial_worker is None:
            self._com_combo.setEnabled(True)
            self._btn_refresh_com.setEnabled(True)
            self._btn_serial.setEnabled(True)
        self._tab_ota.set_busy(False)

    def closeEvent(self, event: QCloseEvent) -> None:
        self._save_settings()
        self._tab_trend.stop_recording()
        self._stop_ota_worker()
        self._stop_serial()
        self._stop_modbus()
        super().closeEvent(event)
