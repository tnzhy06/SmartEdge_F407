"""Tab 2：实时趋势曲线与 CSV 录制 / M5 日志离线回放页。"""

from __future__ import annotations

from collections import deque
from datetime import datetime
from pathlib import Path

import pyqtgraph as pg
from PySide6.QtCore import Qt, Signal
from PySide6.QtWidgets import (
    QCheckBox,
    QComboBox,
    QFileDialog,
    QHBoxLayout,
    QLabel,
    QMessageBox,
    QPushButton,
    QVBoxLayout,
    QWidget,
)

from smartedge_host.protocol.models import DeviceSnapshot
from smartedge_host.services.csv_service import CsvRecorder, CsvReplayData, load_csv_log
from .theme import (
    BORDER_SUBTLE,
    COLOR_AMBER,
    COLOR_CYAN,
    COLOR_GREEN,
    COLOR_PURPLE,
    COLOR_RED,
    TEXT_SECONDARY,
)


class TrendTab(QWidget):
    """基于 pyqtgraph 的温湿度 + 转速联动双图与 CSV 录制回放页面。"""

    recording_status_changed = Signal(str)

    def __init__(self, recordings_dir: Path, parent=None) -> None:
        super().__init__(parent)
        self._recordings_dir = recordings_dir
        self._max_points = 7200  # 500 ms 轮询下保留近 1 小时实时数据
        self._t0_ts: float | None = None
        self._times: deque[float] = deque(maxlen=self._max_points)
        self._temps: deque[float] = deque(maxlen=self._max_points)
        self._humis: deque[float] = deque(maxlen=self._max_points)
        self._tgt_rpms: deque[int] = deque(maxlen=self._max_points)
        self._act_rpms: deque[int] = deque(maxlen=self._max_points)

        self._paused = False
        self._replay_mode = False
        self._replay_markers: list[pg.InfiniteLine] = []
        self._recorder: CsvRecorder | None = None

        self._build_ui()

    def _build_ui(self) -> None:
        root = QVBoxLayout(self)
        root.setContentsMargins(10, 10, 10, 10)
        root.setSpacing(8)

        # ==================== 工具栏 ====================
        bar = QHBoxLayout()
        bar.setSpacing(8)

        bar.addWidget(QLabel("时间窗:"))
        self._win_combo = QComboBox()
        self._win_combo.addItem("近 2 分钟", 120)
        self._win_combo.addItem("近 10 分钟", 600)
        self._win_combo.addItem("近 30 分钟", 1800)
        self._win_combo.addItem("全部缓存", 0)
        self._win_combo.setCurrentIndex(1)
        self._win_combo.currentIndexChanged.connect(self._refresh_realtime_plots)
        bar.addWidget(self._win_combo)

        self._chk_humi = QCheckBox("显示湿度 (%RH)")
        self._chk_humi.setChecked(True)
        self._chk_humi.toggled.connect(self._update_visibility)
        self._chk_thresh = QCheckBox("阈值线 (T_start/T_stop)")
        self._chk_thresh.setChecked(True)
        self._chk_thresh.toggled.connect(self._update_visibility)
        bar.addWidget(self._chk_humi)
        bar.addWidget(self._chk_thresh)

        self._btn_pause = QPushButton("暂停刷新")
        self._btn_pause.clicked.connect(self._toggle_pause)
        self._btn_clear = QPushButton("清空曲线")
        self._btn_clear.clicked.connect(self._clear_realtime_data)
        bar.addWidget(self._btn_pause)
        bar.addWidget(self._btn_clear)

        bar.addStretch(1)

        self._btn_record = QPushButton("开始 CSV 录制")
        self._btn_record.setObjectName("SuccessBtn")
        self._btn_record.clicked.connect(self._toggle_recording)
        self._btn_import = QPushButton("导入 CSV 回放 (M5 日志)")
        self._btn_import.setObjectName("PrimaryBtn")
        self._btn_import.clicked.connect(self._import_csv_replay)
        self._btn_exit_replay = QPushButton("返回实时模式")
        self._btn_exit_replay.setObjectName("WarningBtn")
        self._btn_exit_replay.setVisible(False)
        self._btn_exit_replay.clicked.connect(self._exit_replay_mode)

        bar.addWidget(self._btn_record)
        bar.addWidget(self._btn_import)
        bar.addWidget(self._btn_exit_replay)
        root.addLayout(bar)

        self._mode_banner = QLabel("实时模式：等待连接设备采样...")
        self._mode_banner.setStyleSheet(f"color: {TEXT_SECONDARY}; font-size: 12px;")
        root.addWidget(self._mode_banner)

        # ==================== 上图：温湿度与阈值线 ====================
        self._env_plot = pg.PlotWidget(title="环境温度 (°C) 与相对湿度 (%RH)")
        self._env_plot.showGrid(x=True, y=True, alpha=0.18)
        self._env_plot.setLabel("left", "温度 °C / 湿度 %RH")
        self._env_plot.setLabel("bottom", "相对时间", units="s")
        self._env_plot.addLegend(offset=(10, 10), brush=pg.mkBrush(255, 255, 255, 230), pen=pg.mkPen(BORDER_SUBTLE))

        self._temp_curve = self._env_plot.plot(
            pen=pg.mkPen(COLOR_CYAN, width=2.0), name="温度 (°C)"
        )
        self._humi_curve = self._env_plot.plot(
            pen=pg.mkPen(COLOR_PURPLE, width=1.8), name="湿度 (%RH)"
        )
        self._t_start_line = pg.InfiniteLine(
            pos=30.0,
            angle=0,
            pen=pg.mkPen(COLOR_RED, width=1.2, style=Qt.PenStyle.DashLine),
            label="T_start {value:.1f}°C",
            labelOpts={"position": 0.92, "color": COLOR_RED},
        )
        self._t_stop_line = pg.InfiniteLine(
            pos=27.0,
            angle=0,
            pen=pg.mkPen(COLOR_GREEN, width=1.2, style=Qt.PenStyle.DashLine),
            label="T_stop {value:.1f}°C",
            labelOpts={"position": 0.92, "color": COLOR_GREEN},
        )
        self._env_plot.addItem(self._t_start_line)
        self._env_plot.addItem(self._t_stop_line)

        # ==================== 下图：风扇目标与反馈转速 ====================
        self._rpm_plot = pg.PlotWidget(title="风扇目标转速 vs CAN2 反馈转速 (RPM)")
        self._rpm_plot.showGrid(x=True, y=True, alpha=0.18)
        self._rpm_plot.setLabel("left", "转速", units="RPM")
        self._rpm_plot.setLabel("bottom", "相对时间", units="s")
        self._rpm_plot.setYRange(-100, 3200, padding=0)
        self._rpm_plot.addLegend(offset=(10, 10), brush=pg.mkBrush(255, 255, 255, 230), pen=pg.mkPen(BORDER_SUBTLE))
        self._rpm_plot.setXLink(self._env_plot)

        self._tgt_curve = self._rpm_plot.plot(
            pen=pg.mkPen(COLOR_AMBER, width=1.8, style=Qt.PenStyle.DashLine),
            name="目标转速 (RPM)",
        )
        self._act_curve = self._rpm_plot.plot(
            pen=pg.mkPen(COLOR_GREEN, width=2.0),
            name="反馈转速 (RPM)",
        )

        # 极简直角 1px 细边框
        for p in (self._env_plot, self._rpm_plot):
            p.setStyleSheet(f"border: 1px solid {BORDER_SUBTLE}; border-radius: 0px;")

        root.addWidget(self._env_plot, 1)
        root.addWidget(self._rpm_plot, 1)

    def _update_visibility(self) -> None:
        self._humi_curve.setVisible(self._chk_humi.isChecked())
        show_th = self._chk_thresh.isChecked() and not self._replay_mode
        self._t_start_line.setVisible(show_th)
        self._t_stop_line.setVisible(show_th)

    def _toggle_pause(self) -> None:
        self._paused = not self._paused
        self._btn_pause.setText("继续刷新" if self._paused else "暂停刷新")

    def _clear_realtime_data(self) -> None:
        self._t0_ts = None
        self._times.clear()
        self._temps.clear()
        self._humis.clear()
        self._tgt_rpms.clear()
        self._act_rpms.clear()
        if not self._replay_mode:
            self._refresh_realtime_plots()

    def _toggle_recording(self) -> None:
        if self._recorder is not None and self._recorder.is_open:
            self.stop_recording()
            return

        self._recordings_dir.mkdir(parents=True, exist_ok=True)
        default_name = f"smartedge_{datetime.now().strftime('%Y%m%d_%H%M%S')}.csv"
        file_path, _ = QFileDialog.getSaveFileName(
            self,
            "选择 CSV 录制保存路径",
            str(self._recordings_dir / default_name),
            "CSV 文件 (*.csv)",
        )
        if not file_path:
            return
        try:
            self._recorder = CsvRecorder(file_path)
            self._btn_record.setText("停止录制 (0 行)")
            self._btn_record.setObjectName("DangerBtn")
            self._btn_record.style().unpolish(self._btn_record)
            self._btn_record.style().polish(self._btn_record)
            self.recording_status_changed.emit(f"录制中: {Path(file_path).name}")
        except OSError as exc:
            QMessageBox.critical(self, "录制启动失败", f"无法创建 CSV 文件：\n{exc}")

    def stop_recording(self) -> None:
        if self._recorder is not None:
            rows = self._recorder.row_count
            name = self._recorder.path.name
            self._recorder.close()
            self._recorder = None
            self._btn_record.setText("开始 CSV 录制")
            self._btn_record.setObjectName("SuccessBtn")
            self._btn_record.style().unpolish(self._btn_record)
            self._btn_record.style().polish(self._btn_record)
            self.recording_status_changed.emit(f"已保存 {name} ({rows} 行)")

    def _import_csv_replay(self) -> None:
        file_path, _ = QFileDialog.getOpenFileName(
            self,
            "选择上位机或 M5 TF 卡 CSV 日志文件",
            str(self._recordings_dir if self._recordings_dir.exists() else Path.cwd()),
            "CSV 文件 (*.csv);;所有文件 (*.*)",
        )
        if not file_path:
            return
        try:
            replay = load_csv_log(file_path)
            self.load_replay_data(replay)
        except Exception as exc:
            QMessageBox.critical(self, "CSV 解析失败", f"无法解析所选日志文件：\n{exc}")

    def load_replay_data(self, replay: CsvReplayData) -> None:
        """在曲线图上展示离线 CSV 回放数据与关键事件标记。"""
        self._clear_replay_markers()
        self._replay_mode = True
        self._btn_exit_replay.setVisible(True)
        self._update_visibility()

        self._temp_curve.setData(replay.times_sec, replay.temps_c)
        self._humi_curve.setData(replay.times_sec, replay.humis_rh)
        self._tgt_curve.setData(replay.times_sec, replay.target_rpms)
        self._act_curve.setData(replay.times_sec, replay.actual_rpms)

        # 标记关键事件（如 BOOT / FAULT_SET / MODE_MANUAL 等，最多标 30 条防文字重叠）
        for sec, event_name, _ts in replay.events[:30]:
            color = COLOR_RED if "FAULT" in event_name.upper() else COLOR_AMBER
            marker = pg.InfiniteLine(
                pos=sec,
                angle=90,
                pen=pg.mkPen(color, width=1.1, style=Qt.PenStyle.DotLine),
                label=event_name,
                labelOpts={"position": 0.9, "color": color},
            )
            self._rpm_plot.addItem(marker)
            self._replay_markers.append(marker)

        self._env_plot.enableAutoRange()
        self._rpm_plot.enableAutoRange(axis="x")
        self._mode_banner.setText(
            f"离线回放模式：{replay.source_path.name}（共 {len(replay.times_sec)} 点，{len(replay.events)} 个关键事件）"
        )
        self._mode_banner.setStyleSheet(f"color: {COLOR_AMBER}; font-size: 12px; font-weight: 600;")

    def _clear_replay_markers(self) -> None:
        for item in self._replay_markers:
            self._rpm_plot.removeItem(item)
        self._replay_markers.clear()

    def _exit_replay_mode(self) -> None:
        self._clear_replay_markers()
        self._replay_mode = False
        self._btn_exit_replay.setVisible(False)
        self._update_visibility()
        self._mode_banner.setStyleSheet(f"color: {TEXT_SECONDARY}; font-size: 12px;")
        self._refresh_realtime_plots()

    def append_snapshot(self, snap: DeviceSnapshot) -> None:
        """接收后台轮询快照：写入录制器并追加至实时曲线缓冲。"""
        if self._recorder is not None and self._recorder.is_open:
            self._recorder.write_snapshot(snap)
            self._btn_record.setText(f"停止录制 ({self._recorder.row_count} 行)")

        ts = snap.captured_at.timestamp()
        if self._t0_ts is None:
            self._t0_ts = ts
        rel_t = max(0.0, ts - self._t0_ts)

        self._times.append(rel_t)
        self._temps.append(snap.temp_c if snap.sensor_valid else float("nan"))
        self._humis.append(snap.humi_rh if snap.sensor_valid else float("nan"))
        self._tgt_rpms.append(snap.target_rpm)
        self._act_rpms.append(snap.actual_rpm)

        self._t_start_line.setPos(snap.temp_start_c)
        self._t_stop_line.setPos(snap.temp_stop_c)

        if not self._paused and not self._replay_mode:
            self._refresh_realtime_plots()

    def _refresh_realtime_plots(self) -> None:
        if self._replay_mode:
            return
        t_list = list(self._times)
        self._temp_curve.setData(t_list, list(self._temps))
        self._humi_curve.setData(t_list, list(self._humis))
        self._tgt_curve.setData(t_list, list(self._tgt_rpms))
        self._act_curve.setData(t_list, list(self._act_rpms))

        if t_list:
            win_sec = int(self._win_combo.currentData() or 0)
            latest = t_list[-1]
            if win_sec > 0 and latest > win_sec:
                self._env_plot.setXRange(latest - win_sec, latest + 2.0, padding=0)
            else:
                self._env_plot.setXRange(0.0, max(30.0, latest + 2.0), padding=0)
            self._mode_banner.setText(
                f"实时采集模式：已缓存 {len(t_list)} 个采样点（时长 {latest:.0f} s）"
            )
        else:
            self._mode_banner.setText("实时模式：等待连接设备采样...")
