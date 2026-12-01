"""OTA 后台异步工作线程（支持以太网 TCP :5020 查询/升级/切入 Boot 与串口 YMODEM-1K 刷机）。"""

from __future__ import annotations

import threading
from pathlib import Path

import serial
from PySide6.QtCore import QThread, Signal

from smartedge_host.protocol.ota_protocol import (
    OTA_NET_DEFAULT_PORT,
    OtaTcpClient,
    parse_ota_bytes,
    push_ota_via_tcp,
)
from smartedge_host.protocol.ymodem import YmodemSender


class OtaWorker(QThread):
    """独立 QThread 执行耗时的以太网 OTA 或串口 YMODEM 刷机，绝不阻塞 UI 主线程。"""

    log_message = Signal(str)
    progress_changed = Signal(int, int, float)  # sent_bytes, total_bytes, speed_kbps
    device_info_ready = Signal(object)  # OtaDeviceInfo
    finished_result = Signal(bool, str)

    def __init__(
        self,
        mode: str,
        *,
        host: str = "",
        port: int = OTA_NET_DEFAULT_PORT,
        ota_path: Path | None = None,
        auto_reboot: bool = True,
        wait_confirm: bool = True,
        confirm_poll_interval_s: float = 2.0,
        serial_port: str = "",
        baudrate: int = 115200,
        auto_menu_1: bool = True,
        parent=None,
    ) -> None:
        super().__init__(parent)
        self._mode = mode
        self._host = host
        self._port = port
        self._ota_path = ota_path
        self._auto_reboot = auto_reboot
        self._wait_confirm = wait_confirm
        self._confirm_poll_interval_s = confirm_poll_interval_s
        self._serial_port = serial_port
        self._baudrate = baudrate
        self._auto_menu_1 = auto_menu_1
        self._cancel_evt = threading.Event()
        self._cli_lock = threading.Lock()
        self._active_client: OtaTcpClient | None = None

    @property
    def mode(self) -> str:
        """返回当前 OTA 工作线程任务模式（eth_* / ymodem_flash）。"""
        return self._mode

    def _set_active_client(self, cli: OtaTcpClient | None) -> None:
        should_close = False
        with self._cli_lock:
            self._active_client = cli
            if cli is not None and self._cancel_evt.is_set():
                should_close = True
        if should_close and cli is not None:
            cli.close()

    def cancel(self) -> None:
        """请求中断正在进行的升级或查询任务，并主动关闭活跃 TCP Socket 立即解除阻塞。"""
        self._cancel_evt.set()
        with self._cli_lock:
            cli = self._active_client
        if cli is not None:
            cli.close()

    def run(self) -> None:
        try:
            if self._mode == "eth_query":
                self._run_eth_query()
            elif self._mode == "eth_upgrade":
                self._run_eth_upgrade()
            elif self._mode == "eth_enter_boot":
                self._run_eth_enter_boot()
            elif self._mode == "ymodem_flash":
                self._run_ymodem_flash()
            else:
                self.finished_result.emit(False, f"未知 OTA 任务类型：{self._mode}")
        except InterruptedError as exc:
            self.log_message.emit(f"[取消] {exc}")
            self.finished_result.emit(False, str(exc))
        except Exception as exc:
            if self._cancel_evt.is_set():
                self.log_message.emit("[取消] OTA 任务已中断")
                self.finished_result.emit(False, "OTA 任务已取消")
            else:
                self.log_message.emit(f"[错误] {exc}")
                self.finished_result.emit(False, str(exc))

    def _run_eth_query(self) -> None:
        self.log_message.emit(f"正在查询 {self._host}:{self._port} 设备 OTA 状态...")
        cli = OtaTcpClient(self._host, self._port, timeout=3.5)
        self._set_active_client(cli)
        try:
            cli.connect()
            info = cli.query()
        except OSError as exc:
            if self._cancel_evt.is_set():
                raise InterruptedError("设备查询已取消") from exc
            raise
        finally:
            self._set_active_client(None)
            cli.close()
        self.device_info_ready.emit(info)
        mode_str = "OTA-SLOT-A" if info.is_ota_build else "SINGLE-APP"
        self.log_message.emit(
            f"查询成功：v{info.version} [{mode_str}], state={info.meta_state_str}, "
            f"seq={info.meta_seq}, attempts={info.boot_attempts}/3, owner={info.active_owner_str}"
        )
        self.finished_result.emit(True, f"查询成功（v{info.version}, {info.meta_state_str}）")

    def _run_eth_upgrade(self) -> None:
        if self._ota_path is None:
            raise ValueError("未选择 .ota 固件文件")
        ota_bytes = self._ota_path.read_bytes()
        final_info = push_ota_via_tcp(
            self._host,
            self._port,
            ota_bytes,
            auto_reboot=self._auto_reboot,
            wait_confirm=self._wait_confirm,
            confirm_poll_interval_s=self._confirm_poll_interval_s,
            cancel_evt=self._cancel_evt,
            on_client_change=self._set_active_client,
            progress_cb=lambda cur, tot, kbps: self.progress_changed.emit(cur, tot, kbps),
            log_cb=lambda msg: self.log_message.emit(msg),
        )
        if final_info is not None:
            self.device_info_ready.emit(final_info)
            self.finished_result.emit(
                True, f"以太网 OTA 完成并已确认新版本 v{final_info.version}！"
            )
        else:
            self.finished_result.emit(True, "以太网 OTA 固件推送与提交完成。")

    def _run_eth_enter_boot(self) -> None:
        self.log_message.emit(f"向 {self._host}:{self._port} 发送切入 Bootloader 指令...")
        cli = OtaTcpClient(self._host, self._port, timeout=4.0)
        self._set_active_client(cli)
        try:
            cli.connect()
            delay_ms = cli.reboot(enter_ymodem=True)
        except OSError as exc:
            if self._cancel_evt.is_set():
                raise InterruptedError("切入 Bootloader 请求已取消") from exc
            raise
        finally:
            self._set_active_client(None)
            cli.close()
        self.log_message.emit(
            f"设备已确认，将在 {delay_ms} ms 后停机进入 Bootloader 串口救砖菜单。"
        )
        self.finished_result.emit(True, "设备已切入 Bootloader（请使用串口 YMODEM 刷机）")

    def _run_ymodem_flash(self) -> None:
        if self._ota_path is None:
            raise ValueError("未选择 .ota 固件文件")
        if not self._serial_port:
            raise ValueError("未选择目标串口 COM 口")
        ota_bytes = self._ota_path.read_bytes()
        # 刷机前二次离线完整性校验，防止文件选定后在磁盘被篡改或截断
        pkg = parse_ota_bytes(ota_bytes)
        self.log_message.emit(
            f"固件二次校验通过：v{pkg.version} ({pkg.total_size} B, SHA256={pkg.image_sha256[:16]}...)"
        )

        self.log_message.emit(
            f"打开串口 {self._serial_port} ({self._baudrate}-8N1) 准备 YMODEM-1K 刷机..."
        )
        ser = serial.Serial(
            port=self._serial_port,
            baudrate=self._baudrate,
            bytesize=serial.EIGHTBITS,
            parity=serial.PARITY_NONE,
            stopbits=serial.STOPBITS_ONE,
            timeout=0.1,
            write_timeout=2.0,
        )
        try:
            ser.reset_input_buffer()
            sender = YmodemSender(
                ser,
                handshake_timeout_s=25.0,
                ack_timeout_s=6.0,
                auto_send_menu_1=self._auto_menu_1,
                cancel_evt=self._cancel_evt,
                progress_cb=lambda cur, tot, kbps: self.progress_changed.emit(cur, tot, kbps),
                log_cb=lambda msg: self.log_message.emit(msg),
            )
            sender.send(ota_bytes, filename=self._ota_path.name)
        finally:
            try:
                ser.close()
            except Exception:
                pass
            self.log_message.emit(f"已关闭并释放串口 {self._serial_port}。")
        self.finished_result.emit(True, "串口 YMODEM-1K 刷机完成！")
