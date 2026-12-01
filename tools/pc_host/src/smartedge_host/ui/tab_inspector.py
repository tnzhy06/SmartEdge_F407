"""Tab 3：Modbus TCP 协议监视、手动发包调试与 10 项一键自动化验收台。"""

from __future__ import annotations

from PySide6.QtCore import Qt, Signal
from PySide6.QtGui import QColor
from PySide6.QtWidgets import (
    QCheckBox,
    QComboBox,
    QGroupBox,
    QHBoxLayout,
    QHeaderView,
    QLabel,
    QLineEdit,
    QPushButton,
    QSplitter,
    QTableWidget,
    QTableWidgetItem,
    QVBoxLayout,
    QWidget,
)

from smartedge_host.protocol.models import DeviceSnapshot, FrameTrace, SelfTestItem
from .theme import COLOR_CYAN, COLOR_GREEN, COLOR_RED, TEXT_SECONDARY
from .widgets import StatusBadge

_REG_ROWS: list[tuple[int, str]] = [
    (0x0000, "实时温度 (0.1 °C, int16)"),
    (0x0001, "实时湿度 (0.1 %RH, uint16)"),
    (0x0002, "系统状态标志位图"),
    (0x0003, "当前风扇运行状态"),
    (0x0004, "当前生效目标转速 (RPM)"),
    (0x0005, "CAN2 反馈实测转速 (RPM)"),
    (0x0006, "综合故障位掩码"),
    (0x0007, "上次系统复位原因"),
    (0x0008, "运行时间 Uptime 高 16 位"),
    (0x0009, "运行时间 Uptime 低 16 位"),
    (0x000A, "RTC 本地时间戳高 16 位"),
    (0x000B, "RTC 本地时间戳低 16 位"),
    (0x0100, "控制模式 (0=自动 1=手动)"),
    (0x0101, "手动启停 (0=停 1=启)"),
    (0x0102, "手动目标转速 (800..3000)"),
    (0x0103, "启动温度阈值 T_start (0.1 °C)"),
    (0x0104, "停止温度阈值 T_stop (0.1 °C)"),
    (0x0105, "屏幕背光亮度 (10..100%)"),
    (0x01F0, "OTA 状态/控制字 (读 0..4 / 写 0xA55A)"),
]


class InspectorTab(QWidget):
    """寄存器原始表、手动发包调试、10 项协议自动验收与实时报文抓包页。"""

    manual_op_requested = Signal(int, int, int, object)  # fc, addr, qty_or_val, multi_vals
    selftest_requested = Signal()

    def __init__(self, parent=None) -> None:
        super().__init__(parent)
        self._max_trace_rows = 500
        self._build_ui()

    def _build_ui(self) -> None:
        root = QVBoxLayout(self)
        root.setContentsMargins(10, 10, 10, 10)
        root.setSpacing(8)

        v_split = QSplitter(Qt.Orientation.Vertical)

        # ==================== 上半区：寄存器表 + 调试/自检 ====================
        top_split = QSplitter(Qt.Orientation.Horizontal)

        # 左侧：19 行原始寄存器表
        reg_grp = QGroupBox("固件寄存器实时原始表 (SRS 4.4 节)")
        reg_lay = QVBoxLayout(reg_grp)
        self._reg_table = QTableWidget(len(_REG_ROWS), 5)
        self._reg_table.setHorizontalHeaderLabels(["地址", "名称", "十进制", "十六进制", "解码值"])
        self._reg_table.setAlternatingRowColors(True)
        self._reg_table.verticalHeader().setVisible(False)
        self._reg_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        self._reg_table.setSelectionBehavior(QTableWidget.SelectionBehavior.SelectRows)
        hdr = self._reg_table.horizontalHeader()
        hdr.setSectionResizeMode(0, QHeaderView.ResizeMode.ResizeToContents)
        hdr.setSectionResizeMode(1, QHeaderView.ResizeMode.Stretch)
        hdr.setSectionResizeMode(2, QHeaderView.ResizeMode.ResizeToContents)
        hdr.setSectionResizeMode(3, QHeaderView.ResizeMode.ResizeToContents)
        hdr.setSectionResizeMode(4, QHeaderView.ResizeMode.Stretch)
        for row, (addr, name) in enumerate(_REG_ROWS):
            self._reg_table.setItem(row, 0, QTableWidgetItem(f"0x{addr:04X}"))
            self._reg_table.setItem(row, 1, QTableWidgetItem(name))
            for c in range(2, 5):
                self._reg_table.setItem(row, c, QTableWidgetItem("--"))
        reg_lay.addWidget(self._reg_table)
        top_split.addWidget(reg_grp)

        # 右侧：手动发包 + 一键 10 项自检
        right_box = QWidget()
        right_lay = QVBoxLayout(right_box)
        right_lay.setContentsMargins(0, 0, 0, 0)
        right_lay.setSpacing(8)

        # 手动发包
        man_grp = QGroupBox("手动单帧 Modbus TCP 调试")
        man_lay = QVBoxLayout(man_grp)
        form_row = QHBoxLayout()
        self._fc_combo = QComboBox()
        self._fc_combo.addItem("0x04 读输入", 0x04)
        self._fc_combo.addItem("0x03 读保持", 0x03)
        self._fc_combo.addItem("0x06 写单寄存器", 0x06)
        self._fc_combo.addItem("0x10 批量写", 0x10)
        self._addr_edit = QLineEdit("0x0100")
        self._addr_edit.setMaximumWidth(86)
        self._addr_edit.setPlaceholderText("地址(Hex)")
        self._val_edit = QLineEdit("6")
        self._val_edit.setPlaceholderText("数量 或 写入值(逗号分隔,支持0x)")
        self._btn_send_raw = QPushButton("发送")
        self._btn_send_raw.setObjectName("PrimaryBtn")
        self._btn_send_raw.clicked.connect(self._on_send_manual)

        form_row.addWidget(self._fc_combo)
        form_row.addWidget(QLabel("起始地址:"))
        form_row.addWidget(self._addr_edit)
        form_row.addWidget(QLabel("数量/值:"))
        form_row.addWidget(self._val_edit, 1)
        form_row.addWidget(self._btn_send_raw)
        man_lay.addLayout(form_row)

        self._manual_res_lbl = QLabel("支持输入十六进制（如 0xA55A）或逗号分隔批量值（如 290,260）。")
        self._manual_res_lbl.setWordWrap(True)
        self._manual_res_lbl.setStyleSheet(f"color: {TEXT_SECONDARY}; font-size: 12px;")
        man_lay.addWidget(self._manual_res_lbl)
        right_lay.addWidget(man_grp)

        # 10 项自动化协议自检
        st_grp = QGroupBox("Modbus TCP 10 项一键自动化验收（自动恢复原参数）")
        st_lay = QVBoxLayout(st_grp)
        st_bar = QHBoxLayout()
        self._btn_selftest = QPushButton("运行 10 项协议自检")
        self._btn_selftest.setObjectName("SuccessBtn")
        self._btn_selftest.clicked.connect(self._on_run_selftest)
        self._selftest_badge = StatusBadge("未运行")
        st_bar.addWidget(self._btn_selftest)
        st_bar.addWidget(self._selftest_badge)
        st_bar.addStretch(1)
        st_lay.addLayout(st_bar)

        self._st_table = QTableWidget(0, 4)
        self._st_table.setHorizontalHeaderLabels(["#", "验收项", "结果", "实际反馈"])
        self._st_table.setAlternatingRowColors(True)
        self._st_table.verticalHeader().setVisible(False)
        self._st_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        st_hdr = self._st_table.horizontalHeader()
        st_hdr.setSectionResizeMode(0, QHeaderView.ResizeMode.ResizeToContents)
        st_hdr.setSectionResizeMode(1, QHeaderView.ResizeMode.Stretch)
        st_hdr.setSectionResizeMode(2, QHeaderView.ResizeMode.ResizeToContents)
        st_hdr.setSectionResizeMode(3, QHeaderView.ResizeMode.Stretch)
        st_lay.addWidget(self._st_table)
        right_lay.addWidget(st_grp, 1)

        top_split.addWidget(right_box)
        top_split.setSizes([520, 560])
        v_split.addWidget(top_split)

        # ==================== 下半区：实时报文抓包 ====================
        trace_grp = QGroupBox("实时原始报文监视器（MBAP + PDU Hex）")
        trace_lay = QVBoxLayout(trace_grp)

        tr_bar = QHBoxLayout()
        self._chk_only_write_err = QCheckBox("仅显示写操作与异常帧")
        self._chk_only_write_err.setChecked(False)
        self._chk_autoscroll = QCheckBox("自动滚动到底部")
        self._chk_autoscroll.setChecked(True)
        self._btn_clear_trace = QPushButton("清空抓包")
        self._btn_clear_trace.clicked.connect(lambda: self._trace_table.setRowCount(0))
        tr_bar.addWidget(self._chk_only_write_err)
        tr_bar.addWidget(self._chk_autoscroll)
        tr_bar.addStretch(1)
        tr_bar.addWidget(self._btn_clear_trace)
        trace_lay.addLayout(tr_bar)

        self._trace_table = QTableWidget(0, 7)
        self._trace_table.setHorizontalHeaderLabels(
            ["时间", "TxID", "FC", "状态 / RTT", "摘要", "TX Hex", "RX Hex"]
        )
        self._trace_table.setAlternatingRowColors(True)
        self._trace_table.verticalHeader().setVisible(False)
        self._trace_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        tr_hdr = self._trace_table.horizontalHeader()
        for col in (0, 1, 2, 3):
            tr_hdr.setSectionResizeMode(col, QHeaderView.ResizeMode.ResizeToContents)
        tr_hdr.setSectionResizeMode(4, QHeaderView.ResizeMode.Stretch)
        tr_hdr.setSectionResizeMode(5, QHeaderView.ResizeMode.Stretch)
        tr_hdr.setSectionResizeMode(6, QHeaderView.ResizeMode.Stretch)
        trace_lay.addWidget(self._trace_table)

        v_split.addWidget(trace_grp)
        v_split.setSizes([430, 260])
        root.addWidget(v_split)

        self.set_actions_enabled(False)

    def set_actions_enabled(self, enabled: bool) -> None:
        self._btn_send_raw.setEnabled(enabled)
        self._btn_selftest.setEnabled(enabled)

    def _on_send_manual(self) -> None:
        fc = int(self._fc_combo.currentData())
        try:
            addr = int(self._addr_edit.text().strip(), 0)
            if not (0 <= addr <= 0xFFFF):
                raise ValueError("地址超出 0..0xFFFF")
            raw_tokens = [tok.strip() for tok in self._val_edit.text().split(",") if tok.strip()]
            if not raw_tokens:
                raise ValueError("请输入数量或数值")
            vals = [int(tok, 0) & 0xFFFF for tok in raw_tokens]
        except ValueError as exc:
            self.show_manual_result(False, f"输入格式错误: {exc}")
            return

        if fc == 0x10:
            self.manual_op_requested.emit(fc, addr, len(vals), vals)
        else:
            self.manual_op_requested.emit(fc, addr, vals[0], None)

    def _on_run_selftest(self) -> None:
        self._btn_selftest.setEnabled(False)
        self._selftest_badge.set_level("info", "运行中...")
        self._st_table.setRowCount(0)
        self.selftest_requested.emit()

    def show_manual_result(self, ok: bool, text: str) -> None:
        self._manual_res_lbl.setText(text)
        self._manual_res_lbl.setStyleSheet(
            f"color: {COLOR_GREEN if ok else COLOR_RED}; font-size: 12px; font-weight: 600;"
        )

    def show_selftest_results(self, items: list[SelfTestItem]) -> None:
        self._btn_selftest.setEnabled(True)
        self._st_table.setRowCount(len(items))
        passed_cnt = sum(1 for item in items if item.passed)
        total = len(items)
        all_ok = total > 0 and passed_cnt == total
        self._selftest_badge.set_level(
            "ok" if all_ok else "error", f"{passed_cnt}/{total} {'PASS' if all_ok else 'FAIL'}"
        )

        for row, item in enumerate(items):
            self._st_table.setItem(row, 0, QTableWidgetItem(str(item.index)))
            self._st_table.setItem(row, 1, QTableWidgetItem(item.name))
            st_item = QTableWidgetItem("PASS" if item.passed else "FAIL")
            st_item.setForeground(QColor(COLOR_GREEN if item.passed else COLOR_RED))
            self._st_table.setItem(row, 2, st_item)
            actual_txt = f"{item.actual} ({item.detail})" if item.detail else item.actual
            self._st_table.setItem(row, 3, QTableWidgetItem(actual_txt))

    def update_snapshot(self, snap: DeviceSnapshot) -> None:
        decoded_map = {
            0x0000: f"{snap.temp_c:.1f} °C",
            0x0001: f"{snap.humi_rh:.1f} %RH",
            0x0002: f"0b{int(snap.status_flags):04b}",
            0x0003: snap.fan_state.label,
            0x0004: f"{snap.target_rpm} RPM",
            0x0005: f"{snap.actual_rpm} RPM",
            0x0006: ", ".join(snap.fault_mask.active_labels()) or "无故障",
            0x0007: snap.reset_reason.label,
            0x0008: f"Uptime={snap.uptime_sec} s",
            0x0009: f"Uptime={snap.uptime_sec} s",
            0x000A: snap.device_rtc_str,
            0x000B: snap.device_rtc_str,
            0x0100: snap.ctrl_mode.label,
            0x0101: "启动" if snap.manual_run else "停止",
            0x0102: f"{snap.manual_target_rpm} RPM",
            0x0103: f"{snap.temp_start_c:.1f} °C",
            0x0104: f"{snap.temp_stop_c:.1f} °C",
            0x0105: f"{snap.backlight_pct} %",
            0x01F0: "手动读 0..4 / Tab 5 切 Bootloader",
        }

        raw_values: list[int | None] = list(snap.raw_ro) + list(snap.raw_rw) + [None]
        for row, (addr, _name) in enumerate(_REG_ROWS):
            raw = raw_values[row]
            if raw is None:
                self._reg_table.item(row, 2).setText("--")
                self._reg_table.item(row, 3).setText("--")
                self._reg_table.item(row, 4).setText(decoded_map.get(addr, "--"))
                continue
            self._reg_table.item(row, 2).setText(str(raw))
            self._reg_table.item(row, 3).setText(f"0x{raw:04X}")
            self._reg_table.item(row, 4).setText(decoded_map.get(addr, "--"))

    def append_trace(self, tr: FrameTrace) -> None:
        if self._chk_only_write_err.isChecked() and tr.ok and not tr.is_write:
            return

        if self._trace_table.rowCount() >= self._max_trace_rows:
            self._trace_table.removeRow(0)

        row = self._trace_table.rowCount()
        self._trace_table.insertRow(row)

        status_txt = f"OK ({tr.rtt_ms:.1f}ms)" if tr.ok else (
            f"EXC 0x{tr.exception_code:02X}" if tr.exception_code else "ERR"
        )
        cells = [
            tr.timestamp.strftime("%H:%M:%S.%f")[:-3],
            f"0x{tr.tx_id:04X}",
            f"0x{tr.func_code:02X}",
            status_txt,
            tr.summary,
            tr.tx_hex,
            tr.rx_hex or "--",
        ]
        color = QColor(COLOR_CYAN if tr.is_write else COLOR_GREEN) if tr.ok else QColor(COLOR_RED)
        for col, text in enumerate(cells):
            item = QTableWidgetItem(text)
            if col in (2, 3):
                item.setForeground(color)
            self._trace_table.setItem(row, col, item)

        if self._chk_autoscroll.isChecked():
            self._trace_table.scrollToBottom()
