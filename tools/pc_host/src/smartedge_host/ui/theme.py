"""极简白色直角工业仪表盘主题配色与 QSS 样式定义。"""

from __future__ import annotations

import pyqtgraph as pg

# 极简白色直角色板（纯白卡片 + 浅灰画布 + 1px 细线 + 高对比度工业语义色）
BG_MAIN = "#F4F6F9"
BG_PANEL = "#FFFFFF"
BG_CARD = "#FFFFFF"
BG_INPUT = "#FFFFFF"
BG_SURFACE_ALT = "#F8FAFC"
BORDER_SUBTLE = "#DCE2EA"
BORDER_STRONG = "#CBD5E1"
BORDER_FOCUS = "#1D4ED8"

TEXT_PRIMARY = "#111827"
TEXT_SECONDARY = "#4B5563"
TEXT_MUTED = "#6B7280"

COLOR_PRIMARY = "#1D4ED8"
COLOR_CYAN = "#0284C7"
COLOR_GREEN = "#15803D"
COLOR_AMBER = "#B45309"
COLOR_RED = "#DC2626"
COLOR_PURPLE = "#6D28D9"


def configure_pyqtgraph_theme() -> None:
    """初始化 pyqtgraph 全局纯白抗锯齿渲染参数。"""
    pg.setConfigOptions(
        background=BG_PANEL,
        foreground=TEXT_SECONDARY,
        antialias=True,
    )


LIGHT_MINIMAL_QSS = f"""
QMainWindow, QWidget {{
    background-color: {BG_MAIN};
    color: {TEXT_PRIMARY};
    font-family: "Microsoft YaHei UI", "Segoe UI", sans-serif;
    font-size: 13px;
}}

QLabel, QCheckBox {{
    background-color: transparent;
}}

QScrollArea {{
    background-color: transparent;
    border: none;
}}

QGroupBox {{
    background-color: {BG_PANEL};
    border: 1px solid {BORDER_SUBTLE};
    border-radius: 0px;
    margin-top: 0px;
    padding: 26px 10px 9px 10px;
    font-weight: 600;
    color: {TEXT_PRIMARY};
}}
QGroupBox::title {{
    subcontrol-origin: border;
    subcontrol-position: top left;
    top: 7px;
    left: 10px;
    padding: 0 2px;
    background-color: transparent;
    color: {TEXT_SECONDARY};
    font-size: 12px;
    font-weight: 700;
}}

QFrame#TopBar {{
    background-color: {BG_PANEL};
    border: none;
    border-bottom: 1px solid {BORDER_SUBTLE};
    border-radius: 0px;
}}

QFrame#MetricCard {{
    background-color: {BG_CARD};
    border: 1px solid {BORDER_SUBTLE};
    border-radius: 0px;
}}

QFrame#FaultBanner {{
    background-color: #FEF2F2;
    border: 1px solid #FECACA;
    border-left: 3px solid {COLOR_RED};
    border-radius: 0px;
}}

QTabWidget::pane {{
    border: 1px solid {BORDER_SUBTLE};
    border-radius: 0px;
    background-color: {BG_MAIN};
    top: -1px;
}}
QTabBar::tab {{
    background-color: {BG_MAIN};
    color: {TEXT_SECONDARY};
    border: 1px solid transparent;
    border-bottom: 1px solid {BORDER_SUBTLE};
    border-radius: 0px;
    padding: 7px 18px;
    margin-right: 2px;
    font-weight: 600;
}}
QTabBar::tab:selected {{
    background-color: {BG_PANEL};
    color: {COLOR_PRIMARY};
    border: 1px solid {BORDER_SUBTLE};
    border-top: 2px solid {COLOR_PRIMARY};
    border-bottom: 1px solid {BG_PANEL};
}}
QTabBar::tab:hover:!selected {{
    color: {TEXT_PRIMARY};
    background-color: #EBEEF4;
}}

QLineEdit, QComboBox {{
    background-color: {BG_INPUT};
    color: {TEXT_PRIMARY};
    border: 1px solid {BORDER_STRONG};
    border-radius: 0px;
    padding: 4px 8px;
    min-height: 20px;
}}
QSpinBox, QDoubleSpinBox {{
    background-color: {BG_INPUT};
    color: {TEXT_PRIMARY};
    border: 1px solid {BORDER_STRONG};
    border-radius: 0px;
    padding: 4px 20px 4px 8px;
    min-height: 20px;
}}
QLineEdit:focus, QSpinBox:focus, QDoubleSpinBox:focus, QComboBox:focus {{
    border-color: {BORDER_FOCUS};
}}
QLineEdit:read-only {{
    background-color: {BG_SURFACE_ALT};
    color: {TEXT_SECONDARY};
}}
QLineEdit:disabled, QSpinBox:disabled, QDoubleSpinBox:disabled, QComboBox:disabled {{
    background-color: #F3F4F6;
    color: #9CA3AF;
    border-color: #E5E7EB;
}}
QComboBox QAbstractItemView {{
    background-color: {BG_PANEL};
    color: {TEXT_PRIMARY};
    selection-background-color: #EFF6FF;
    selection-color: {COLOR_PRIMARY};
    border: 1px solid {BORDER_STRONG};
    border-radius: 0px;
    outline: 0;
}}

QCheckBox {{
    spacing: 6px;
    color: {TEXT_PRIMARY};
}}

QPushButton {{
    background-color: {BG_PANEL};
    color: {TEXT_PRIMARY};
    border: 1px solid {BORDER_STRONG};
    border-radius: 0px;
    padding: 5px 13px;
    font-weight: 600;
}}
QPushButton:hover {{
    background-color: #F1F5F9;
    border-color: #94A3B8;
}}
QPushButton:pressed {{
    background-color: #E2E8F0;
}}
QPushButton:disabled {{
    background-color: #F3F4F6;
    color: #9CA3AF;
    border-color: #E5E7EB;
}}
QPushButton#PrimaryBtn {{
    background-color: {COLOR_PRIMARY};
    border-color: {COLOR_PRIMARY};
    color: #FFFFFF;
}}
QPushButton#PrimaryBtn:hover {{
    background-color: #1E40AF;
    border-color: #1E40AF;
}}
QPushButton#PrimaryBtn:pressed {{
    background-color: #1E3A8A;
}}
QPushButton#SuccessBtn {{
    background-color: {BG_PANEL};
    border-color: #86EFAC;
    color: {COLOR_GREEN};
}}
QPushButton#SuccessBtn:hover {{
    background-color: #ECFDF5;
    border-color: {COLOR_GREEN};
}}
QPushButton#WarningBtn {{
    background-color: {BG_PANEL};
    border-color: #FCD34D;
    color: {COLOR_AMBER};
}}
QPushButton#WarningBtn:hover {{
    background-color: #FFFBEB;
    border-color: {COLOR_AMBER};
}}
QPushButton#OutlineDangerBtn {{
    background-color: {BG_PANEL};
    border-color: #FCA5A5;
    color: {COLOR_RED};
}}
QPushButton#OutlineDangerBtn:hover {{
    background-color: #FEF2F2;
    border-color: {COLOR_RED};
}}
QPushButton#DangerBtn {{
    background-color: {COLOR_RED};
    border-color: {COLOR_RED};
    color: #FFFFFF;
}}
QPushButton#DangerBtn:hover {{
    background-color: #B91C1C;
    border-color: #B91C1C;
}}
QPushButton#PrimaryBtn:disabled,
QPushButton#SuccessBtn:disabled,
QPushButton#WarningBtn:disabled,
QPushButton#OutlineDangerBtn:disabled,
QPushButton#DangerBtn:disabled {{
    background-color: #F3F4F6;
    border-color: #E5E7EB;
    color: #9CA3AF;
}}

QSlider::groove:horizontal {{
    height: 4px;
    background: #E2E8F0;
    border: none;
    border-radius: 0px;
}}
QSlider::handle:horizontal {{
    background: {COLOR_PRIMARY};
    border: 1px solid {COLOR_PRIMARY};
    width: 12px;
    height: 12px;
    margin: -5px 0;
    border-radius: 0px;
}}
QSlider::handle:horizontal:disabled {{
    background: #CBD5E1;
    border-color: #CBD5E1;
}}
QSlider::sub-page:horizontal {{
    background: {COLOR_PRIMARY};
    border-radius: 0px;
}}

QProgressBar {{
    background-color: #EEF2F6;
    border: 1px solid {BORDER_SUBTLE};
    border-radius: 0px;
    text-align: center;
    color: #1E3A8A;
    font-weight: 700;
    min-height: 20px;
}}
QProgressBar::chunk {{
    background-color: #BFDBFE;
    border-right: 2px solid {COLOR_PRIMARY};
    border-radius: 0px;
}}

QTableWidget {{
    background-color: {BG_PANEL};
    alternate-background-color: {BG_SURFACE_ALT};
    color: {TEXT_PRIMARY};
    border: 1px solid {BORDER_SUBTLE};
    border-radius: 0px;
    gridline-color: #E5E7EB;
    selection-background-color: #EFF6FF;
    selection-color: {TEXT_PRIMARY};
}}
QPlainTextEdit {{
    background-color: {BG_SURFACE_ALT};
    color: {TEXT_PRIMARY};
    border: 1px solid {BORDER_SUBTLE};
    border-radius: 0px;
    selection-background-color: #DBEAFE;
    selection-color: {TEXT_PRIMARY};
}}
QHeaderView::section {{
    background-color: {BG_SURFACE_ALT};
    color: {TEXT_SECONDARY};
    padding: 5px 8px;
    border: none;
    border-right: 1px solid {BORDER_SUBTLE};
    border-bottom: 1px solid {BORDER_SUBTLE};
    border-radius: 0px;
    font-weight: 600;
}}

QSplitter::handle {{
    background-color: {BORDER_SUBTLE};
}}
QSplitter::handle:horizontal {{
    width: 2px;
}}
QSplitter::handle:vertical {{
    height: 2px;
}}

QScrollBar:vertical {{
    background: {BG_MAIN};
    width: 8px;
    margin: 0;
    border: none;
}}
QScrollBar::handle:vertical {{
    background: #CBD5E1;
    min-height: 24px;
    border-radius: 0px;
}}
QScrollBar::handle:vertical:hover {{
    background: #94A3B8;
}}
QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical {{
    height: 0px;
}}
QScrollBar:horizontal {{
    background: {BG_MAIN};
    height: 8px;
    margin: 0;
    border: none;
}}
QScrollBar::handle:horizontal {{
    background: #CBD5E1;
    min-width: 24px;
    border-radius: 0px;
}}
QScrollBar::handle:horizontal:hover {{
    background: #94A3B8;
}}
QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal {{
    width: 0px;
}}

QStatusBar {{
    background-color: {BG_PANEL};
    color: {TEXT_SECONDARY};
    border-top: 1px solid {BORDER_SUBTLE};
}}
QStatusBar::item {{
    border: none;
}}
"""

# 兼容既有导出名，统一指向极简白色直角主题
DARK_INDUSTRIAL_QSS = LIGHT_MINIMAL_QSS
