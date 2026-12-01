"""SmartEdge_F407 上位机核心枚举、常量与数据结构定义。

所有寄存器地址、位掩码、枚举值与合法边界均严格对齐固件：
- App/Src/app_modbus_tcp.c
- App/Inc/app_data.h
- docs/SmartEdge_F407_软件需求规格说明书_SRS.md (4.4 节)
"""

from __future__ import annotations

from dataclasses import dataclass, field
from datetime import datetime, timezone
from enum import IntEnum, IntFlag

# ============================================================
# Modbus 功能码与标准异常码
# ============================================================
FC_READ_HOLDING = 0x03
FC_READ_INPUT = 0x04
FC_WRITE_SINGLE = 0x06
FC_WRITE_MULTI = 0x10

EXC_ILLEGAL_FUNC = 0x01
EXC_ILLEGAL_ADDR = 0x02
EXC_ILLEGAL_VAL = 0x03
EXC_SLAVE_FAIL = 0x04

EXC_NAMES: dict[int, str] = {
    EXC_ILLEGAL_FUNC: "非法功能码 (0x01)",
    EXC_ILLEGAL_ADDR: "非法寄存器地址 (0x02)",
    EXC_ILLEGAL_VAL: "数值越界/死区不足/格式错误 (0x03)",
    EXC_SLAVE_FAIL: "从站拒绝/当前模式禁写或未启用 (0x04)",
}

# ============================================================
# 固件寄存器地址与参数上下限（严格对齐 app_data.h / app_modbus_tcp.c）
# ============================================================
REG_RO_START = 0x0000
REG_RO_COUNT = 12
REG_RO_END = 0x000B

REG_RW_START = 0x0100
REG_RW_COUNT = 6
REG_RW_MODE = 0x0100
REG_RW_MANUAL_RUN = 0x0101
REG_RW_MANUAL_RPM = 0x0102
REG_RW_TEMP_START = 0x0103
REG_RW_TEMP_STOP = 0x0104
REG_RW_BACKLIGHT = 0x0105
REG_RW_END = 0x0105

REG_OTA_CTRL = 0x01F0
REG_OTA_MAGIC = 0xA55A

OTA_MODBUS_STATUS_LABELS: dict[int, str] = {
    0: "单工程直烧 (0)",
    1: "OTA 试运行待确认 (1)",
    2: "OTA 已确认稳定 (2)",
    3: "OTA 正在下载 Slot B (3)",
    4: "OTA 正在安全停机重启 (4)",
}

FAN_RPM_MIN = 800
FAN_RPM_MAX = 3000
FAN_FAILSAFE_RPM = 1500
TEMP_THRESH_MIN_X10 = 0
TEMP_THRESH_MAX_X10 = 700
TEMP_HYST_MIN_X10 = 10
BACKLIGHT_MIN_PCT = 10
BACKLIGHT_MAX_PCT = 100

DEFAULT_IP = "192.168.31.100"
DEFAULT_PORT = 502
DEFAULT_OTA_PORT = 5020
DEFAULT_UNIT_ID = 1


class CtrlMode(IntEnum):
    """通风控制模式（0x0100）。"""

    AUTO = 0
    MANUAL = 1

    @property
    def label(self) -> str:
        return "自动温控" if self == CtrlMode.AUTO else "手动控制"

    @property
    def csv_code(self) -> str:
        return "AUTO" if self == CtrlMode.AUTO else "MANUAL"


class FanState(IntEnum):
    """风扇运行状态（0x0003）。"""

    STOP = 0
    AUTO_RUN = 1
    MAN_RUN = 2
    FAILSAFE = 3
    FAULT = 4

    @property
    def label(self) -> str:
        return {
            FanState.STOP: "停机",
            FanState.AUTO_RUN: "自动运行",
            FanState.MAN_RUN: "手动运行",
            FanState.FAILSAFE: "安全降级 (1500 RPM)",
            FanState.FAULT: "CAN 故障告警",
        }.get(self, f"未知 ({int(self)})")

    @property
    def csv_code(self) -> str:
        return {
            FanState.STOP: "STOP",
            FanState.AUTO_RUN: "AUTO_RUN",
            FanState.MAN_RUN: "MAN_RUN",
            FanState.FAILSAFE: "FAILSAFE",
            FanState.FAULT: "FAULT",
        }.get(self, "UNKNOWN")


class ResetReason(IntEnum):
    """最近一次系统复位原因（0x0007）。"""

    UNKNOWN = 0
    POR_BOR = 1
    NRST = 2
    IWDG = 3
    WWDG = 4
    SFTRST = 5

    @property
    def label(self) -> str:
        return {
            ResetReason.UNKNOWN: "未知 (UNKNOWN)",
            ResetReason.POR_BOR: "上电/欠压复位 (POR/BOR)",
            ResetReason.NRST: "外部按键复位 (NRST)",
            ResetReason.IWDG: "看门狗复位 (IWDG)",
            ResetReason.WWDG: "窗口看门狗复位 (WWDG)",
            ResetReason.SFTRST: "软件复位 (SFTRST)",
        }.get(self, f"未知 ({int(self)})")

    @property
    def short_code(self) -> str:
        return {
            ResetReason.UNKNOWN: "UNKNOWN",
            ResetReason.POR_BOR: "POR",
            ResetReason.NRST: "NRST",
            ResetReason.IWDG: "IWDG",
            ResetReason.WWDG: "WWDG",
            ResetReason.SFTRST: "SW",
        }.get(self, "UNKNOWN")


class SysStatusFlag(IntFlag):
    """系统与传感器状态位图（0x0002）。"""

    NONE = 0
    SENSOR_VALID = 1 << 0
    FAILSAFE = 1 << 1
    SNTP_SYNCED = 1 << 2
    TF_READY = 1 << 3


class FaultFlag(IntFlag):
    """综合故障位掩码（0x0006）。"""

    NONE = 0
    SENSOR_OFFLINE = 1 << 0
    CAN_STALL = 1 << 1
    CAN_CMD_TIMEOUT = 1 << 2
    CAN_NODE_OFFLINE = 1 << 3
    TF_ERROR = 1 << 4

    def active_labels(self) -> list[str]:
        """返回所有置位故障的中文名称列表。"""
        mapping = [
            (FaultFlag.SENSOR_OFFLINE, "传感器断线/失效 (bit0)"),
            (FaultFlag.CAN_STALL, "CAN 风扇堵转 (bit1)"),
            (FaultFlag.CAN_CMD_TIMEOUT, "CAN 命令超时 (bit2)"),
            (FaultFlag.CAN_NODE_OFFLINE, "CAN 节点失联 (bit3)"),
            (FaultFlag.TF_ERROR, "TF 卡挂载/写入异常 (bit4)"),
        ]
        return [name for bit, name in mapping if self & bit]


@dataclass(frozen=True)
class DeviceSnapshot:
    """单次轮询获得的完整下位机状态快照。"""

    captured_at: datetime
    rtt_ms: float
    # 只读区 0x0000..0x000B 解码字段
    temp_x10: int
    humi_x10: int
    status_flags: SysStatusFlag
    fan_state: FanState
    target_rpm: int
    actual_rpm: int
    fault_mask: FaultFlag
    reset_reason: ResetReason
    uptime_sec: int
    rtc_local_unix: int
    # 读写区 0x0100..0x0105 解码字段
    ctrl_mode: CtrlMode
    manual_run: bool
    manual_target_rpm: int
    temp_start_x10: int
    temp_stop_x10: int
    backlight_pct: int
    # 原始 16 位无符号寄存器值（供协议监视表展示）
    raw_ro: tuple[int, ...] = field(default_factory=tuple)
    raw_rw: tuple[int, ...] = field(default_factory=tuple)

    @property
    def temp_c(self) -> float:
        return self.temp_x10 / 10.0

    @property
    def humi_rh(self) -> float:
        return self.humi_x10 / 10.0

    @property
    def temp_start_c(self) -> float:
        return self.temp_start_x10 / 10.0

    @property
    def temp_stop_c(self) -> float:
        return self.temp_stop_x10 / 10.0

    @property
    def sensor_valid(self) -> bool:
        return bool(self.status_flags & SysStatusFlag.SENSOR_VALID)

    @property
    def sntp_synced(self) -> bool:
        return bool(self.status_flags & SysStatusFlag.SNTP_SYNCED)

    @property
    def tf_ready(self) -> bool:
        return bool(self.status_flags & SysStatusFlag.TF_READY)

    @property
    def device_rtc_str(self) -> str:
        """将固件 UTC+8 本地 Unix 秒格式化为可读日期时间（严禁重复加 8 小时）。"""
        if self.rtc_local_unix <= 0:
            return "未初始化"
        try:
            dt = datetime.fromtimestamp(self.rtc_local_unix, tz=timezone.utc)
            return dt.strftime("%Y-%m-%d %H:%M:%S")
        except (OSError, OverflowError, ValueError):
            return f"无效 ({self.rtc_local_unix})"

    @property
    def pc_rtc_drift_sec(self) -> int | None:
        """计算设备 RTC（本地 UTC+8）与 PC 本地时间的秒级偏差。"""
        if self.rtc_local_unix <= 0:
            return None
        pc_local_naive_as_utc = self.captured_at.replace(tzinfo=timezone.utc)
        return int(self.rtc_local_unix - int(pc_local_naive_as_utc.timestamp()))


@dataclass(frozen=True)
class FrameTrace:
    """单次 Modbus TCP 收发事务的原始抓包记录。"""

    timestamp: datetime
    tx_id: int
    func_code: int
    tx_hex: str
    rx_hex: str
    rtt_ms: float
    ok: bool
    summary: str
    exception_code: int = 0
    is_write: bool = False


@dataclass(frozen=True)
class SelfTestItem:
    """自动化协议验收单项报告。"""

    index: int
    name: str
    expected: str
    actual: str
    passed: bool
    detail: str = ""
