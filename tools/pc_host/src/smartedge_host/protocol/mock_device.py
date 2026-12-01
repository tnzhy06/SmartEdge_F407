"""SmartEdge_F407 本地虚拟设备仿真器（MockSmartEdgeDevice）。

1:1 复刻固件 App/Src/app_modbus_tcp.c、App/Src/app_data.c 与 App/Src/app_control.c 的行为：
- 相同的寄存器布局（0x0000..0x000B、0x0100..0x0105、0x01F0）；
- 相同的异常码规则（0x01/0x02/0x03/0x04，含自动模式禁写 0x0101 与 DR-07 原子批量写）；
- 模拟环境温湿度轻微波动、自动滞回 + 线性调速、CAN2 ±400 RPM/200ms 斜坡、
  传感器断线 1500 RPM 安全降级以及三类 CAN 故障注入。
"""

from __future__ import annotations

import math
import struct
import threading
import time
from datetime import datetime, timezone

from .codec import from_int16, to_int16
from .modbus_tcp import ModbusTransport, ModbusTransportError
from .models import (
    BACKLIGHT_MAX_PCT,
    BACKLIGHT_MIN_PCT,
    CtrlMode,
    DEFAULT_UNIT_ID,
    EXC_ILLEGAL_ADDR,
    EXC_ILLEGAL_FUNC,
    EXC_ILLEGAL_VAL,
    EXC_SLAVE_FAIL,
    FAN_FAILSAFE_RPM,
    FAN_RPM_MAX,
    FAN_RPM_MIN,
    FC_READ_HOLDING,
    FC_READ_INPUT,
    FC_WRITE_MULTI,
    FC_WRITE_SINGLE,
    FanState,
    FaultFlag,
    REG_OTA_CTRL,
    REG_OTA_MAGIC,
    REG_RO_END,
    REG_RW_BACKLIGHT,
    REG_RW_END,
    REG_RW_MANUAL_RPM,
    REG_RW_MANUAL_RUN,
    REG_RW_MODE,
    REG_RW_START,
    REG_RW_TEMP_START,
    REG_RW_TEMP_STOP,
    ResetReason,
    SysStatusFlag,
    TEMP_HYST_MIN_X10,
    TEMP_THRESH_MAX_X10,
    TEMP_THRESH_MIN_X10,
)


class MockSmartEdgeDevice(ModbusTransport):
    """可在无硬件环境下运行的本地 SmartEdge_F407 仿真设备。"""

    def __init__(self, unit_id: int = DEFAULT_UNIT_ID, ota_mode: bool = True) -> None:
        super().__init__(unit_id=unit_id)
        self._lock = threading.Lock()
        self._connected = False
        self._boot_mono = time.monotonic()
        self._last_step_mono = self._boot_mono
        self.ota_mode = ota_mode
        self.ota_status_word = 2 if ota_mode else 0  # 2=CONFIRMED, 0=SINGLE-APP
        self.ota_boot_triggered = False

        # 运行态参数（对齐固件默认值）
        self.base_temp_x10 = 265  # 26.5 °C
        self.temp_x10 = 265
        self.humi_x10 = 465  # 46.5 %RH
        self.sensor_valid = True
        self.sntp_synced = True
        self.tf_ready = True

        self.ctrl_mode = CtrlMode.AUTO
        self.manual_run = False
        self.manual_target_rpm = 1800
        self.temp_start_x10 = 300  # 30.0 °C
        self.temp_stop_x10 = 270  # 27.0 °C
        self.backlight_pct = 80
        self.reset_reason = ResetReason.POR_BOR

        self._auto_running = False
        self.fan_state = FanState.STOP
        self.target_rpm = 0
        self.actual_rpm = 0
        self.fault_mask = FaultFlag.NONE

        # 模拟故障注入位（由串口台或测试调用）
        self._inj_stall = False
        self._inj_timeout = False
        self._inj_offline = False
        self._inj_sensor_offline = False

    @property
    def is_connected(self) -> bool:
        return self._connected

    def connect(self) -> None:
        self._connected = True
        self._last_step_mono = time.monotonic()

    def close(self) -> None:
        self._connected = False

    def set_ambient_temp(self, temp_c: float) -> None:
        """设置模拟环境基础温度（便于测试自动滞回启停）。"""
        with self._lock:
            self.base_temp_x10 = int(round(temp_c * 10.0))

    def inject_cli_command(self, cmd: str) -> str:
        """模拟固件串口 CLI 命令执行并返回回显文本。"""
        parts = cmd.strip().split()
        if not parts:
            return ""
        head = parts[0].lower()
        with self._lock:
            if head == "help":
                return (
                    "[MOCK] Available commands:\n"
                    "  status | bus | net | sntp sync | fault stall/timeout/offline on|off | "
                    "fault sensor on|off | fault clear | temp <C> | reboot"
                )
            if head == "fault" and len(parts) >= 2:
                sub = parts[1].lower()
                if sub == "clear":
                    self._inj_stall = False
                    self._inj_timeout = False
                    self._inj_offline = False
                    self._inj_sensor_offline = False
                    self._step_physics_locked()
                    return "[MOCK] All injected faults cleared."
                if len(parts) >= 3 and parts[2].lower() in ("on", "off"):
                    flag = parts[2].lower() == "on"
                    if sub == "stall":
                        self._inj_stall = flag
                    elif sub == "timeout":
                        self._inj_timeout = flag
                    elif sub == "offline":
                        self._inj_offline = flag
                    elif sub == "sensor":
                        self._inj_sensor_offline = flag
                    else:
                        return f"[MOCK] Unknown fault type: {sub}"
                    self._step_physics_locked()
                    return f"[MOCK] fault {sub} -> {'ON' if flag else 'OFF'}"
            if head == "temp" and len(parts) >= 2:
                try:
                    self.base_temp_x10 = int(round(float(parts[1]) * 10.0))
                    self._step_physics_locked()
                    return f"[MOCK] Ambient temp set to {self.base_temp_x10 / 10.0:.1f} C"
                except ValueError:
                    return "[MOCK] Invalid temperature value."
            if head == "sntp":
                self.sntp_synced = True
                return f"[MOCK] SNTP synced: {datetime.now().strftime('%Y-%m-%d %H:%M:%S')} (UTC+8)"
            if head == "reboot":
                self._boot_mono = time.monotonic()
                self.reset_reason = ResetReason.SFTRST
                return "[MOCK] Software reset simulated (ResetReason=SFTRST)."
            if head == "status":
                self._step_physics_locked()
                return (
                    f"[MOCK] T={self.temp_x10/10:.1f}C RH={self.humi_x10/10:.1f}% "
                    f"Mode={self.ctrl_mode.csv_code} Fan={self.fan_state.csv_code} "
                    f"Tgt={self.target_rpm} Act={self.actual_rpm} Fault=0x{int(self.fault_mask):04X}"
                )
            if head == "ota":
                mode_lbl = "OTA-SLOT-A" if self.ota_mode else "SINGLE-APP"
                return (
                    f"[MOCK] Build={mode_lbl} | Modbus(0x01F0)={self.ota_status_word} | "
                    f"BootTriggered={int(self.ota_boot_triggered)}"
                )
            if head in ("bus", "net", "cfg", "touch", "bl"):
                return f"[MOCK] Executed '{cmd.strip()}' (simulated OK)."
            return f"[MOCK] Unknown command: {cmd.strip()}"

    def _step_physics_locked(self) -> None:
        now = time.monotonic()
        dt = max(0.0, now - self._last_step_mono)
        self._last_step_mono = now
        elapsed = now - self._boot_mono

        # 环境温湿度平滑微幅波动（便于在曲线页观察动态变化）
        self.temp_x10 = int(round(self.base_temp_x10 + 6.0 * math.sin(elapsed * 0.25)))
        self.humi_x10 = max(100, min(950, int(round(465 + 15.0 * math.cos(elapsed * 0.18)))))
        self.sensor_valid = not self._inj_sensor_offline

        # 计算活动故障位
        faults = FaultFlag.NONE
        if not self.sensor_valid:
            faults |= FaultFlag.SENSOR_OFFLINE
        if self._inj_stall:
            faults |= FaultFlag.CAN_STALL
        if self._inj_timeout:
            faults |= FaultFlag.CAN_CMD_TIMEOUT
        if self._inj_offline:
            faults |= FaultFlag.CAN_NODE_OFFLINE
        self.fault_mask = faults

        can_fault = bool(
            faults & (FaultFlag.CAN_STALL | FaultFlag.CAN_CMD_TIMEOUT | FaultFlag.CAN_NODE_OFFLINE)
        )

        # 控制状态机（严格对齐固件 App/Src/app_control.c）
        if self.ctrl_mode == CtrlMode.MANUAL:
            if self.manual_run:
                self.target_rpm = self.manual_target_rpm
                self.fan_state = FanState.FAULT if can_fault else FanState.MAN_RUN
            else:
                self.target_rpm = 0
                self.fan_state = FanState.FAULT if can_fault else FanState.STOP
        else:
            if not self.sensor_valid:
                self.target_rpm = FAN_FAILSAFE_RPM
                self.fan_state = FanState.FAULT if can_fault else FanState.FAILSAFE
            else:
                if self.temp_x10 >= self.temp_start_x10:
                    self._auto_running = True
                elif self.temp_x10 <= self.temp_stop_x10:
                    self._auto_running = False

                if self._auto_running:
                    # 自动线性调速：800 + (T - T_start) * 2200 / 100（10 °C 满速 3000 RPM）
                    delta = max(0, self.temp_x10 - self.temp_start_x10)
                    rpm = FAN_RPM_MIN + (delta * (FAN_RPM_MAX - FAN_RPM_MIN)) // 100
                    self.target_rpm = max(FAN_RPM_MIN, min(FAN_RPM_MAX, rpm))
                    self.fan_state = FanState.FAULT if can_fault else FanState.AUTO_RUN
                else:
                    self.target_rpm = 0
                    self.fan_state = FanState.FAULT if can_fault else FanState.STOP

        # CAN2 模拟风扇斜坡（±400 RPM / 200 ms = 2000 RPM/s），堵转或失联时转速掉零
        desired_actual = 0 if (self._inj_stall or self._inj_offline) else self.target_rpm
        max_step = max(80, int(round(2000.0 * max(dt, 0.05))))
        diff = desired_actual - self.actual_rpm
        if abs(diff) <= max_step:
            self.actual_rpm = desired_actual
        else:
            self.actual_rpm += max_step if diff > 0 else -max_step

    def _read_single_reg_locked(self, addr: int) -> int | None:
        uptime_sec = int(time.monotonic() - self._boot_mono) & 0xFFFFFFFF
        # 模拟固件 UTC+8 本地 Unix 时间戳
        local_unix = int(datetime.now().replace(tzinfo=timezone.utc).timestamp()) & 0xFFFFFFFF
        flags = SysStatusFlag.NONE
        if self.sensor_valid:
            flags |= SysStatusFlag.SENSOR_VALID
        if self.fan_state == FanState.FAILSAFE:
            flags |= SysStatusFlag.FAILSAFE
        if self.sntp_synced:
            flags |= SysStatusFlag.SNTP_SYNCED
        if self.tf_ready:
            flags |= SysStatusFlag.TF_READY

        table = {
            0x0000: from_int16(self.temp_x10),
            0x0001: self.humi_x10 & 0xFFFF,
            0x0002: int(flags) & 0xFFFF,
            0x0003: int(self.fan_state) & 0xFFFF,
            0x0004: self.target_rpm & 0xFFFF,
            0x0005: self.actual_rpm & 0xFFFF,
            0x0006: int(self.fault_mask) & 0xFFFF,
            0x0007: int(self.reset_reason) & 0xFFFF,
            0x0008: (uptime_sec >> 16) & 0xFFFF,
            0x0009: uptime_sec & 0xFFFF,
            0x000A: (local_unix >> 16) & 0xFFFF,
            0x000B: local_unix & 0xFFFF,
            REG_RW_MODE: int(self.ctrl_mode),
            REG_RW_MANUAL_RUN: 1 if self.manual_run else 0,
            REG_RW_MANUAL_RPM: self.manual_target_rpm & 0xFFFF,
            REG_RW_TEMP_START: from_int16(self.temp_start_x10),
            REG_RW_TEMP_STOP: from_int16(self.temp_stop_x10),
            REG_RW_BACKLIGHT: self.backlight_pct & 0xFFFF,
            REG_OTA_CTRL: self.ota_status_word & 0xFFFF,
        }
        return table.get(addr)

    @staticmethod
    def _build_exception_frame(req: bytes, fc: int, exc_code: int) -> bytes:
        return req[:2] + struct.pack(">HHBBB", 0x0000, 3, req[6], (fc | 0x80) & 0xFF, exc_code)

    def _apply_batch_locked(self, writes: dict[int, int]) -> int:
        """与固件 AppCtrl_ApplyBatch() 1:1 对齐的原子校验与提交（返回 0 或异常码）。"""
        for addr, val in writes.items():
            if addr == REG_RW_MODE and val > 1:
                return EXC_ILLEGAL_VAL
            if addr == REG_RW_MANUAL_RUN and val > 1:
                return EXC_ILLEGAL_VAL
            if addr == REG_RW_MANUAL_RPM and not (FAN_RPM_MIN <= val <= FAN_RPM_MAX):
                return EXC_ILLEGAL_VAL
            if addr == REG_RW_BACKLIGHT and (
                val > 0xFF or not (BACKLIGHT_MIN_PCT <= val <= BACKLIGHT_MAX_PCT)
            ):
                return EXC_ILLEGAL_VAL

        eff_mode = (
            CtrlMode(writes[REG_RW_MODE]) if REG_RW_MODE in writes else self.ctrl_mode
        )
        if REG_RW_MANUAL_RUN in writes and eff_mode == CtrlMode.AUTO:
            return EXC_SLAVE_FAIL

        if REG_RW_TEMP_START in writes or REG_RW_TEMP_STOP in writes:
            eff_start = (
                to_int16(writes[REG_RW_TEMP_START])
                if REG_RW_TEMP_START in writes
                else self.temp_start_x10
            )
            eff_stop = (
                to_int16(writes[REG_RW_TEMP_STOP])
                if REG_RW_TEMP_STOP in writes
                else self.temp_stop_x10
            )
            if (
                eff_stop < TEMP_THRESH_MIN_X10
                or eff_stop > TEMP_THRESH_MAX_X10
                or eff_start < TEMP_THRESH_MIN_X10
                or eff_start > TEMP_THRESH_MAX_X10
                or (eff_start - eff_stop) < TEMP_HYST_MIN_X10
            ):
                return EXC_ILLEGAL_VAL

        # 校验全部通过后原子提交
        if REG_RW_MODE in writes:
            self.ctrl_mode = CtrlMode(writes[REG_RW_MODE])
        if REG_RW_MANUAL_RUN in writes:
            self.manual_run = bool(writes[REG_RW_MANUAL_RUN])
        if REG_RW_MANUAL_RPM in writes:
            self.manual_target_rpm = writes[REG_RW_MANUAL_RPM]
        if REG_RW_TEMP_START in writes:
            self.temp_start_x10 = to_int16(writes[REG_RW_TEMP_START])
        if REG_RW_TEMP_STOP in writes:
            self.temp_stop_x10 = to_int16(writes[REG_RW_TEMP_STOP])
        if REG_RW_BACKLIGHT in writes:
            self.backlight_pct = writes[REG_RW_BACKLIGHT]

        self._step_physics_locked()
        return 0

    def _exchange_frame(self, tx_frame: bytes) -> bytes:
        if not self._connected:
            raise ModbusTransportError("本地模拟设备未连接")
        if len(tx_frame) < 8:
            raise ModbusTransportError("请求帧过短")

        fc = tx_frame[7]
        with self._lock:
            self._step_physics_locked()

            if fc in (FC_READ_INPUT, FC_READ_HOLDING):
                if len(tx_frame) != 12:
                    return self._build_exception_frame(tx_frame, fc, EXC_ILLEGAL_VAL)
                start, qty = struct.unpack(">HH", tx_frame[8:12])
                if qty < 1 or qty > 125:
                    return self._build_exception_frame(tx_frame, fc, EXC_ILLEGAL_VAL)
                end_addr = start + qty - 1
                if fc == FC_READ_INPUT:
                    range_ok = end_addr <= REG_RO_END
                else:
                    range_ok = (
                        end_addr <= REG_RO_END
                        or (start >= REG_RW_START and end_addr <= REG_RW_END)
                        or (start == REG_OTA_CTRL and end_addr == REG_OTA_CTRL)
                    )
                if not range_ok:
                    return self._build_exception_frame(tx_frame, fc, EXC_ILLEGAL_ADDR)

                vals = [self._read_single_reg_locked(start + i) or 0 for i in range(qty)]
                byte_cnt = qty * 2
                header = tx_frame[:2] + struct.pack(">HHBBB", 0x0000, 3 + byte_cnt, tx_frame[6], fc, byte_cnt)
                payload = struct.pack(f">{qty}H", *vals)
                return header + payload

            if fc == FC_WRITE_SINGLE:
                if len(tx_frame) != 12:
                    return self._build_exception_frame(tx_frame, fc, EXC_ILLEGAL_VAL)
                addr, val = struct.unpack(">HH", tx_frame[8:12])
                if addr == REG_OTA_CTRL:
                    if val != REG_OTA_MAGIC:
                        return self._build_exception_frame(tx_frame, fc, EXC_ILLEGAL_VAL)
                    if self.ota_mode:
                        self.ota_boot_triggered = True
                        self.ota_status_word = 4  # REBOOTING
                        return tx_frame
                    return self._build_exception_frame(tx_frame, fc, EXC_SLAVE_FAIL)
                if not (REG_RW_START <= addr <= REG_RW_END):
                    return self._build_exception_frame(tx_frame, fc, EXC_ILLEGAL_ADDR)
                exc = self._apply_batch_locked({addr: val})
                if exc != 0:
                    return self._build_exception_frame(tx_frame, fc, exc)
                return tx_frame

            if fc == FC_WRITE_MULTI:
                if len(tx_frame) < 13:
                    return self._build_exception_frame(tx_frame, fc, EXC_ILLEGAL_VAL)
                start, qty, byte_cnt = struct.unpack(">HHB", tx_frame[8:13])
                if qty < 1 or qty > 123 or byte_cnt != qty * 2 or len(tx_frame) != 13 + byte_cnt:
                    return self._build_exception_frame(tx_frame, fc, EXC_ILLEGAL_VAL)
                end_addr = start + qty - 1
                if start == REG_OTA_CTRL and end_addr == REG_OTA_CTRL:
                    val = struct.unpack(">H", tx_frame[13:15])[0]
                    if val != REG_OTA_MAGIC:
                        return self._build_exception_frame(tx_frame, fc, EXC_ILLEGAL_VAL)
                    if self.ota_mode:
                        self.ota_boot_triggered = True
                        self.ota_status_word = 4  # REBOOTING
                        return tx_frame[:2] + struct.pack(
                            ">HHBBHH", 0x0000, 6, tx_frame[6], fc, start, qty
                        )
                    return self._build_exception_frame(tx_frame, fc, EXC_SLAVE_FAIL)
                if start < REG_RW_START or end_addr > REG_RW_END:
                    return self._build_exception_frame(tx_frame, fc, EXC_ILLEGAL_ADDR)
                writes = {
                    start + i: struct.unpack(">H", tx_frame[13 + i * 2 : 15 + i * 2])[0]
                    for i in range(qty)
                }
                exc = self._apply_batch_locked(writes)
                if exc != 0:
                    return self._build_exception_frame(tx_frame, fc, exc)
                return tx_frame[:2] + struct.pack(">HHBBHH", 0x0000, 6, tx_frame[6], fc, start, qty)

            return self._build_exception_frame(tx_frame, fc, EXC_ILLEGAL_FUNC)
