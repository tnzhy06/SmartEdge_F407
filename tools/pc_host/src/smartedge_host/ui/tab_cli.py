"""Tab 4：USART1 串口 CLI 终端与故障注入演示台。"""

from __future__ import annotations

from datetime import datetime

from PySide6.QtCore import Qt, Signal
from PySide6.QtGui import QKeyEvent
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
    QPushButton,
    QScrollArea,
    QVBoxLayout,
    QWidget,
)

from .theme import COLOR_CYAN, TEXT_MUTED, TEXT_SECONDARY


class _HistoryLineEdit(QLineEdit):
    """支持上下键翻阅命令历史的输入框。"""

    def __init__(self, parent=None) -> None:
        super().__init__(parent)
        self._history: list[str] = []
        self._idx = 0

    def push_history(self, cmd: str) -> None:
        if cmd and (not self._history or self._history[-1] != cmd):
            self._history.append(cmd)
        self._idx = len(self._history)

    def keyPressEvent(self, event: QKeyEvent) -> None:
        if event.key() == Qt.Key.Key_Up and self._history:
            self._idx = max(0, self._idx - 1)
            self.setText(self._history[self._idx])
            return
        if event.key() == Qt.Key.Key_Down and self._history:
            self._idx = min(len(self._history), self._idx + 1)
            self.setText("" if self._idx == len(self._history) else self._history[self._idx])
            return
        super().keyPressEvent(event)


class CliTab(QWidget):
    """可视化故障注入演示快捷按钮 + 串口 CLI 收发控制台。"""

    command_submitted = Signal(str)

    def __init__(self, parent=None) -> None:
        super().__init__(parent)
        self._mock_mode = False
        self._build_ui()

    def _build_ui(self) -> None:
        root = QHBoxLayout(self)
        root.setContentsMargins(10, 10, 10, 10)
        root.setSpacing(10)

        # ==================== 左侧：可视化快捷演示面板 ====================
        scroll = QScrollArea()
        scroll.setWidgetResizable(True)
        scroll.setMinimumWidth(375)
        scroll.setMaximumWidth(400)
        scroll.setHorizontalScrollBarPolicy(Qt.ScrollBarPolicy.ScrollBarAlwaysOff)
        scroll.setFrameShape(QScrollArea.Shape.NoFrame)

        panel = QWidget()
        p_lay = QVBoxLayout(panel)
        p_lay.setContentsMargins(0, 0, 10, 0)
        p_lay.setSpacing(6)

        self._channel_hint = QLabel("通道提示：请在顶部栏打开串口 COM 口，或切换为“本地模拟”直接演示故障注入。")
        self._channel_hint.setWordWrap(True)
        self._channel_hint.setStyleSheet(f"color: {TEXT_SECONDARY}; font-size: 12px;")
        p_lay.addWidget(self._channel_hint)

        # 1. CAN 三类故障注入
        fault_grp = QGroupBox("CAN 故障注入演示 (FR-DIAG-001)")
        fg = QGridLayout(fault_grp)
        fg.setSpacing(6)
        self._add_cmd_btn(fg, 0, 0, "堵转 ON", "fault stall on", "OutlineDangerBtn")
        self._add_cmd_btn(fg, 0, 1, "堵转 OFF", "fault stall off")
        self._add_cmd_btn(fg, 1, 0, "命令超时 ON", "fault timeout on", "OutlineDangerBtn")
        self._add_cmd_btn(fg, 1, 1, "命令超时 OFF", "fault timeout off")
        self._add_cmd_btn(fg, 2, 0, "节点失联 ON", "fault offline on", "OutlineDangerBtn")
        self._add_cmd_btn(fg, 2, 1, "节点失联 OFF", "fault offline off")
        btn_clr = QPushButton("一键清除全部故障 (fault clear)")
        btn_clr.setObjectName("SuccessBtn")
        btn_clr.clicked.connect(lambda: self.command_submitted.emit("fault clear"))
        fg.addWidget(btn_clr, 3, 0, 1, 2)
        p_lay.addWidget(fault_grp)

        # 2. 模拟模式专属环境控制（仅模拟模式显示）
        self._mock_grp = QGroupBox("本地模拟专属测试")
        mg = QGridLayout(self._mock_grp)
        mg.setSpacing(6)
        self._add_cmd_btn(mg, 0, 0, "模拟升温 33°C", "temp 33.0")
        self._add_cmd_btn(mg, 0, 1, "模拟降温 24°C", "temp 24.0")
        self._add_cmd_btn(mg, 1, 0, "传感器断线 ON", "fault sensor on", "OutlineDangerBtn")
        self._add_cmd_btn(mg, 1, 1, "传感器断线 OFF", "fault sensor off")
        self._mock_grp.setVisible(False)
        p_lay.addWidget(self._mock_grp)

        # 3. 诊断与网络查询（全部保持极简中性白底）
        diag_grp = QGroupBox("系统与总线快捷诊断")
        dg = QGridLayout(diag_grp)
        dg.setSpacing(6)
        self._add_cmd_btn(dg, 0, 0, "系统状态 (status)", "status")
        self._add_cmd_btn(dg, 0, 1, "网络诊断 (net)", "net")
        self._add_cmd_btn(dg, 1, 0, "CAN/485 (bus)", "bus")
        self._add_cmd_btn(dg, 1, 1, "手动校时 (sntp)", "sntp sync")
        self._add_cmd_btn(dg, 2, 0, "触摸校准 (touch)", "touch cal")
        self._add_cmd_btn(dg, 2, 1, "保存配置 (save)", "cfg save")
        self._add_cmd_btn(dg, 3, 0, "OTA 状态 (ota)", "ota status")
        self._add_cmd_btn(dg, 3, 1, "日志状态 (log)", "log status")
        p_lay.addWidget(diag_grp)

        # 4. 高危复位与系统控制（统一轻量红框描边 + 二次确认）
        danger_grp = QGroupBox("高危操作（带二次确认）")
        dl = QVBoxLayout(danger_grp)
        dl.setSpacing(6)
        self._add_confirm_btn(dl, "恢复默认配置 (cfg reset)", "cfg reset", "将覆盖 Sector 11 掉电配置并恢复默认值，确认继续？", "OutlineDangerBtn")
        self._add_confirm_btn(dl, "软件复位设备 (reboot)", "reboot", "将立即软复位 STM32F407（网络连接会短暂中断），确认继续？", "OutlineDangerBtn")
        self._add_confirm_btn(dl, "看门狗卡死演示 (wdt hang)", "wdt hang control", "将在约 4 秒后触发硬件 IWDG 复位，确认继续？", "OutlineDangerBtn")
        self._add_confirm_btn(dl, "切入 Bootloader 菜单 (ota enter)", "ota enter", "将执行安全停机并重启进入 Bootloader 串口救砖菜单，确认继续？", "OutlineDangerBtn")
        p_lay.addWidget(danger_grp)
        p_lay.addStretch(1)

        scroll.setWidget(panel)
        root.addWidget(scroll)

        # ==================== 右侧：串口收发终端 ====================
        term_box = QVBoxLayout()
        term_box.setSpacing(6)

        t_bar = QHBoxLayout()
        t_bar.addWidget(QLabel("CLI 交互控制台 (USART1 115200-8N1)"))
        self._chk_ts = QCheckBox("显示接收时间戳")
        self._chk_ts.setChecked(True)
        btn_clear = QPushButton("清空输出")
        btn_clear.clicked.connect(lambda: self._console.clear())
        btn_export = QPushButton("导出日志")
        btn_export.clicked.connect(self._export_log)
        t_bar.addStretch(1)
        t_bar.addWidget(self._chk_ts)
        t_bar.addWidget(btn_clear)
        t_bar.addWidget(btn_export)
        term_box.addLayout(t_bar)

        self._console = QPlainTextEdit()
        self._console.setReadOnly(True)
        self._console.setMaximumBlockCount(3000)
        self._console.setStyleSheet(
            "font-family: 'Consolas', 'Cascadia Mono', monospace; font-size: 12px;"
        )
        term_box.addWidget(self._console, 1)

        in_row = QHBoxLayout()
        self._cmd_input = _HistoryLineEdit()
        self._cmd_input.setPlaceholderText("输入 CLI 命令回车发送（支持 ↑ / ↓ 翻阅历史，如 help / status / net）")
        self._cmd_input.returnPressed.connect(self._send_input)
        btn_send = QPushButton("发送命令")
        btn_send.setObjectName("PrimaryBtn")
        btn_send.clicked.connect(self._send_input)
        in_row.addWidget(self._cmd_input, 1)
        in_row.addWidget(btn_send)
        term_box.addLayout(in_row)

        root.addLayout(term_box, 1)

    def _add_cmd_btn(
        self, grid: QGridLayout, r: int, c: int, label: str, cmd: str, obj_name: str = ""
    ) -> None:
        btn = QPushButton(label)
        if obj_name:
            btn.setObjectName(obj_name)
        btn.clicked.connect(lambda: self.command_submitted.emit(cmd))
        grid.addWidget(btn, r, c)

    def _add_confirm_btn(
        self, layout: QVBoxLayout, label: str, cmd: str, confirm_msg: str, obj_name: str
    ) -> None:
        btn = QPushButton(label)
        btn.setObjectName(obj_name)

        def on_click() -> None:
            ans = QMessageBox.warning(
                self,
                "高危操作确认",
                confirm_msg,
                QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.Cancel,
                QMessageBox.StandardButton.Cancel,
            )
            if ans == QMessageBox.StandardButton.Yes:
                self.command_submitted.emit(cmd)

        btn.clicked.connect(on_click)
        layout.addWidget(btn)

    def set_channel_mode(self, *, mock_active: bool, serial_open: bool, port_info: str = "") -> None:
        self._mock_mode = mock_active
        self._mock_grp.setVisible(mock_active and not serial_open)
        if serial_open:
            self._channel_hint.setText(f"当前通道：真机串口 {port_info}（按需可在顶部随时关闭释放 COM 口）")
            self._channel_hint.setStyleSheet(f"color: {COLOR_CYAN}; font-size: 12px; font-weight: 600;")
        elif mock_active:
            self._channel_hint.setText("当前通道：本地模拟设备（按钮与命令将直接驱动 Mock 虚拟设备并同步到总览与曲线页）")
            self._channel_hint.setStyleSheet(f"color: {COLOR_CYAN}; font-size: 12px; font-weight: 600;")
        else:
            self._channel_hint.setText("当前未打开串口：请在顶部栏选择 COM 口点击“打开串口”，或切为“本地模拟”体验故障演示。")
            self._channel_hint.setStyleSheet(f"color: {TEXT_MUTED}; font-size: 12px;")

    def _send_input(self) -> None:
        cmd = self._cmd_input.text().strip()
        if not cmd:
            return
        self._cmd_input.push_history(cmd)
        self._cmd_input.clear()
        self.command_submitted.emit(cmd)

    def append_line(self, line: str, prefix: str = "") -> None:
        ts = f"[{datetime.now().strftime('%H:%M:%S')}] " if self._chk_ts.isChecked() else ""
        self._console.appendPlainText(f"{ts}{prefix}{line}")

    def _export_log(self) -> None:
        file_path, _ = QFileDialog.getSaveFileName(
            self,
            "导出控制台日志",
            f"smartedge_cli_{datetime.now().strftime('%Y%m%d_%H%M%S')}.log",
            "日志文件 (*.log *.txt)",
        )
        if not file_path:
            return
        try:
            with open(file_path, "w", encoding="utf-8") as fp:
                fp.write(self._console.toPlainText())
        except OSError as exc:
            QMessageBox.critical(self, "导出失败", f"无法写入日志文件：\n{exc}")
