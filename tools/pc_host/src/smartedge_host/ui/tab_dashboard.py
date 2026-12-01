"""Tab 1：运行总览与远程控制页。"""

from __future__ import annotations

from PySide6.QtCore import Qt, Signal
from PySide6.QtWidgets import (
    QDoubleSpinBox,
    QGridLayout,
    QGroupBox,
    QHBoxLayout,
    QLabel,
    QProgressBar,
    QPushButton,
    QSlider,
    QSpinBox,
    QVBoxLayout,
    QWidget,
)

from smartedge_host.protocol.models import (
    BACKLIGHT_MAX_PCT,
    BACKLIGHT_MIN_PCT,
    CtrlMode,
    DeviceSnapshot,
    FAN_RPM_MAX,
    FAN_RPM_MIN,
    FanState,
    FaultFlag,
    TEMP_HYST_MIN_X10,
    TEMP_THRESH_MAX_X10,
    TEMP_THRESH_MIN_X10,
)
from .theme import (
    COLOR_AMBER,
    COLOR_CYAN,
    COLOR_GREEN,
    COLOR_PURPLE,
    COLOR_RED,
    TEXT_MUTED,
    TEXT_SECONDARY,
)
from .widgets import MetricCard, StatusBadge


def _format_uptime(sec: int) -> str:
    days, rem = divmod(sec, 86400)
    hours, rem = divmod(rem, 3600)
    mins, secs = divmod(rem, 60)
    if days > 0:
        return f"{days} 天 {hours:02d}:{mins:02d}:{secs:02d}"
    return f"{hours:02d}:{mins:02d}:{secs:02d}"


class DashboardTab(QWidget):
    """运行总览遥测 + 远程参数与风扇控制页面。"""

    set_mode_requested = Signal(int)
    set_manual_run_requested = Signal(int)
    set_atomic_manual_start_requested = Signal(int)  # target_rpm
    set_manual_rpm_requested = Signal(int)
    set_thresholds_requested = Signal(int, int)  # (t_start_x10, t_stop_x10)
    set_backlight_requested = Signal(int)

    def __init__(self, parent=None) -> None:
        super().__init__(parent)
        self._last_snap: DeviceSnapshot | None = None
        self._thresh_dirty = False
        self._rpm_dirty = False
        self._build_ui()

    def _build_ui(self) -> None:
        root = QHBoxLayout(self)
        root.setContentsMargins(10, 10, 10, 10)
        root.setSpacing(12)

        # ==================== 左侧：实时遥测区 ====================
        left_col = QVBoxLayout()
        left_col.setSpacing(10)

        # 2x2 核心指标卡片
        card_grid = QGridLayout()
        card_grid.setSpacing(10)
        self._temp_card = MetricCard("环境温度 (0x0000)", "°C", COLOR_CYAN)
        self._humi_card = MetricCard("相对湿度 (0x0001)", "%RH", COLOR_PURPLE)
        self._tgt_rpm_card = MetricCard("目标转速 (0x0004)", "RPM", COLOR_AMBER)
        self._act_rpm_card = MetricCard("反馈转速 (0x0005)", "RPM", COLOR_GREEN)
        card_grid.addWidget(self._temp_card, 0, 0)
        card_grid.addWidget(self._humi_card, 0, 1)
        card_grid.addWidget(self._tgt_rpm_card, 1, 0)
        card_grid.addWidget(self._act_rpm_card, 1, 1)
        left_col.addLayout(card_grid)

        # 风扇状态与转速追踪条
        fan_grp = QGroupBox("通风运行状态与系统标志 (0x0002 / 0x0003)")
        fan_lay = QVBoxLayout(fan_grp)
        fan_lay.setSpacing(8)

        badge_row = QHBoxLayout()
        self._fan_state_badge = StatusBadge("风扇: --")
        self._sensor_badge = StatusBadge("传感器: --")
        self._failsafe_badge = StatusBadge("安全降级: --")
        self._sntp_badge = StatusBadge("SNTP: --")
        self._tf_badge = StatusBadge("TF 卡: --")
        for b in (
            self._fan_state_badge,
            self._sensor_badge,
            self._failsafe_badge,
            self._sntp_badge,
            self._tf_badge,
        ):
            badge_row.addWidget(b)
        fan_lay.addLayout(badge_row)

        rpm_bar_row = QHBoxLayout()
        rpm_bar_row.addWidget(QLabel("反馈转速量程:"))
        self._rpm_bar = QProgressBar()
        self._rpm_bar.setRange(0, FAN_RPM_MAX)
        self._rpm_bar.setValue(0)
        self._rpm_bar.setFormat("%v / 3000 RPM")
        rpm_bar_row.addWidget(self._rpm_bar, 1)
        fan_lay.addLayout(rpm_bar_row)
        left_col.addWidget(fan_grp)

        # 5 项细分故障指示
        fault_grp = QGroupBox("细分故障诊断位图 (0x0006)")
        fault_grid = QGridLayout(fault_grp)
        fault_grid.setSpacing(8)
        self._fault_badges: dict[FaultFlag, StatusBadge] = {}
        fault_defs = [
            (FaultFlag.SENSOR_OFFLINE, "传感器断线 (bit0)"),
            (FaultFlag.CAN_STALL, "CAN 风扇堵转 (bit1)"),
            (FaultFlag.CAN_CMD_TIMEOUT, "CAN 命令超时 (bit2)"),
            (FaultFlag.CAN_NODE_OFFLINE, "CAN 节点失联 (bit3)"),
            (FaultFlag.TF_ERROR, "TF 卡异常 (bit4)"),
        ]
        for idx, (bit, label) in enumerate(fault_defs):
            b = StatusBadge(f"{label}: --")
            self._fault_badges[bit] = b
            fault_grid.addWidget(b, idx // 3, idx % 3)
        left_col.addWidget(fault_grp)

        # 系统时间与诊断信息
        sys_grp = QGroupBox("时钟、运行时间与复位溯源 (0x0007..0x000B)")
        sys_grid = QGridLayout(sys_grp)
        sys_grid.setSpacing(8)
        self._uptime_lbl = QLabel("--")
        self._rtc_lbl = QLabel("--")
        self._drift_lbl = QLabel("--")
        self._reset_lbl = QLabel("--")
        self._rtt_lbl = QLabel("--")
        for lbl in (self._uptime_lbl, self._rtc_lbl, self._drift_lbl, self._reset_lbl, self._rtt_lbl):
            lbl.setStyleSheet("font-family: 'Consolas', monospace; font-weight: 600;")

        sys_grid.addWidget(QLabel("累计运行 (Uptime):"), 0, 0)
        sys_grid.addWidget(self._uptime_lbl, 0, 1)
        sys_grid.addWidget(QLabel("设备 RTC (UTC+8):"), 0, 2)
        sys_grid.addWidget(self._rtc_lbl, 0, 3)
        sys_grid.addWidget(QLabel("与 PC 时间偏差:"), 1, 0)
        sys_grid.addWidget(self._drift_lbl, 1, 1)
        sys_grid.addWidget(QLabel("上次复位原因:"), 1, 2)
        sys_grid.addWidget(self._reset_lbl, 1, 3)
        sys_grid.addWidget(QLabel("最近轮询延迟:"), 2, 0)
        sys_grid.addWidget(self._rtt_lbl, 2, 1)
        left_col.addWidget(sys_grp)
        left_col.addStretch(1)

        # ==================== 右侧：远程控制区 ====================
        right_col = QVBoxLayout()
        right_col.setSpacing(10)

        # 1. 控制模式切换 (0x0100)
        mode_grp = QGroupBox("控制模式切换 (0x0100)")
        mode_lay = QHBoxLayout(mode_grp)
        self._btn_auto = QPushButton("自动温控模式 (0)")
        self._btn_manual = QPushButton("手动控制模式 (1)")
        self._btn_auto.clicked.connect(lambda: self.set_mode_requested.emit(int(CtrlMode.AUTO)))
        self._btn_manual.clicked.connect(lambda: self.set_mode_requested.emit(int(CtrlMode.MANUAL)))
        mode_lay.addWidget(self._btn_auto)
        mode_lay.addWidget(self._btn_manual)
        right_col.addWidget(mode_grp)

        # 2. 手动启停与转速 (0x0101 / 0x0102)
        man_grp = QGroupBox("手动风扇控制 (0x0101 启停 / 0x0102 转速)")
        man_lay = QVBoxLayout(man_grp)
        man_lay.setSpacing(8)

        run_row = QHBoxLayout()
        self._btn_man_start = QPushButton("启动风扇 (0x0101=1)")
        self._btn_man_start.setObjectName("SuccessBtn")
        self._btn_man_stop = QPushButton("停止风扇 (0x0101=0)")
        self._btn_man_stop.setObjectName("OutlineDangerBtn")
        self._btn_atomic_start = QPushButton("一键切手动并启动 (0x10)")
        self._btn_atomic_start.setObjectName("PrimaryBtn")
        self._btn_man_start.clicked.connect(lambda: self.set_manual_run_requested.emit(1))
        self._btn_man_stop.clicked.connect(lambda: self.set_manual_run_requested.emit(0))
        self._btn_atomic_start.clicked.connect(
            lambda: self.set_atomic_manual_start_requested.emit(self._rpm_spin.value())
        )
        run_row.addWidget(self._btn_man_start)
        run_row.addWidget(self._btn_man_stop)
        man_lay.addLayout(run_row)
        man_lay.addWidget(self._btn_atomic_start)

        self._man_hint_lbl = QLabel("提示：自动模式下固件会拒绝单写 0x0101（返回异常 0x04）。")
        self._man_hint_lbl.setStyleSheet(f"color: {TEXT_MUTED}; font-size: 11px;")
        self._man_hint_lbl.setWordWrap(True)
        man_lay.addWidget(self._man_hint_lbl)

        rpm_row = QHBoxLayout()
        rpm_row.addWidget(QLabel("目标转速:"))
        self._rpm_slider = QSlider(Qt.Orientation.Horizontal)
        self._rpm_slider.setRange(FAN_RPM_MIN, FAN_RPM_MAX)
        self._rpm_slider.setSingleStep(50)
        self._rpm_slider.setValue(1800)
        self._rpm_spin = QSpinBox()
        self._rpm_spin.setRange(FAN_RPM_MIN, FAN_RPM_MAX)
        self._rpm_spin.setSingleStep(50)
        self._rpm_spin.setSuffix(" RPM")
        self._rpm_spin.setMinimumWidth(112)
        self._rpm_spin.setValue(1800)
        self._btn_apply_rpm = QPushButton("下发转速")
        self._btn_apply_rpm.setObjectName("PrimaryBtn")

        self._rpm_slider.valueChanged.connect(self._on_rpm_slider_changed)
        self._rpm_slider.sliderReleased.connect(self._emit_rpm)
        self._rpm_spin.valueChanged.connect(self._on_rpm_spin_changed)
        self._btn_apply_rpm.clicked.connect(self._emit_rpm)

        rpm_row.addWidget(self._rpm_slider, 1)
        rpm_row.addWidget(self._rpm_spin)
        rpm_row.addWidget(self._btn_apply_rpm)
        man_lay.addLayout(rpm_row)
        right_col.addWidget(man_grp)

        # 3. 自动温控阈值 (0x0103 / 0x0104 原子批量写)
        th_grp = QGroupBox("自动滞回温控阈值 (0x0103..0x0104 · FC 0x10 原子下发)")
        th_lay = QVBoxLayout(th_grp)
        th_lay.setSpacing(8)

        th_grid = QGridLayout()
        self._t_start_spin = QDoubleSpinBox()
        self._t_start_spin.setRange(TEMP_THRESH_MIN_X10 / 10.0, TEMP_THRESH_MAX_X10 / 10.0)
        self._t_start_spin.setDecimals(1)
        self._t_start_spin.setSingleStep(0.5)
        self._t_start_spin.setSuffix(" °C")
        self._t_start_spin.setValue(30.0)

        self._t_stop_spin = QDoubleSpinBox()
        self._t_stop_spin.setRange(TEMP_THRESH_MIN_X10 / 10.0, TEMP_THRESH_MAX_X10 / 10.0)
        self._t_stop_spin.setDecimals(1)
        self._t_stop_spin.setSingleStep(0.5)
        self._t_stop_spin.setSuffix(" °C")
        self._t_stop_spin.setValue(27.0)

        self._t_start_spin.valueChanged.connect(self._on_thresh_edited)
        self._t_stop_spin.valueChanged.connect(self._on_thresh_edited)

        th_grid.addWidget(QLabel("启动阈值 T_start (0x0103):"), 0, 0)
        th_grid.addWidget(self._t_start_spin, 0, 1)
        th_grid.addWidget(QLabel("停止阈值 T_stop (0x0104):"), 1, 0)
        th_grid.addWidget(self._t_stop_spin, 1, 1)
        th_lay.addLayout(th_grid)

        self._hyst_lbl = QLabel("滞回死区: 3.0 °C（合法 >= 1.0 °C）")
        self._hyst_lbl.setStyleSheet(f"color: {COLOR_GREEN}; font-size: 12px;")
        th_lay.addWidget(self._hyst_lbl)

        th_btn_row = QHBoxLayout()
        self._btn_apply_thresh = QPushButton("原子应用阈值 (0x10)")
        self._btn_apply_thresh.setObjectName("PrimaryBtn")
        self._btn_sync_thresh = QPushButton("从设备回读")
        self._btn_apply_thresh.clicked.connect(self._emit_thresholds)
        self._btn_sync_thresh.clicked.connect(self._sync_thresh_from_snapshot)
        th_btn_row.addWidget(self._btn_apply_thresh, 1)
        th_btn_row.addWidget(self._btn_sync_thresh)
        th_lay.addLayout(th_btn_row)
        right_col.addWidget(th_grp)

        # 4. 屏幕背光 (0x0105)
        bl_grp = QGroupBox("板载 LCD 背光亮度 (0x0105)")
        bl_lay = QHBoxLayout(bl_grp)
        self._bl_slider = QSlider(Qt.Orientation.Horizontal)
        self._bl_slider.setRange(BACKLIGHT_MIN_PCT, BACKLIGHT_MAX_PCT)
        self._bl_slider.setValue(80)
        self._bl_val_lbl = QLabel("80 %")
        self._bl_val_lbl.setMinimumWidth(46)
        self._bl_val_lbl.setStyleSheet("font-family: 'Consolas', monospace; font-weight: 700;")
        self._bl_slider.valueChanged.connect(lambda v: self._bl_val_lbl.setText(f"{v} %"))
        self._bl_slider.sliderReleased.connect(
            lambda: self.set_backlight_requested.emit(self._bl_slider.value())
        )
        bl_lay.addWidget(self._bl_slider, 1)
        bl_lay.addWidget(self._bl_val_lbl)
        right_col.addWidget(bl_grp)

        # 写入操作反馈条
        fb_grp = QGroupBox("最近一次控制写入反馈")
        fb_lay = QVBoxLayout(fb_grp)
        self._feedback_lbl = QLabel("尚未下发远程写入指令。")
        self._feedback_lbl.setWordWrap(True)
        self._feedback_lbl.setStyleSheet(f"color: {TEXT_SECONDARY}; font-size: 12px;")
        fb_lay.addWidget(self._feedback_lbl)
        right_col.addWidget(fb_grp)
        right_col.addStretch(1)

        root.addLayout(left_col, 3)
        root.addLayout(right_col, 2)

        self.set_controls_enabled(False)

    def set_controls_enabled(self, enabled: bool) -> None:
        for w in (
            self._btn_auto,
            self._btn_manual,
            self._btn_atomic_start,
            self._rpm_slider,
            self._rpm_spin,
            self._btn_apply_rpm,
            self._t_start_spin,
            self._t_stop_spin,
            self._btn_apply_thresh,
            self._btn_sync_thresh,
            self._bl_slider,
        ):
            w.setEnabled(enabled)
        if not enabled:
            self._btn_man_start.setEnabled(False)
            self._btn_man_stop.setEnabled(False)
        elif self._last_snap is not None:
            is_man = self._last_snap.ctrl_mode == CtrlMode.MANUAL
            self._btn_man_start.setEnabled(is_man)
            self._btn_man_stop.setEnabled(is_man)

    def _on_rpm_slider_changed(self, value: int) -> None:
        self._rpm_dirty = True
        self._rpm_spin.blockSignals(True)
        self._rpm_spin.setValue(value)
        self._rpm_spin.blockSignals(False)

    def _on_rpm_spin_changed(self, value: int) -> None:
        self._rpm_dirty = True
        self._rpm_slider.blockSignals(True)
        self._rpm_slider.setValue(value)
        self._rpm_slider.blockSignals(False)

    def _emit_rpm(self) -> None:
        self._rpm_dirty = False
        self.set_manual_rpm_requested.emit(self._rpm_spin.value())

    def _on_thresh_edited(self) -> None:
        self._thresh_dirty = True
        t_start = int(round(self._t_start_spin.value() * 10.0))
        t_stop = int(round(self._t_stop_spin.value() * 10.0))
        diff = t_start - t_stop
        if diff >= TEMP_HYST_MIN_X10:
            self._hyst_lbl.setText(f"滞回死区: {diff / 10.0:.1f} °C（待点击应用下发）")
            self._hyst_lbl.setStyleSheet(f"color: {COLOR_CYAN}; font-size: 12px;")
            self._btn_apply_thresh.setEnabled(True)
        else:
            self._hyst_lbl.setText(f"滞回死区不足: {diff / 10.0:.1f} °C（要求 T_start - T_stop >= 1.0 °C）")
            self._hyst_lbl.setStyleSheet(f"color: {COLOR_RED}; font-size: 12px; font-weight: 600;")
            self._btn_apply_thresh.setEnabled(False)

    def _emit_thresholds(self) -> None:
        t_start = int(round(self._t_start_spin.value() * 10.0))
        t_stop = int(round(self._t_stop_spin.value() * 10.0))
        if t_start - t_stop < TEMP_HYST_MIN_X10:
            return
        self._thresh_dirty = False
        self.set_thresholds_requested.emit(t_start, t_stop)

    def _sync_thresh_from_snapshot(self) -> None:
        if self._last_snap is None:
            return
        self._thresh_dirty = False
        self._t_start_spin.blockSignals(True)
        self._t_stop_spin.blockSignals(True)
        self._t_start_spin.setValue(self._last_snap.temp_start_c)
        self._t_stop_spin.setValue(self._last_snap.temp_stop_c)
        self._t_start_spin.blockSignals(False)
        self._t_stop_spin.blockSignals(False)
        diff = self._last_snap.temp_start_x10 - self._last_snap.temp_stop_x10
        self._hyst_lbl.setText(f"滞回死区: {diff / 10.0:.1f} °C（已与设备同步）")
        self._hyst_lbl.setStyleSheet(f"color: {COLOR_GREEN}; font-size: 12px;")
        self._btn_apply_thresh.setEnabled(True)

    def show_write_feedback(self, ok: bool, message: str) -> None:
        color = COLOR_GREEN if ok else COLOR_RED
        self._feedback_lbl.setText(message)
        self._feedback_lbl.setStyleSheet(f"color: {color}; font-size: 12px; font-weight: 600;")

    def update_snapshot(self, snap: DeviceSnapshot) -> None:
        self._last_snap = snap

        # 1. 核心数值卡片
        if snap.sensor_valid:
            t_color = COLOR_RED if snap.temp_x10 >= snap.temp_start_x10 else COLOR_CYAN
            self._temp_card.set_value(
                f"{snap.temp_c:.1f}",
                f"阈值 {snap.temp_start_c:.1f} / {snap.temp_stop_c:.1f} °C",
                accent=t_color,
            )
            self._humi_card.set_value(f"{snap.humi_rh:.1f}", "KTH2-R 数据有效")
        else:
            self._temp_card.set_value("ERR", "传感器断线/失效", accent=COLOR_RED)
            self._humi_card.set_value("ERR", "触发 1500 RPM 降级", accent=COLOR_RED)

        self._tgt_rpm_card.set_value(f"{snap.target_rpm}", f"模式: {snap.ctrl_mode.label}")
        act_color = COLOR_RED if snap.fan_state == FanState.FAULT else COLOR_GREEN
        self._act_rpm_card.set_value(f"{snap.actual_rpm}", f"状态: {snap.fan_state.label}", accent=act_color)
        self._rpm_bar.setValue(min(FAN_RPM_MAX, snap.actual_rpm))

        # 2. 状态徽章
        fan_level = {
            FanState.STOP: "muted",
            FanState.AUTO_RUN: "ok",
            FanState.MAN_RUN: "info",
            FanState.FAILSAFE: "warn",
            FanState.FAULT: "error",
        }.get(snap.fan_state, "muted")
        self._fan_state_badge.set_level(fan_level, f"风扇: {snap.fan_state.label}")
        self._sensor_badge.set_level("ok" if snap.sensor_valid else "error", f"传感器: {'正常' if snap.sensor_valid else '失效'}")
        is_fs = snap.fan_state == FanState.FAILSAFE
        self._failsafe_badge.set_level("warn" if is_fs else "muted", f"降级: {'触发' if is_fs else '未触发'}")
        self._sntp_badge.set_level("ok" if snap.sntp_synced else "warn", f"SNTP: {'已校时' if snap.sntp_synced else '未校时'}")
        self._tf_badge.set_level("ok" if snap.tf_ready else "muted", f"TF 卡: {'已挂载' if snap.tf_ready else '未挂载'}")

        # 3. 5 项细分故障指示
        fault_names = {
            FaultFlag.SENSOR_OFFLINE: "传感器断线",
            FaultFlag.CAN_STALL: "CAN 堵转",
            FaultFlag.CAN_CMD_TIMEOUT: "CAN 超时",
            FaultFlag.CAN_NODE_OFFLINE: "CAN 失联",
            FaultFlag.TF_ERROR: "TF 卡异常",
        }
        for bit, badge in self._fault_badges.items():
            active = bool(snap.fault_mask & bit)
            badge.set_level("error" if active else "ok", f"{fault_names[bit]}: {'告警' if active else '正常'}")

        # 4. 时间与复位信息
        self._uptime_lbl.setText(_format_uptime(snap.uptime_sec))
        self._rtc_lbl.setText(snap.device_rtc_str)
        drift = snap.pc_rtc_drift_sec
        if drift is None:
            self._drift_lbl.setText("--")
        else:
            self._drift_lbl.setText(f"{drift:+d} s")
        self._reset_lbl.setText(snap.reset_reason.label)
        self._rtt_lbl.setText(f"{snap.rtt_ms:.1f} ms")

        # 5. 右侧控制区状态同步（不打断正在编辑的控件）
        is_manual = snap.ctrl_mode == CtrlMode.MANUAL
        self._btn_auto.setObjectName("PrimaryBtn" if not is_manual else "")
        self._btn_manual.setObjectName("PrimaryBtn" if is_manual else "")
        self._btn_auto.style().unpolish(self._btn_auto)
        self._btn_auto.style().polish(self._btn_auto)
        self._btn_manual.style().unpolish(self._btn_manual)
        self._btn_manual.style().polish(self._btn_manual)

        self._btn_man_start.setEnabled(is_manual)
        self._btn_man_stop.setEnabled(is_manual)
        if is_manual:
            self._man_hint_lbl.setText(
                f"当前为手动模式：风扇请求={'运行' if snap.manual_run else '停止'}，可直接启停或调速。"
            )
        else:
            self._man_hint_lbl.setText(
                "当前为自动模式：单写 0x0101 会被固件拒绝 (0x04)，可先切手动或点击上方“一键切手动并启动 (0x10)”。"
            )

        if not self._rpm_slider.isSliderDown() and not self._rpm_spin.hasFocus() and not self._rpm_dirty:
            self._rpm_slider.blockSignals(True)
            self._rpm_spin.blockSignals(True)
            self._rpm_slider.setValue(max(FAN_RPM_MIN, min(FAN_RPM_MAX, snap.manual_target_rpm)))
            self._rpm_spin.setValue(max(FAN_RPM_MIN, min(FAN_RPM_MAX, snap.manual_target_rpm)))
            self._rpm_slider.blockSignals(False)
            self._rpm_spin.blockSignals(False)

        if not self._thresh_dirty and not self._t_start_spin.hasFocus() and not self._t_stop_spin.hasFocus():
            self._sync_thresh_from_snapshot()

        if not self._bl_slider.isSliderDown():
            self._bl_slider.blockSignals(True)
            self._bl_slider.setValue(max(BACKLIGHT_MIN_PCT, min(BACKLIGHT_MAX_PCT, snap.backlight_pct)))
            self._bl_val_lbl.setText(f"{snap.backlight_pct} %")
            self._bl_slider.blockSignals(False)
