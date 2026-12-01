"""极简白色直角公共控件：指标卡片、状态标签与全局告警横幅。"""

from __future__ import annotations

from PySide6.QtCore import Qt
from PySide6.QtWidgets import QFrame, QHBoxLayout, QLabel, QVBoxLayout

from .theme import (
    BORDER_SUBTLE,
    COLOR_CYAN,
    COLOR_RED,
    TEXT_MUTED,
    TEXT_SECONDARY,
)


class StatusBadge(QLabel):
    """极简直角语义状态指示标签。"""

    def __init__(self, text: str = "--", parent=None) -> None:
        super().__init__(text, parent)
        self.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self.set_level("muted", text)

    def set_level(self, level: str, text: str | None = None) -> None:
        if text is not None:
            self.setText(text)
        palette = {
            "ok": ("#ECFDF5", "#A7F3D0", "#065F46"),
            "info": ("#EFF6FF", "#BFDBFE", "#1E40AF"),
            "warn": ("#FFFBEB", "#FDE68A", "#92400E"),
            "error": ("#FEF2F2", "#FECACA", "#991B1B"),
            "muted": ("#F3F4F6", "#E5E7EB", "#4B5563"),
        }
        bg, border, fg = palette.get(level, palette["muted"])
        self.setStyleSheet(
            f"background-color: {bg}; border: 1px solid {border}; color: {fg}; "
            "border-radius: 0px; padding: 3px 9px; font-weight: 600; font-size: 12px;"
        )


class MetricCard(QFrame):
    """扁平直角实时指标卡片（左侧 3px 强调色条 + 标题 + 等宽大字数值 + 副标题）。"""

    def __init__(self, title: str, unit: str = "", accent: str = COLOR_CYAN, parent=None) -> None:
        super().__init__(parent)
        self.setObjectName("MetricCard")
        self._accent = accent
        self._apply_card_accent(accent)

        layout = QVBoxLayout(self)
        layout.setContentsMargins(12, 9, 12, 9)
        layout.setSpacing(3)

        self._title_lbl = QLabel(title)
        self._title_lbl.setStyleSheet(f"color: {TEXT_SECONDARY}; font-size: 12px; font-weight: 600;")

        val_row = QHBoxLayout()
        val_row.setSpacing(6)
        self._value_lbl = QLabel("--")
        self._value_lbl.setStyleSheet(
            f"color: {accent}; font-size: 26px; font-weight: 700; font-family: 'Consolas', monospace;"
        )
        self._unit_lbl = QLabel(unit)
        self._unit_lbl.setStyleSheet(f"color: {TEXT_SECONDARY}; font-size: 12px; padding-top: 7px;")
        val_row.addWidget(self._value_lbl)
        val_row.addWidget(self._unit_lbl)
        val_row.addStretch(1)

        self._sub_lbl = QLabel("等待数据...")
        self._sub_lbl.setStyleSheet(f"color: {TEXT_MUTED}; font-size: 11px;")

        layout.addWidget(self._title_lbl)
        layout.addLayout(val_row)
        layout.addWidget(self._sub_lbl)

    def _apply_card_accent(self, color: str) -> None:
        self.setStyleSheet(
            f"QFrame#MetricCard {{ background-color: #FFFFFF; border: 1px solid {BORDER_SUBTLE}; "
            f"border-left: 3px solid {color}; border-radius: 0px; }}"
        )

    def set_value(self, value_text: str, subtitle: str = "", accent: str | None = None) -> None:
        color = accent or self._accent
        self._apply_card_accent(color)
        self._value_lbl.setText(value_text)
        self._value_lbl.setStyleSheet(
            f"color: {color}; font-size: 26px; font-weight: 700; font-family: 'Consolas', monospace;"
        )
        if subtitle:
            self._sub_lbl.setText(subtitle)


class FaultBanner(QFrame):
    """全局顶部直角故障告警横幅（无活动故障时自动隐藏）。"""

    def __init__(self, parent=None) -> None:
        super().__init__(parent)
        self.setObjectName("FaultBanner")
        layout = QHBoxLayout(self)
        layout.setContentsMargins(12, 6, 12, 6)
        self._icon_lbl = QLabel("告警")
        self._icon_lbl.setStyleSheet(
            f"background-color: {COLOR_RED}; color: #FFFFFF; border-radius: 0px; "
            "padding: 2px 8px; font-weight: 700; font-size: 12px;"
        )
        self._msg_lbl = QLabel("")
        self._msg_lbl.setStyleSheet("color: #991B1B; font-weight: 600;")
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
