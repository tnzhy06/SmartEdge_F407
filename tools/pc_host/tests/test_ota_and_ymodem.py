"""O5 OTA 协议、YMODEM-1K、0x01F0 非破坏性自检与 Tab 5 无头 UI 自动化测试。"""

from __future__ import annotations

import os
import queue
import socket
import struct
import threading
import time
from pathlib import Path

import pytest

from smartedge_host.protocol.mock_device import MockSmartEdgeDevice
from smartedge_host.protocol.modbus_tcp import ModbusExceptionError
from smartedge_host.protocol.models import REG_OTA_CTRL, REG_OTA_MAGIC
from smartedge_host.protocol.ota_protocol import (
    MockOtaTcpServer,
    OTA_FLASH_SLOT_A_VTOR,
    OTA_IMG_HEADER_SIZE,
    OTA_NET_RESP_BIT,
    OTA_PAYLOAD_MAX_SIZE,
    OtaTcpClient,
    ST_OK,
    StreamDesyncError,
    build_ota_package,
    pack_ota_frame,
    parse_ota_bytes,
    push_ota_via_tcp,
    recv_ota_frame,
    validate_vector_table,
)
from smartedge_host.protocol.selftest import run_modbus_selftest
from smartedge_host.protocol.ymodem import (
    YMODEM_ACK,
    YMODEM_CAN,
    YMODEM_CRC,
    YMODEM_EOT,
    YMODEM_NAK,
    YMODEM_SOH,
    YMODEM_STX,
    YmodemSender,
    crc16_xmodem,
)

ACK = bytes([YMODEM_ACK])
CAN = bytes([YMODEM_CAN])
CRC_REQ = bytes([YMODEM_CRC])
EOT = bytes([YMODEM_EOT])
NAK = bytes([YMODEM_NAK])
SOH = bytes([YMODEM_SOH])
STX = bytes([YMODEM_STX])


def _make_valid_slot_a_payload(size: int = 3500) -> bytes:
    """构造带合法 Cortex-M4 Slot A 向量表 (0x08020200+) 的仿真 App 二进制载荷。"""
    assert size >= 256
    buf = bytearray(b"\xAA" * size)
    # MSP = 0x20020000, Reset + 14 个核心异常向量均落在 Slot A 载荷区间且 Thumb 位为 1
    vecs = [0x20020000] + [OTA_FLASH_SLOT_A_VTOR + 0x40 + i * 4 + 1 for i in range(15)]
    struct.pack_into("<16I", buf, 0, *vecs)
    for i in range(64, size):
        buf[i] = (i * 37 + 13) & 0xFF
    return bytes(buf)


def test_ota_package_roundtrip_and_integrity_checks() -> None:
    payload = _make_valid_slot_a_payload(4096)
    ota_bytes = build_ota_package(
        payload, version=(1, 2, 3), git_rev="a1b2c3d", build_ts=1796000000
    )
    assert len(ota_bytes) == OTA_IMG_HEADER_SIZE + len(payload)

    info = parse_ota_bytes(ota_bytes)
    assert info.version == "1.2.3"
    assert info.git_rev == "a1b2c3d"
    assert info.image_size == 4096
    assert info.total_size == 4096 + OTA_IMG_HEADER_SIZE
    assert info.msp == 0x20020000
    assert info.reset_handler == OTA_FLASH_SLOT_A_VTOR + 0x41
    assert info.slot_free_bytes == 384 * 1024 - info.total_size

    # 篡改载荷 1 字节 -> CRC32/SHA-256 必须拦截
    tampered = bytearray(ota_bytes)
    tampered[-1] ^= 0x01
    with pytest.raises(ValueError, match="CRC32|SHA-256"):
        parse_ota_bytes(bytes(tampered))

    # 单工程向量表误打包（即使 Reset_Handler 巧合 > 0x08020200，但 SysTick 指向 0x08007001）必须拦截
    bad_vec_payload = bytearray(_make_valid_slot_a_payload(2048))
    struct.pack_into("<I", bad_vec_payload, 15 * 4, 0x08007001)
    with pytest.raises(ValueError, match="向量"):
        validate_vector_table(bytes(bad_vec_payload))

    # 超出 384 KB 槽位上限必须拦截
    with pytest.raises(ValueError):
        build_ota_package(b"\x00" * (OTA_PAYLOAD_MAX_SIZE + 4))


def test_eth_ota_push_end_to_end_and_single_app_rejection() -> None:
    payload = _make_valid_slot_a_payload(5200)
    ota_bytes = build_ota_package(payload, version=(1, 2, 3), git_rev="deadbeef")

    # 1. OTA-SLOT-A 模式完整推送 + 重启 + 自动确认
    srv = MockOtaTcpServer(is_ota_build=True, version=(1, 1, 0), confirm_delay_s=0.08)
    progress_events: list[tuple[int, int]] = []
    try:
        final_info = push_ota_via_tcp(
            "127.0.0.1",
            srv.port,
            ota_bytes,
            auto_reboot=True,
            wait_confirm=True,
            confirm_timeout_s=5.0,
            confirm_poll_interval_s=0.1,
            progress_cb=lambda cur, tot, _kbps: progress_events.append((cur, tot)),
        )
        assert final_info is not None
        assert final_info.version == "1.2.3"
        assert final_info.git_rev == "deadbeef"
        assert final_info.meta_state_str == "CONFIRMED"
        assert final_info.meta_seq >= 5
        assert progress_events and progress_events[-1] == (len(ota_bytes), len(ota_bytes))

        # 触发切入 Bootloader 菜单
        with OtaTcpClient("127.0.0.1", srv.port, timeout=2.0) as cli:
            delay_ms = cli.reboot(enter_ymodem=True)
            assert delay_ms == 200
        assert srv.reboot_requests == [False, True]
    finally:
        srv.close()

    # 2. 单工程固件应被安全拒绝
    srv_single = MockOtaTcpServer(is_ota_build=False, version=(1, 0, 0))
    try:
        with pytest.raises(RuntimeError, match="单工程"):
            push_ota_via_tcp("127.0.0.1", srv_single.port, ota_bytes)
    finally:
        srv_single.close()


def test_ota_tcp_client_late_ack_drain_and_desync_guards() -> None:
    """验证 OtaTcpClient 迟到 ACK 排空、单发 CRC 损坏重试与半帧超时防错拍。"""
    # 1. 迟到 ACK 排空：首包超 0.15 s 后同时返回 seq1 与 seq2 的 ACK
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.bind(("127.0.0.1", 0))
    srv.listen(1)
    port = srv.getsockname()[1]

    def late_ack_server() -> None:
        conn, _ = srv.accept()
        with conn:
            c1, _, _, s1, off1, p1 = recv_ota_frame(conn)
            c2, _, _, s2, off2, p2 = recv_ota_frame(conn)
            conn.sendall(pack_ota_frame(c1 | OTA_NET_RESP_BIT, s1, arg0=off1 + len(p1), status=ST_OK))
            conn.sendall(pack_ota_frame(c2 | OTA_NET_RESP_BIT, s2, arg0=off2 + len(p2), status=ST_OK))

    t = threading.Thread(target=late_ack_server, daemon=True)
    t.start()
    try:
        with OtaTcpClient("127.0.0.1", port, timeout=1.0) as cli:
            st, next_off = cli.send_chunk(0, b"\x11\x22\x33\x44", retries=2, chunk_timeout=0.15)
            assert st == ST_OK
            assert next_off == 4
    finally:
        srv.close()
        t.join(timeout=2.0)

    # 2. 单发响应 CRC 损坏 -> 触发重试并在第 2 次成功
    srv2 = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv2.bind(("127.0.0.1", 0))
    srv2.listen(1)
    port2 = srv2.getsockname()[1]

    def bad_crc_once_server() -> None:
        conn, _ = srv2.accept()
        with conn:
            c1, _, _, s1, off1, p1 = recv_ota_frame(conn)
            bad = bytearray(pack_ota_frame(c1 | OTA_NET_RESP_BIT, s1, arg0=off1 + len(p1), status=ST_OK))
            bad[-1] ^= 0xFF
            conn.sendall(bytes(bad))
            c2, _, _, s2, off2, p2 = recv_ota_frame(conn)
            conn.sendall(pack_ota_frame(c2 | OTA_NET_RESP_BIT, s2, arg0=off2 + len(p2), status=ST_OK))

    t2 = threading.Thread(target=bad_crc_once_server, daemon=True)
    t2.start()
    try:
        with OtaTcpClient("127.0.0.1", port2, timeout=1.0) as cli:
            st, next_off = cli.send_chunk(0, b"\x55\x66\x77\x88", retries=2, chunk_timeout=0.5)
            assert st == ST_OK
            assert next_off == 4
    finally:
        srv2.close()
        t2.join(timeout=2.0)

    # 3. 半帧超时 -> 立即抛出 StreamDesyncError（不在脏流上重试）
    srv3 = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv3.bind(("127.0.0.1", 0))
    srv3.listen(1)
    port3 = srv3.getsockname()[1]

    def half_frame_server() -> None:
        conn, _ = srv3.accept()
        with conn:
            recv_ota_frame(conn)
            conn.sendall(b"OTAP\x01")
            time.sleep(0.4)

    t3 = threading.Thread(target=half_frame_server, daemon=True)
    t3.start()
    try:
        with OtaTcpClient("127.0.0.1", port3, timeout=0.15) as cli:
            with pytest.raises(StreamDesyncError):
                cli.send_chunk(0, b"\xAA\xBB\xCC\xDD", retries=3, chunk_timeout=0.15)
    finally:
        srv3.close()
        t3.join(timeout=2.0)


class _LoopbackYmodemPort:
    """线程安全的内存仿真串口，对齐 Bootloader/Src/boot_ymodem.c 接收状态机。"""

    def __init__(
        self,
        *,
        inject_nak_on_blk: int = 2,
        inject_crc_retry_on_blk1: bool = False,
        emit_menu: bool = True,
        realistic_banner: bool = False,
    ) -> None:
        self._rx_from_dev: queue.Queue[bytes] = queue.Queue()
        self._tx_to_dev: queue.Queue[bytes] = queue.Queue()
        self._buf = bytearray()
        self.received_filename = ""
        self.received_filesize = 0
        self.received_data = bytearray()
        self.saw_menu_1 = False
        self.saw_can = False
        self.blk1_retransmits = 0
        self._stop = threading.Event()
        self._inject_nak_on_blk = inject_nak_on_blk
        self._inject_crc_retry_on_blk1 = inject_crc_retry_on_blk1
        self._emit_menu = emit_menu
        self._realistic_banner = realistic_banner
        self._thread = threading.Thread(target=self._boot_receiver_loop, daemon=True)
        self._thread.start()

    def close(self) -> None:
        self._stop.set()
        self._thread.join(timeout=2.0)

    def read(self, size: int = 1) -> bytes:
        deadline = time.monotonic() + 0.1
        while len(self._buf) < size and time.monotonic() < deadline:
            try:
                self._buf.extend(self._rx_from_dev.get(timeout=0.02))
            except queue.Empty:
                break
        out = bytes(self._buf[:size])
        del self._buf[: len(out)]
        return out

    def write(self, data: bytes) -> int:
        self._tx_to_dev.put(bytes(data))
        return len(data)

    def flush(self) -> None:
        return None

    def _dev_read_exact(self, n: int, timeout_s: float = 2.0) -> bytes:
        buf = bytearray()
        deadline = time.monotonic() + timeout_s
        while len(buf) < n and time.monotonic() < deadline and not self._stop.is_set():
            try:
                buf.extend(self._tx_to_dev.get(timeout=0.05))
            except queue.Empty:
                continue
        return bytes(buf)

    def _boot_receiver_loop(self) -> None:
        tx_buf = bytearray()

        def read_n(n: int) -> bytes:
            deadline = time.monotonic() + 2.0
            while len(tx_buf) < n and time.monotonic() < deadline and not self._stop.is_set():
                try:
                    tx_buf.extend(self._tx_to_dev.get(timeout=0.05))
                except queue.Empty:
                    continue
            out = bytes(tx_buf[:n])
            del tx_buf[: len(out)]
            return out

        if self._emit_menu:
            if self._realistic_banner:
                # 严格还原 boot_main.c 含大量 ASCII 'C' 的真实横幅（SYSCLK/CSR/RTC_BKP_DR2/CONFIRMED/RECOVERY）
                self._rx_from_dev.put(
                    b"\r\n[BOOT] SmartEdge_F407 Bootloader v1.0.0 (SYSCLK=168000000 Hz, CSR=0x0C000000)\r\n"
                    b"[BOOT] Entering Recovery Mode: RTC_BKP_DR2 OTA_REQ_MAGIC\r\n"
                    b"CONFIRMED -> RECOVERY\r\n"
                    b"=== SmartEdge_F407 Bootloader Menu ===\r\n"
                    b" [1] YMODEM-1K Flash (.ota -> Slot B -> Slot A)\r\n"
                    b" [2] Show Slot A/B & Metadata Status\r\n"
                    b" [3] Boot Slot A Now\r\n"
                    b" [4] System Reboot\r\n"
                    b"Select (1-4): "
                )
            else:
                self._rx_from_dev.put(b"SmartEdge Bootloader Menu:\r\n[1] YMODEM\r\n> ")
            ch = read_n(1)
            if ch == b"1":
                self.saw_menu_1 = True
                if self._realistic_banner:
                    self._rx_from_dev.put(
                        b"1\r\n[YMODEM] Waiting for .ota file (115200-8N1, YMODEM-1K)...\r\n"
                    )

        # 发送 'C' 握手请求 Packet 0
        self._rx_from_dev.put(CRC_REQ)
        pkt0 = read_n(3 + 128 + 2)
        if len(pkt0) < 133 or pkt0[0] != SOH[0]:
            return
        body = pkt0[3:131]
        assert struct.unpack(">H", pkt0[131:133])[0] == crc16_xmodem(body)
        parts = body.split(b"\x00")
        self.received_filename = parts[0].decode("ascii")
        self.received_filesize = int(parts[1].decode("ascii").split()[0])
        self._rx_from_dev.put(ACK + CRC_REQ)

        nak_done = False
        crc_retry_done = False
        expected_blk = 1
        while not self._stop.is_set():
            hdr = read_n(1)
            if not hdr:
                return
            if hdr == CAN:
                self.saw_can = True
                return
            if hdr == EOT:
                self._rx_from_dev.put(NAK)
                hdr2 = read_n(1)
                if hdr2 == EOT:
                    self._rx_from_dev.put(ACK + CRC_REQ)
                    end_pkt = read_n(3 + 128 + 2)
                    if len(end_pkt) == 133 and end_pkt[0] == SOH[0]:
                        self._rx_from_dev.put(ACK)
                return
            blk_sz = 1024 if hdr == STX else 128
            rest = read_n(2 + blk_sz + 2)
            if len(rest) != 2 + blk_sz + 2:
                return
            blk_no, blk_inv = rest[0], rest[1]
            data = rest[2 : 2 + blk_sz]
            crc_rx = struct.unpack(">H", rest[2 + blk_sz :])[0]
            assert (blk_no ^ blk_inv) == 0xFF
            assert crc_rx == crc16_xmodem(data)
            if self._inject_crc_retry_on_blk1 and not crc_retry_done and blk_no == 1:
                crc_retry_done = True
                self.blk1_retransmits += 1
                self._rx_from_dev.put(CRC_REQ)
                continue
            if not nak_done and blk_no == self._inject_nak_on_blk:
                nak_done = True
                self._rx_from_dev.put(NAK)
                continue
            assert blk_no == (expected_blk & 0xFF)
            remain = self.received_filesize - len(self.received_data)
            self.received_data.extend(data[: max(0, min(remain, blk_sz))])
            expected_blk += 1
            self._rx_from_dev.put(ACK)


def test_ymodem_crc16_and_full_transfer_with_menu_and_nak_retry() -> None:
    assert crc16_xmodem(b"123456789") == 0x31C3

    # 2100 B = 2 x 1024 B + 1 x 128 B 尾块，完整覆盖 STX + SOH + 菜单 '1' + NAK 重传
    payload = _make_valid_slot_a_payload(1588)
    ota_bytes = build_ota_package(payload, version=(1, 1, 5))
    assert len(ota_bytes) == 2100

    port = _LoopbackYmodemPort(
        inject_nak_on_blk=2,
        inject_crc_retry_on_blk1=True,
        emit_menu=True,
        realistic_banner=True,
    )
    try:
        sender = YmodemSender(port, handshake_timeout_s=5.0, ack_timeout_s=2.0, auto_send_menu_1=True)
        sender.send(ota_bytes, filename="test_v115.ota")
    finally:
        port.close()

    assert port.saw_menu_1 is True
    assert port.blk1_retransmits == 1
    assert port.received_filename == "test_v115.ota"
    assert port.received_filesize == len(ota_bytes)
    assert bytes(port.received_data) == ota_bytes

    # 取消事件应发送 CAN 并抛出 InterruptedError
    cancel_evt = threading.Event()
    port2 = _LoopbackYmodemPort(inject_nak_on_blk=99, emit_menu=False)
    try:
        def _cancel_midway(sent: int, _tot: int, _kbps: float) -> None:
            if sent > 0:
                cancel_evt.set()

        sender2 = YmodemSender(
            port2,
            handshake_timeout_s=3.0,
            ack_timeout_s=2.0,
            auto_send_menu_1=False,
            cancel_evt=cancel_evt,
            progress_cb=_cancel_midway,
        )
        with pytest.raises(InterruptedError):
            sender2.send(ota_bytes, filename="cancel.ota")
    finally:
        port2.close()
    assert port2.saw_can is True


def test_selftest_non_destructive_0x01f0_both_ota_and_single_app() -> None:
    # 1. OTA 模式：自检 10/10 全过，且绝不误写 0xA55A 触发重启
    dev_ota = MockSmartEdgeDevice(ota_mode=True)
    dev_ota.connect()
    items_ota = run_modbus_selftest(dev_ota)
    assert len(items_ota) == 10
    assert all(i.passed for i in items_ota), [i for i in items_ota if not i.passed]
    assert dev_ota.ota_boot_triggered is False

    # 显式写入 0x01F0 = 0xA55A -> OTA 模式返回成功并置位触发标志
    dev_ota.write_single_register(REG_OTA_CTRL, REG_OTA_MAGIC)
    assert dev_ota.ota_boot_triggered is True
    assert "OTA-SLOT-A" in dev_ota.inject_cli_command("ota")

    # 2. 单工程模式：自检 10/10 全过；显式写 0xA55A 返回异常码 0x04
    dev_single = MockSmartEdgeDevice(ota_mode=False)
    dev_single.connect()
    items_single = run_modbus_selftest(dev_single)
    assert len(items_single) == 10
    assert all(i.passed for i in items_single), [i for i in items_single if not i.passed]
    with pytest.raises(ModbusExceptionError) as exc_info:
        dev_single.write_single_register(REG_OTA_CTRL, REG_OTA_MAGIC)
    assert exc_info.value.exc_code == 0x04


def test_mainwindow_tab5_ota_mock_workflow_offscreen(tmp_path: Path) -> None:
    """无头 PySide6 集成验证：Tab 5 加载 .ota -> 连接 Mock -> 查询 :5020 -> 一键推送并自动确认。"""
    os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
    from PySide6.QtWidgets import QApplication

    from smartedge_host.ui.main_window import MainWindow
    from smartedge_host.ui.theme import LIGHT_MINIMAL_QSS, configure_pyqtgraph_theme

    configure_pyqtgraph_theme()
    app = QApplication.instance() or QApplication([])
    app.setStyleSheet(LIGHT_MINIMAL_QSS)

    ota_file = tmp_path / "SmartEdge_v123.ota"
    ota_file.write_bytes(
        build_ota_package(_make_valid_slot_a_payload(3072), version=(1, 2, 3), git_rev="ui12345")
    )

    win = MainWindow()
    try:
        assert win._tabs.count() == 5
        assert win._tab_ota.load_ota_file(ota_file) is True
        assert "v1.2.3" in win._tab_ota._lbl_pkg_ver.text()

        # 切换到 Mock 模式并连接（自动启动本地 MockOtaTcpServer）
        win._conn_mode_combo.setCurrentIndex(1)
        win._toggle_modbus()
        deadline = time.monotonic() + 3.0
        while time.monotonic() < deadline and not win._modbus_connected:
            app.processEvents()
            time.sleep(0.02)
        assert win._modbus_connected is True
        assert win._mock_ota_server is not None

        # 1. 查询设备 :5020
        win._on_ota_eth_query(5020)
        deadline = time.monotonic() + 3.0
        while time.monotonic() < deadline and win._ota_worker is not None:
            app.processEvents()
            time.sleep(0.02)
        assert "v1.1.0" in win._tab_ota._lbl_dev_ver.text()

        # 2. 执行以太网 OTA 升级 + 自动重启确认
        win._on_ota_eth_upgrade(5020, ota_file, True, True)
        deadline = time.monotonic() + 8.0
        while time.monotonic() < deadline and win._ota_worker is not None:
            app.processEvents()
            time.sleep(0.02)
        assert win._ota_worker is None
        assert "v1.2.3" in win._tab_ota._lbl_dev_ver.text()
        assert win._tab_ota._progress.value() == 1000

        # 3. 通过 Modbus 0x01F0 下发切入 Bootloader
        win._on_ota_modbus_enter_boot()
        deadline = time.monotonic() + 2.0
        while time.monotonic() < deadline:
            app.processEvents()
            if "0x01F0" in win._tab_ota._log_view.toPlainText() and "[Modbus]" in win._tab_ota._log_view.toPlainText():
                break
            time.sleep(0.02)
        assert "[Modbus]" in win._tab_ota._log_view.toPlainText()
    finally:
        win.close()
        app.processEvents()


def test_ota_worker_cancel_unblocks_hung_tcp_and_ymodem_prevalidates(tmp_path: Path) -> None:
    """验证 OtaWorker.cancel() 立即打断阻塞 TCP（< 1 s 退出不崩 Qt），且 YMODEM 刷机前会二次校验。"""
    os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
    from PySide6.QtWidgets import QApplication

    from smartedge_host.services.ota_worker import OtaWorker

    app = QApplication.instance() or QApplication([])

    # 1. 构造“只 accept 不回包”的卡死 TCP 服务端，验证 cancel() 通过关闭 Socket 立即打断 3.5 s 阻塞
    hung_srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    hung_srv.bind(("127.0.0.1", 0))
    hung_srv.listen(1)
    hung_port = hung_srv.getsockname()[1]
    accepted = threading.Event()
    release_srv = threading.Event()

    def _blackhole() -> None:
        try:
            conn, _ = hung_srv.accept()
            accepted.set()
            with conn:
                release_srv.wait(5.0)
        except OSError:
            pass

    t_srv = threading.Thread(target=_blackhole, daemon=True)
    t_srv.start()

    results: list[tuple[bool, str]] = []
    worker = OtaWorker("eth_query", host="127.0.0.1", port=hung_port)
    worker.finished_result.connect(lambda ok, msg: results.append((ok, msg)))
    try:
        worker.start()
        assert accepted.wait(timeout=2.0)
        t0 = time.monotonic()
        worker.cancel()
        assert worker.wait(1500) is True
        elapsed = time.monotonic() - t0
        app.processEvents()
        assert elapsed < 1.0
        assert results and results[0][0] is False
    finally:
        release_srv.set()
        hung_srv.close()
        t_srv.join(timeout=2.0)

    # 2. YMODEM 模式对损坏 .ota 在打开串口前即拒绝（绝不触碰串口）
    bad_file = tmp_path / "corrupt.ota"
    bad_file.write_bytes(b"NOT_AN_OTA_PACKAGE" * 64)
    ym_results: list[tuple[bool, str]] = []
    w2 = OtaWorker("ymodem_flash", ota_path=bad_file, serial_port="COM_NONEXISTENT_99")
    w2.finished_result.connect(lambda ok, msg: ym_results.append((ok, msg)))
    w2.start()
    assert w2.wait(2000) is True
    app.processEvents()
    assert ym_results and ym_results[0][0] is False
    assert "魔数" in ym_results[0][1] or "镜像" in ym_results[0][1] or "长度" in ym_results[0][1]
