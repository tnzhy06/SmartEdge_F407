"""Tab 5：OTA 固件升级（.ota 离线校验、以太网 TCP :5020 升级、Bootloader 切入与串口 YMODEM-1K）。"""

from __future__ import annotations

from datetime import datetime, timedelta, timezone
from pathlib import Path

from PySide6.QtCore import Qt, Signal
from PySide6.QtWidgets import (
    QCheckBox,
    QFileDialog,
    QGridLayout,
    QGroupBox,
    QHBoxLayout,
    QLabel,
    QLineEdit,
    QMessageBox,
    QPlainTextEdit,
    QProgressBar,
    QPushButton,
    QSpinBox,
    QVBoxLayout,
    QWidget,
)

from smartedge_host.protocol.models import (
    DEFAULT_OTA_PORT,
    OTA_MODBUS_STATUS_LABELS,
)
from smartedge_host.protocol.ota_protocol import (
    OtaDeviceInfo,
    OtaPackageInfo,
    parse_ota_bytes,
)
from .theme import TEXT_MUTED, TEXT_PRIMARY, TEXT_SECONDARY
from .widgets import StatusBadge


class OtaTab(QWidget):
    """集成 .ota 镜像校验、以太网 OTA 推送与串口 YMODEM-1K 救砖的统一升级工作台。"""

    eth_query_requested = Signal(int)  # ota_port
    eth_upgrade_requested = Signal(int, object, bool, bool)  # port, Path, auto_reboot, wait_confirm
    eth_enter_boot_requested = Signal(int)  # ota_port
    modbus_enter_boot_requested = Signal()
    ymodem_flash_requested = Signal(object, bool)  # Path, auto_menu_1
    cancel_requested = Signal()

    def __init__(self, parent=None) -> None:
        super().__init__(parent)
        self._ota_path: Path | None = None
        self._pkg_info: OtaPackageInfo | None = None
        self._busy = False
        self._is_mock = False
        self._modbus_connected = False
        self._host = ""
        self._mock_ota_port: int | None = None
        self._com_port = ""
        self._build_ui()
        self._refresh_button_states()

    def _build_ui(self) -> None:
        root = QVBoxLayout(self)
        root.setContentsMargins(10, 10, 10, 10)
        root.setSpacing(8)

        # ==================== 顶部两列：镜像选择 + 设备状态 ====================
        top_row = QHBoxLayout()
        top_row.setSpacing(10)

        # 左上：.ota 固件包离线校验
        pkg_grp = QGroupBox("1. 固件镜像选择与离线完整性校验 (.ota)")
        pkg_lay = QVBoxLayout(pkg_grp)
        pkg_lay.setSpacing(8)

        file_row = QHBoxLayout()
        self._path_edit = QLineEdit()
        self._path_edit.setReadOnly(True)
        self._path_edit.setPlaceholderText("请选择 tools/ota_pack.py 生成的 *.ota 固件包...")
        self._btn_browse = QPushButton("选择 .ota 文件")
        self._btn_browse.clicked.connect(self._on_browse_clicked)
        self._pkg_badge = StatusBadge("未选择文件")
        file_row.addWidget(self._path_edit, 1)
        file_row.addWidget(self._btn_browse)
        file_row.addWidget(self._pkg_badge)
        pkg_lay.addLayout(file_row)

        pkg_grid = QGridLayout()
        pkg_grid.setHorizontalSpacing(10)
        pkg_grid.setVerticalSpacing(5)
        self._lbl_pkg_ver = self._make_val_label()
        self._lbl_pkg_size = self._make_val_label()
        self._lbl_pkg_vec = self._make_val_label()
        self._lbl_pkg_hash = self._make_val_label()
        self._lbl_pkg_time = self._make_val_label()
        self._add_kv_row(pkg_grid, 0, "版本 / Git:", self._lbl_pkg_ver)
        self._add_kv_row(pkg_grid, 1, "包体尺寸:", self._lbl_pkg_size)
        self._add_kv_row(pkg_grid, 2, "向量表入口:", self._lbl_pkg_vec)
        self._add_kv_row(pkg_grid, 3, "SHA256 / CRC:", self._lbl_pkg_hash)
        self._add_kv_row(pkg_grid, 4, "构建时间:", self._lbl_pkg_time)
        pkg_grid.setColumnStretch(1, 1)
        pkg_lay.addLayout(pkg_grid)
        top_row.addWidget(pkg_grp, 1)

        # 右上：目标设备实时 OTA 状态
        dev_grp = QGroupBox("2. 目标设备实时 OTA 状态 (TCP :5020)")
        dev_lay = QVBoxLayout(dev_grp)
        dev_lay.setSpacing(8)

        dev_hdr = QHBoxLayout()
        self._lbl_target_hint = QLabel("目标地址: --")
        self._lbl_target_hint.setStyleSheet(f"color: {TEXT_SECONDARY}; font-weight: 600;")
        self._dev_badge = StatusBadge("未查询")
        self._btn_query = QPushButton("查询设备 (:5020)")
        self._btn_query.clicked.connect(self._on_query_clicked)
        dev_hdr.addWidget(self._lbl_target_hint, 1)
        dev_hdr.addWidget(self._dev_badge)
        dev_hdr.addWidget(self._btn_query)
        dev_lay.addLayout(dev_hdr)

        dev_grid = QGridLayout()
        dev_grid.setHorizontalSpacing(10)
        dev_grid.setVerticalSpacing(5)
        self._lbl_dev_ver = self._make_val_label()
        self._lbl_dev_meta = self._make_val_label()
        self._lbl_dev_owner = self._make_val_label()
        self._lbl_dev_mb = self._make_val_label()
        self._lbl_dev_git = self._make_val_label()
        self._add_kv_row(dev_grid, 0, "运行版本 / 模式:", self._lbl_dev_ver)
        self._add_kv_row(dev_grid, 1, "元数据状态:", self._lbl_dev_meta)
        self._add_kv_row(dev_grid, 2, "来源 / 独占锁:", self._lbl_dev_owner)
        self._add_kv_row(dev_grid, 3, "0x01F0 状态字:", self._lbl_dev_mb)
        self._add_kv_row(dev_grid, 4, "运行 Git / Uptime:", self._lbl_dev_git)
        dev_grid.setColumnStretch(1, 1)
        dev_lay.addLayout(dev_grid)
        top_row.addWidget(dev_grp, 1)

        root.addLayout(top_row)

        # ==================== 中部两列：以太网 OTA + 串口 YMODEM ====================
        mid_row = QHBoxLayout()
        mid_row.setSpacing(10)

        # 左中：以太网 TCP :5020 OTA
        eth_grp = QGroupBox("3A. 以太网 OTA 远程升级 (TCP :5020)")
        eth_lay = QVBoxLayout(eth_grp)
        eth_lay.setSpacing(8)

        eth_opt = QHBoxLayout()
        eth_opt.addWidget(QLabel("OTA 端口:"))
        self._ota_port_spin = QSpinBox()
        self._ota_port_spin.setRange(1, 65535)
        self._ota_port_spin.setValue(DEFAULT_OTA_PORT)
        self._ota_port_spin.setMinimumWidth(94)
        self._ota_port_spin.setMaximumWidth(104)
        self._ota_port_spin.valueChanged.connect(lambda _v: self._update_target_hint())
        eth_opt.addWidget(self._ota_port_spin)

        self._chk_auto_reboot = QCheckBox("升级后自动重启安装")
        self._chk_auto_reboot.setChecked(True)
        self._chk_auto_reboot.toggled.connect(self._on_auto_reboot_toggled)
        eth_opt.addWidget(self._chk_auto_reboot)

        self._chk_wait_confirm = QCheckBox("等待 15 s 试运行确认")
        self._chk_wait_confirm.setChecked(True)
        eth_opt.addWidget(self._chk_wait_confirm)
        eth_opt.addStretch(1)
        eth_lay.addLayout(eth_opt)

        eth_btns = QHBoxLayout()
        self._btn_eth_upgrade = QPushButton("开始以太网 OTA 升级")
        self._btn_eth_upgrade.setObjectName("PrimaryBtn")
        self._btn_eth_upgrade.clicked.connect(self._on_eth_upgrade_clicked)
        self._btn_cancel = QPushButton("取消任务")
        self._btn_cancel.setObjectName("DangerBtn")
        self._btn_cancel.clicked.connect(self.cancel_requested.emit)
        eth_btns.addWidget(self._btn_eth_upgrade, 2)
        eth_btns.addWidget(self._btn_cancel, 1)
        eth_lay.addLayout(eth_btns)

        eth_hint = QLabel(
            "流程：预检 512 B 镜像头 -> 1 KB 分片写入 Slot B -> 全量 SHA-256 核验 -> "
            "提交 PENDING_INSTALL -> Bootloader 搬运安装 -> 15 s 稳定自动确认"
            "（3 次未确认自动转入 RECOVERY 串口救砖菜单防变砖）。"
        )
        eth_hint.setWordWrap(True)
        eth_hint.setStyleSheet(f"color: {TEXT_MUTED}; font-size: 11px;")
        eth_lay.addWidget(eth_hint)
        mid_row.addWidget(eth_grp, 1)

        # 右中：Bootloader 切入与串口 YMODEM-1K 救砖
        ym_grp = QGroupBox("3B. Bootloader 切入与串口 YMODEM-1K 救砖 (USART1 115200)")
        ym_lay = QVBoxLayout(ym_grp)
        ym_lay.setSpacing(8)

        ym_opt = QHBoxLayout()
        self._lbl_com_hint = QLabel("串口: 未选择 COM 口（请在顶部连接栏选择）")
        self._lbl_com_hint.setStyleSheet(f"color: {TEXT_SECONDARY}; font-weight: 600;")
        self._chk_auto_menu = QCheckBox("检测到菜单自动发 '1'")
        self._chk_auto_menu.setChecked(True)
        ym_opt.addWidget(self._lbl_com_hint, 1)
        ym_opt.addWidget(self._chk_auto_menu)
        ym_lay.addLayout(ym_opt)

        boot_btns = QHBoxLayout()
        self._btn_modbus_boot = QPushButton("Modbus 0x01F0 切入 Bootloader")
        self._btn_modbus_boot.setObjectName("OutlineDangerBtn")
        self._btn_modbus_boot.clicked.connect(self._on_modbus_boot_clicked)
        self._btn_eth_boot = QPushButton("TCP :5020 切入 Bootloader")
        self._btn_eth_boot.setObjectName("OutlineDangerBtn")
        self._btn_eth_boot.clicked.connect(self._on_eth_boot_clicked)
        boot_btns.addWidget(self._btn_modbus_boot)
        boot_btns.addWidget(self._btn_eth_boot)
        ym_lay.addLayout(boot_btns)

        self._btn_ymodem = QPushButton("开始串口 YMODEM-1K 刷机")
        self._btn_ymodem.setObjectName("PrimaryBtn")
        self._btn_ymodem.clicked.connect(self._on_ymodem_clicked)
        ym_lay.addWidget(self._btn_ymodem)

        ym_hint = QLabel(
            "说明：刷机期间自动暂停 Tab 4 串口监视并独占释放后的 COM 口，完成后自动恢复；"
            "离线升级可将 .ota 改名为 TF 卡 0:/ota/app.bin（升级后归档为 0:/ota/app.bak）。"
        )
        ym_hint.setWordWrap(True)
        ym_hint.setStyleSheet(f"color: {TEXT_MUTED}; font-size: 11px;")
        ym_lay.addWidget(ym_hint)
        mid_row.addWidget(ym_grp, 1)

        root.addLayout(mid_row)

        # ==================== 底部：进度条与实时升级日志 ====================
        log_grp = QGroupBox("4. 升级进度与实时通信日志")
        log_lay = QVBoxLayout(log_grp)
        log_lay.setSpacing(6)

        prog_row = QHBoxLayout()
        self._progress = QProgressBar()
        self._progress.setRange(0, 1000)
        self._progress.setValue(0)
        self._progress.setFormat("%p%")
        self._lbl_speed = QLabel("0 / 0 B | 0.0 KB/s")
        self._lbl_speed.setStyleSheet(
            f"color: {TEXT_SECONDARY}; font-family: 'Consolas', monospace; min-width: 190px;"
        )
        self._lbl_speed.setAlignment(Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter)
        self._btn_clear_log = QPushButton("清空日志")
        self._btn_clear_log.clicked.connect(self._clear_log)
        prog_row.addWidget(self._progress, 1)
        prog_row.addWidget(self._lbl_speed)
        prog_row.addWidget(self._btn_clear_log)
        log_lay.addLayout(prog_row)

        self._log_view = QPlainTextEdit()
        self._log_view.setReadOnly(True)
        self._log_view.setMaximumBlockCount(1000)
        self._log_view.setStyleSheet("font-family: 'Consolas', 'Courier New', monospace; font-size: 12px;")
        log_lay.addWidget(self._log_view, 1)

        root.addWidget(log_grp, 1)

    @staticmethod
    def _make_val_label(text: str = "--") -> QLabel:
        lbl = QLabel(text)
        lbl.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
        lbl.setStyleSheet(
            f"color: {TEXT_PRIMARY}; font-family: 'Consolas', 'Microsoft YaHei UI', monospace;"
        )
        return lbl

    @staticmethod
    def _add_kv_row(grid: QGridLayout, row: int, key: str, val_lbl: QLabel) -> None:
        k_lbl = QLabel(key)
        k_lbl.setStyleSheet(f"color: {TEXT_SECONDARY}; font-weight: 600;")
        grid.addWidget(k_lbl, row, 0)
        grid.addWidget(val_lbl, row, 1)

    def _on_browse_clicked(self) -> None:
        start_dir = str(self._ota_path.parent) if self._ota_path else ""
        file_path, _ = QFileDialog.getOpenFileName(
            self,
            "选择 SmartEdge_F407 OTA 固件包",
            start_dir,
            "OTA 固件包 (*.ota);;所有文件 (*.*)",
        )
        if file_path:
            self.load_ota_file(Path(file_path))

    def load_ota_file(self, path: Path) -> bool:
        """加载并离线校验 .ota 固件包，刷新镜像摘要卡片。"""
        self._path_edit.setText(str(path))
        try:
            raw = path.read_bytes()
            info = parse_ota_bytes(raw)
        except Exception as exc:
            self._ota_path = None
            self._pkg_info = None
            self._pkg_badge.set_level("error", "校验失败")
            self._lbl_pkg_ver.setText(f"无效镜像：{exc}")
            self._lbl_pkg_size.setText("--")
            self._lbl_pkg_vec.setText("--")
            self._lbl_pkg_hash.setText("--")
            self._lbl_pkg_time.setText("--")
            self.append_log(f"[包校验失败] {path.name}: {exc}")
            self._refresh_button_states()
            return False

        self._ota_path = path
        self._pkg_info = info
        self._pkg_badge.set_level("ok", f"v{info.version} 就绪")
        git_txt = info.git_rev or "n/a"
        self._lbl_pkg_ver.setText(f"v{info.version}  (git: {git_txt})")
        self._lbl_pkg_size.setText(
            f"{info.total_size:,} B（载荷 {info.image_size:,} B，槽位余量 "
            f"{info.slot_free_bytes / 1024.0:.1f} KB）"
        )
        self._lbl_pkg_vec.setText(
            f"MSP=0x{info.msp:08X} | Reset=0x{info.reset_handler:08X}"
        )
        self._lbl_pkg_hash.setText(
            f"{info.image_sha256[:24]}... | CRC32=0x{info.image_crc32:08X}"
        )
        if info.build_timestamp > 0:
            tz8 = timezone(timedelta(hours=8))
            dt_str = datetime.fromtimestamp(info.build_timestamp, tz=tz8).strftime(
                "%Y-%m-%d %H:%M:%S (UTC+8)"
            )
            self._lbl_pkg_time.setText(dt_str)
        else:
            self._lbl_pkg_time.setText("--")
        self.append_log(
            f"[镜像就绪] {path.name} -> v{info.version}, {info.total_size} B, "
            f"SHA256={info.image_sha256[:16]}..."
        )
        self._refresh_button_states()
        return True

    def set_target_context(
        self,
        *,
        host: str,
        com_port: str,
        is_mock: bool,
        modbus_connected: bool,
        mock_ota_port: int | None = None,
    ) -> None:
        """同步主窗口顶部栏的当前连接模式、目标 IP/Mock 端口与 COM 口。"""
        self._host = host
        self._com_port = com_port
        self._is_mock = is_mock
        self._modbus_connected = modbus_connected
        self._mock_ota_port = mock_ota_port
        self._update_target_hint()
        if com_port:
            self._lbl_com_hint.setText(f"串口目标: {com_port} (115200-8N1)")
        else:
            self._lbl_com_hint.setText("串口目标: 未选择 COM 口（请在顶部连接栏刷新选择）")
        self._refresh_button_states()

    def _update_target_hint(self) -> None:
        if self._is_mock:
            if self._mock_ota_port is not None:
                self._lbl_target_hint.setText(
                    f"目标: Mock 本地环回 127.0.0.1:{self._mock_ota_port}"
                )
            else:
                self._lbl_target_hint.setText("目标: Mock 模式（请先点击顶部“连接设备”）")
        else:
            self._lbl_target_hint.setText(
                f"目标: {self._host or '--'}:{self._ota_port_spin.value()}"
            )

    def update_device_info(self, info: OtaDeviceInfo) -> None:
        """将 CMD_QUERY 返回的设备状态刷新到状态卡片。"""
        mode_str = "OTA-SLOT-A" if info.is_ota_build else "SINGLE-APP"
        self._lbl_dev_ver.setText(f"v{info.version}  [{mode_str}]")
        self._lbl_dev_meta.setText(
            f"{info.meta_state_str}  (seq={info.meta_seq}, 试启={info.boot_attempts}/3)"
        )
        self._lbl_dev_owner.setText(
            f"上次来源={info.last_source_str} | 会话锁={info.active_owner_str}"
        )
        mb_label = OTA_MODBUS_STATUS_LABELS.get(info.modbus_status, f"未知 ({info.modbus_status})")
        self._lbl_dev_mb.setText(mb_label)
        self._lbl_dev_git.setText(f"git={info.git_rev or 'n/a'} | Uptime={info.uptime_sec} s")

        if not info.is_ota_build:
            self._dev_badge.set_level("warn", "单工程固件")
        elif info.meta_state_str == "CONFIRMED":
            self._dev_badge.set_level("ok", f"v{info.version} 已确认")
        elif info.meta_state_str == "TRIAL_BOOT":
            self._dev_badge.set_level("info", f"v{info.version} 试运行")
        elif info.meta_state_str == "PENDING_INSTALL":
            self._dev_badge.set_level("info", "待重启安装")
        else:
            self._dev_badge.set_level("warn", info.meta_state_str)

    def set_busy(self, busy: bool, status_text: str = "") -> None:
        """切换 OTA 任务忙状态并联动锁定/解锁各交互控件。"""
        self._busy = busy
        if busy:
            self._progress.setValue(0)
            self._lbl_speed.setText(status_text or "任务执行中...")
        self._refresh_button_states()

    def update_progress(self, sent_bytes: int, total_bytes: int, speed_kbps: float) -> None:
        if total_bytes > 0:
            val = min(1000, int(sent_bytes * 1000 / total_bytes))
            self._progress.setValue(val)
        self._lbl_speed.setText(f"{sent_bytes:,} / {total_bytes:,} B | {speed_kbps:.1f} KB/s")

    def mark_finished(self, ok: bool, message: str) -> None:
        if ok and self._progress.value() > 0:
            self._progress.setValue(1000)
        self.append_log(f"[{'完成' if ok else '失败'}] {message}")

    def append_log(self, message: str) -> None:
        ts = datetime.now().strftime("%H:%M:%S")
        self._log_view.appendPlainText(f"[{ts}] {message}")

    def _clear_log(self) -> None:
        self._log_view.clear()

    def _on_auto_reboot_toggled(self, checked: bool) -> None:
        if not checked:
            self._chk_wait_confirm.setChecked(False)
        self._refresh_button_states()

    def _refresh_button_states(self) -> None:
        busy = self._busy
        pkg_ok = self._pkg_info is not None and self._ota_path is not None
        eth_reachable = (not self._is_mock) or (self._mock_ota_port is not None)

        self._btn_browse.setEnabled(not busy)
        self._ota_port_spin.setEnabled(not busy and not self._is_mock)
        self._chk_auto_reboot.setEnabled(not busy)
        self._chk_wait_confirm.setEnabled(not busy and self._chk_auto_reboot.isChecked())
        self._chk_auto_menu.setEnabled(not busy)

        self._btn_query.setEnabled(not busy and eth_reachable)
        self._btn_eth_upgrade.setEnabled(not busy and pkg_ok and eth_reachable)
        self._btn_eth_boot.setEnabled(not busy and eth_reachable)
        self._btn_modbus_boot.setEnabled(not busy and self._modbus_connected)
        self._btn_ymodem.setEnabled(not busy and pkg_ok and bool(self._com_port))
        self._btn_cancel.setEnabled(busy)

    def _on_query_clicked(self) -> None:
        self.eth_query_requested.emit(self._ota_port_spin.value())

    def _on_eth_upgrade_clicked(self) -> None:
        if self._ota_path is None:
            return
        self.eth_upgrade_requested.emit(
            self._ota_port_spin.value(),
            self._ota_path,
            self._chk_auto_reboot.isChecked(),
            self._chk_wait_confirm.isChecked(),
        )

    def _on_eth_boot_clicked(self) -> None:
        ans = QMessageBox.question(
            self,
            "确认切入 Bootloader",
            "将通过 TCP :5020 指令使目标设备安全停机并重启进入 Bootloader 串口救砖菜单。\n"
            "确认继续？",
            QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.No,
            QMessageBox.StandardButton.No,
        )
        if ans == QMessageBox.StandardButton.Yes:
            self.eth_enter_boot_requested.emit(self._ota_port_spin.value())

    def _on_modbus_boot_clicked(self) -> None:
        ans = QMessageBox.question(
            self,
            "确认写入 Modbus 0x01F0",
            "将通过 Modbus TCP 写入寄存器 0x01F0 = 0xA55A，使设备在 200 ms 后停机并进入\n"
            "Bootloader 串口 YMODEM 菜单（单工程固件将返回异常码 0x04）。\n确认继续？",
            QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.No,
            QMessageBox.StandardButton.No,
        )
        if ans == QMessageBox.StandardButton.Yes:
            self.modbus_enter_boot_requested.emit()

    def _on_ymodem_clicked(self) -> None:
        if self._ota_path is None:
            return
        self.ymodem_flash_requested.emit(self._ota_path, self._chk_auto_menu.isChecked())
