"""USART1 调试串口后台工作线程（按需打开、随时释放 COM 口）。"""

from __future__ import annotations

import queue
import threading

import serial
from serial.tools import list_ports
from PySide6.QtCore import QThread, Signal


def enumerate_serial_ports() -> list[tuple[str, str]]:
    """枚举当前系统可用串口，返回 [(设备名, 展示标签), ...]。"""
    ports = sorted(list_ports.comports(), key=lambda p: p.device)
    result: list[tuple[str, str]] = []
    for p in ports:
        desc = p.description or "Serial Port"
        result.append((p.device, f"{p.device} — {desc}"))
    return result


class SerialWorker(QThread):
    """独立串口收发线程，避免串口读写阻塞 UI 或残留未释放句柄。"""

    status_changed = Signal(bool, str)
    line_received = Signal(str)

    def __init__(self, port: str, baudrate: int = 115200, parent=None) -> None:
        super().__init__(parent)
        self._port = port
        self._baudrate = baudrate
        self._stop_evt = threading.Event()
        self._tx_queue: queue.Queue[str] = queue.Queue()

    def send_command(self, cmd: str) -> None:
        """向串口发送一行 CLI 命令（自动追加 CRLF）。"""
        text = cmd.rstrip("\r\n") + "\r\n"
        self._tx_queue.put(text)

    def stop(self) -> None:
        """关闭串口并等待线程退出。"""
        self._stop_evt.set()
        self.wait(2500)

    def run(self) -> None:
        ser: serial.Serial | None = None
        try:
            ser = serial.Serial(
                port=self._port,
                baudrate=self._baudrate,
                bytesize=serial.EIGHTBITS,
                parity=serial.PARITY_NONE,
                stopbits=serial.STOPBITS_ONE,
                timeout=0.1,
                write_timeout=1.0,
            )
            self.status_changed.emit(True, f"串口已打开: {self._port} ({self._baudrate}-8N1)")
        except serial.SerialException as exc:
            self.status_changed.emit(False, f"打开串口 {self._port} 失败: {exc}")
            return

        buf = bytearray()
        try:
            while not self._stop_evt.is_set():
                # 先发送待发 CLI 命令
                while not self._tx_queue.empty():
                    try:
                        line = self._tx_queue.get_nowait()
                        ser.write(line.encode("utf-8", errors="replace"))
                    except queue.Empty:
                        break
                    except serial.SerialException as exc:
                        self.status_changed.emit(False, f"串口发送异常: {exc}")
                        return

                # 读取串口返回数据（带 100 ms 超时，确保 stop() 能快速响应）
                try:
                    waiting = ser.in_waiting
                    chunk = ser.read(waiting if waiting > 0 else 1)
                except serial.SerialException as exc:
                    self.status_changed.emit(False, f"串口读取中断: {exc}")
                    return

                if chunk:
                    buf.extend(chunk)
                    while b"\n" in buf:
                        idx = buf.index(b"\n")
                        raw_line = bytes(buf[: idx + 1])
                        del buf[: idx + 1]
                        text = raw_line.decode("utf-8", errors="replace").rstrip("\r\n")
                        self.line_received.emit(text)
                    # 若固件仅输出 "> " 提示符且无换行，也保留至下次或缓冲区超长时吐出
                    if len(buf) > 512:
                        text = bytes(buf).decode("utf-8", errors="replace")
                        buf.clear()
                        self.line_received.emit(text)
        finally:
            if ser is not None and ser.is_open:
                try:
                    ser.close()
                except Exception:
                    pass
            self.status_changed.emit(False, f"串口已关闭: {self._port}")
