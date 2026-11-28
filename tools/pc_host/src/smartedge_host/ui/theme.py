"""工业深色仪表盘主题配色与 QSS 样式定义。"""

from __future__ import annotations

import pyqtgraph as pg

# 工业深色色板（Slate Dark + Cyan/Emerald/Amber/Red 语义高亮）
BG_MAIN = "#0B1220"
BG_PANEL = "#111C2E"
BG_CARD = "#16243B"
BG_INPUT = "#0E1726"
BORDER_SUBTLE = "#263854"
BORDER_FOCUS = "#38BDF8"

TEXT_PRIMARY = "#F1F5F9"
TEXT_SECONDARY = "#94A3B8"
TEXT_MUTED = "#64748B"

COLOR_CYAN = "#38BDF8"
COLOR_GREEN = "#22C55E"
COLOR_AMBER = "#F59E0B"
COLOR_RED = "#EF4444"
COLOR_PURPLE = "#A78BFA"


def configure_pyqtgraph_theme() -> None:
    """初始化 pyqtgraph 全局深色抗锯齿渲染参数。"""
    pg.setConfigOptions(
        background=BG_PANEL,
        foreground=TEXT_SECONDARY,
        antialias=True,
    )


DARK_INDUSTRIAL_QSS = f"""
QMainWindow, QWidget {{
    background-color: {BG_MAIN};
    color: {TEXT_PRIMARY};
    font-family: "Microsoft YaHei UI", "Segoe UI", sans-serif;
    font-size: 13px;
}}

QLabel, QCheckBox {{
    background-color: transparent;
}}

QGroupBox {{
    background-color: {BG_PANEL};
    border: 1px solid {BORDER_SUBTLE};
    border-radius: 8px;
    margin-top: 12px;
    padding: 12px 10px 10px 10px;
    font-weight: 600;
    color: {COLOR_CYAN};
}}
QGroupBox::title {{
    subcontrol-origin: margin;
    left: 12px;
    padding: 0 6px;
    background-color: {BG_MAIN};
}}

QFrame#TopBar {{
    background-color: {BG_PANEL};
    border-bottom: 1px solid {BORDER_SUBTLE};
}}

QFrame#MetricCard {{
    background-color: {BG_CARD};
    border: 1px solid {BORDER_SUBTLE};
    border-radius: 8px;
}}

QFrame#FaultBanner {{
    background-color: #450A0A;
    border: 1px solid {COLOR_RED};
    border-radius: 6px;
}}

QTabWidget::pane {{
    border: 1px solid {BORDER_SUBTLE};
    border-radius: 6px;
    background-color: {BG_MAIN};
    top: -1px;
}}
QTabBar::tab {{
    background-color: {BG_PANEL};
    color: {TEXT_SECONDARY};
    border: 1px solid {BORDER_SUBTLE};
    border-bottom: none;
    border-top-left-radius: 6px;
    border-top-right-radius: 6px;
    padding: 8px 18px;
    margin-right: 4px;
    font-weight: 600;
}}
QTabBar::tab:selected {{
    background-color: {BG_CARD};
    color: {COLOR_CYAN};
    border-color: {COLOR_CYAN};
}}
QTabBar::tab:hover:!selected {{
    color: {TEXT_PRIMARY};
    background-color: #1A2942;
}}

QLineEdit, QSpinBox, QDoubleSpinBox, QComboBox {{
    background-color: {BG_INPUT};
    color: {TEXT_PRIMARY};
    border: 1px solid {BORDER_SUBTLE};
    border-radius: 5px;
    padding: 5px 8px;
    min-height: 20px;
}}
QLineEdit:focus, QSpinBox:focus, QDoubleSpinBox:focus, QComboBox:focus {{
    border-color: {BORDER_FOCUS};
}}
QComboBox QAbstractItemView {{
    background-color: {BG_PANEL};
    color: {TEXT_PRIMARY};
    selection-background-color: #1E3A5F;
    border: 1px solid {BORDER_SUBTLE};
}}

QPushButton {{
    background-color: #1E3352;
    color: {TEXT_PRIMARY};
    border: 1px solid {BORDER_SUBTLE};
    border-radius: 5px;
    padding: 6px 14px;
    font-weight: 600;
}}
QPushButton:hover {{
    background-color: #27446E;
    border-color: {COLOR_CYAN};
}}
QPushButton:pressed {{
    background-color: #162640;
}}
QPushButton:disabled {{
    background-color: #131D2E;
    color: {TEXT_MUTED};
    border-color: #1E293B;
}}
QPushButton#PrimaryBtn {{
    background-color: #0284C7;
    border-color: {COLOR_CYAN};
    color: #FFFFFF;
}}
QPushButton#PrimaryBtn:hover {{
    background-color: #0369A1;
}}
QPushButton#SuccessBtn {{
    background-color: #15803D;
    border-color: {COLOR_GREEN};
    color: #FFFFFF;
}}
QPushButton#SuccessBtn:hover {{
    background-color: #166534;
}}
QPushButton#WarningBtn {{
    background-color: #B45309;
    border-color: {COLOR_AMBER};
    color: #FFFFFF;
}}
QPushButton#WarningBtn:hover {{
    background-color: #92400E;
}}
QPushButton#DangerBtn {{
    background-color: #991B1B;
    border-color: {COLOR_RED};
    color: #FFFFFF;
}}
QPushButton#DangerBtn:hover {{
    background-color: #7F1D1D;
}}

QSlider::groove:horizontal {{
    height: 6px;
    background: {BG_INPUT};
    border: 1px solid {BORDER_SUBTLE};
    border-radius: 3px;
}}
QSlider::handle:horizontal {{
    background: {COLOR_CYAN};
    border: 1px solid #E0F2FE;
    width: 16px;
    margin: -6px 0;
    border-radius: 8px;
}}
QSlider::sub-page:horizontal {{
    background: #0284C7;
    border-radius: 3px;
}}

QProgressBar {{
    background-color: {BG_INPUT};
    border: 1px solid {BORDER_SUBTLE};
    border-radius: 5px;
    text-align: center;
    color: {TEXT_PRIMARY};
    font-weight: 600;
    min-height: 20px;
}}
QProgressBar::chunk {{
    background-color: #0284C7;
    border-radius: 4px;
}}

QTableWidget, QPlainTextEdit {{
    background-color: {BG_INPUT};
    color: {TEXT_PRIMARY};
    border: 1px solid {BORDER_SUBTLE};
    border-radius: 6px;
    gridline-color: #1E2D45;
    selection-background-color: #1E3A5F;
}}
QHeaderView::section {{
    background-color: {BG_CARD};
    color: {TEXT_SECONDARY};
    padding: 5px 8px;
    border: none;
    border-right: 1px solid {BORDER_SUBTLE};
    border-bottom: 1px solid {BORDER_SUBTLE};
    font-weight: 600;
}}

QStatusBar {{
    background-color: {BG_PANEL};
    color: {TEXT_SECONDARY};
    border-top: 1px solid {BORDER_SUBTLE};
}}
"""
