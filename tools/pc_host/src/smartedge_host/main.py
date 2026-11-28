"""SmartEdge_F407 PC 上位机程序入口。"""

from __future__ import annotations

import sys

from PySide6.QtWidgets import QApplication

from smartedge_host.ui.main_window import MainWindow
from smartedge_host.ui.theme import DARK_INDUSTRIAL_QSS, configure_pyqtgraph_theme


def main() -> int:
    """启动 SmartEdge_F407 PySide6 桌面应用。"""
    configure_pyqtgraph_theme()
    app = QApplication(sys.argv)
    app.setApplicationName("SmartEdge_F407_Host")
    app.setStyleSheet(DARK_INDUSTRIAL_QSS)

    win = MainWindow()
    win.show()
    return app.exec()


if __name__ == "__main__":
    raise SystemExit(main())
