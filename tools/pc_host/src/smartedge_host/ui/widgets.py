"""可复用工业仪表盘公共控件：指标卡片、状态徽章与全局告警横幅。"""

from __future__ import annotations

from PySide6.QtCore import Qt
from PySide6.QtWidgets import QFrame, QHBoxLayout, QLabel, QVBoxLayout

from .theme import (
    COLOR_AMBER,
    COLOR_CYAN,
    COLOR_GREEN,
    COLOR_RED,
    TEXT_MUTED,
    TEXT_PRIMARY,
    TEXT_SECONDARY,
)


class StatusBadge(QLabel):
    """胶囊风格语义状态指示徽章。"""

    def __init__(self, text: str = "--", parent=None) -> None:
        super().__init__(text, parent)
        self.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self.set_level("muted", text)

    def set_level(self, level: str, text: str | None = None) -> None:
        if text is not None:
            self.setText(text)
        palette = {
            "ok": ("#052E16", COLOR_GREEN, "#86EFAC"),
            "info": ("#082F49", COLOR_CYAN, "#BAE6FD"),
            "warn": ("#451A03", COLOR_AMBER, "#FDE68A"),
            "error": ("#450A0A", COLOR_RED, "#FCA5A5"),
            "muted": ("#1E293B", "#475569", TEXT_SECONDARY),
        }
        bg, border, fg = palette.get(level, palette["muted"])
        self.setStyleSheet(
            f"background-color: {bg}; border: 1px solid {border}; color: {fg}; "
            "border-radius: 10px; padding: 3px 10px; font-weight: 600; font-size: 12px;"
        )


class MetricCard(QFrame):
    """大字号工业实时指标卡片（标题 + 大字数值 + 单位 + 副标题）。"""

    def __init__(self, title: str, unit: str = "", accent: str = COLOR_CYAN, parent=None) -> None:
        super().__init__(parent)
        self.setObjectName("MetricCard")
        self._accent = accent

        layout = QVBoxLayout(self)
        layout.setContentsMargins(14, 10, 14, 10)
        layout.setSpacing(4)

        self._title_lbl = QLabel(title)
        self._title_lbl.setStyleSheet(f"color: {TEXT_SECONDARY}; font-size: 12px; font-weight: 600;")

        val_row = QHBoxLayout()
        val_row.setSpacing(6)
        self._value_lbl = QLabel("--")
        self._value_lbl.setStyleSheet(
            f"color: {accent}; font-size: 28px; font-weight: 700; font-family: 'Consolas', monospace;"
        )
        self._unit_lbl = QLabel(unit)
        self._unit_lbl.setStyleSheet(f"color: {TEXT_SECONDARY}; font-size: 13px; padding-top: 8px;")
        val_row.addWidget(self._value_lbl)
        val_row.addWidget(self._unit_lbl)
        val_row.addStretch(1)

        self._sub_lbl = QLabel("等待数据...")
        self._sub_lbl.setStyleSheet(f"color: {TEXT_MUTED}; font-size: 11px;")

        layout.addWidget(self._title_lbl)
        layout.addLayout(val_row)
        layout.addWidget(self._sub_lbl)

    def set_value(self, value_text: str, subtitle: str = "", accent: str | None = None) -> None:
        color = accent or self._accent
        self._value_lbl.setText(value_text)
        self._value_lbl.setStyleSheet(
            f"color: {color}; font-size: 28px; font-weight: 700; font-family: 'Consolas', monospace;"
        )
        if subtitle:
            self._sub_lbl.setText(subtitle)


class FaultBanner(QFrame):
    """全局顶部故障告警横幅（无活动故障时自动隐藏）。"""

    def __init__(self, parent=None) -> None:
        super().__init__(parent)
        self.setObjectName("FaultBanner")
        layout = QHBoxLayout(self)
        layout.setContentsMargins(14, 7, 14, 7)
        self._icon_lbl = QLabel("活动告警")
        self._icon_lbl.setStyleSheet(
            f"background-color: {COLOR_RED}; color: #FFFFFF; border-radius: 4px; "
            "padding: 2px 8px; font-weight: 700; font-size: 12px;"
        )
        self._msg_lbl = QLabel("")
        self._msg_lbl.setStyleSheet(f"color: {TEXT_PRIMARY}; font-weight: 600;")
        layout.addWidget(self._icon_lbl)
        layout.addWidget(self._msg_lbl, 1)
        self.setVisible(False)

    def update_faults(self, fault_labels: list[str], fault_mask: int) -> None:
        if not fault_labels:
            self.setVisible(False)
            return
        joined = "  |  ".join(fault_labels)
        self._msg_lbl.setText(f"故障码 0x{fault_mask:04X}：{joined}")
        self.setVisible(True)
