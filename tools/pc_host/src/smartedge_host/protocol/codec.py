"""Modbus TCP 组帧、解帧与 SmartEdge_F407 寄存器编解码工具。"""

from __future__ import annotations

import struct
from datetime import datetime
from typing import Sequence

from .models import (
    CtrlMode,
    DeviceSnapshot,
    EXC_NAMES,
    FC_READ_HOLDING,
    FC_READ_INPUT,
    FC_WRITE_MULTI,
    FC_WRITE_SINGLE,
    FanState,
    FaultFlag,
    REG_RO_COUNT,
    REG_RW_COUNT,
    ResetReason,
    SysStatusFlag,
)


class ModbusProtocolError(Exception):
    """报文长度、事务号或协议标识异常。"""


class ModbusExceptionError(Exception):
    """从站返回的标准 Modbus 异常响应（FC | 0x80）。"""

    def __init__(self, func_code: int, exc_code: int) -> None:
        self.func_code = func_code
        self.exc_code = exc_code
        desc = EXC_NAMES.get(exc_code, f"未知异常码 (0x{exc_code:02X})")
        super().__init__(f"Modbus 异常: FC=0x{func_code:02X} -> {desc}")


def to_int16(raw_u16: int) -> int:
    """将 16 位无符号寄存器值按二进制补码转为有符号 int16。"""
    val = raw_u16 & 0xFFFF
    return val - 0x10000 if val >= 0x8000 else val


def from_int16(val_s16: int) -> int:
    """将有符号 int16 转换为 16 位无符号寄存器值（保留补码位模式）。"""
    if val_s16 < -32768 or val_s16 > 32767:
        raise ValueError(f"int16 越界: {val_s16}")
    return val_s16 & 0xFFFF


def decode_u32_be(hi_word: int, lo_word: int) -> int:
    """按高字在前（Big-Endian Word Order）拼装 32 位无符号整数。"""
    return ((hi_word & 0xFFFF) << 16) | (lo_word & 0xFFFF)


def format_hex(data: bytes) -> str:
    """将字节串格式化为大写空格分隔十六进制字符串。"""
    return " ".join(f"{b:02X}" for b in data)


def build_mbap_frame(tx_id: int, unit_id: int, pdu: bytes) -> bytes:
    """按 Modbus TCP 规范封装 7 字节 MBAP 头 + PDU。"""
    mbap_len = 1 + len(pdu)  # UnitID(1) + PDU
    return struct.pack(">HHHB", tx_id & 0xFFFF, 0x0000, mbap_len, unit_id & 0xFF) + pdu


def build_read_pdu(func_code: int, start_addr: int, count: int) -> bytes:
    """构造 0x03 / 0x04 读寄存器 PDU（5 字节）。"""
    return struct.pack(">BHH", func_code & 0xFF, start_addr & 0xFFFF, count & 0xFFFF)


def build_write_single_pdu(addr: int, value: int) -> bytes:
    """构造 0x06 写单个寄存器 PDU（5 字节）。"""
    return struct.pack(">BHH", FC_WRITE_SINGLE, addr & 0xFFFF, value & 0xFFFF)


def build_write_multi_pdu(start_addr: int, values: Sequence[int]) -> bytes:
    """构造 0x10 写多个寄存器 PDU（6 + 2*N 字节）。"""
    qty = len(values)
    byte_cnt = qty * 2
    header = struct.pack(">BHHB", FC_WRITE_MULTI, start_addr & 0xFFFF, qty, byte_cnt)
    payload = b"".join(struct.pack(">H", v & 0xFFFF) for v in values)
    return header + payload


def parse_mbap_response(req_tx_id: int, req_fc: int, resp: bytes) -> bytes:
    """校验响应 MBAP 头并提取 PDU；若为异常响应则抛出 ModbusExceptionError。"""
    if len(resp) < 9:
        raise ModbusProtocolError(f"响应帧过短: {len(resp)} B")
    rx_tx_id, proto_id, mbap_len, _unit_id = struct.unpack(">HHHB", resp[:7])
    if rx_tx_id != (req_tx_id & 0xFFFF):
        raise ModbusProtocolError(
            f"事务号不匹配: 期望 0x{req_tx_id & 0xFFFF:04X}, 收到 0x{rx_tx_id:04X}"
        )
    if proto_id != 0x0000:
        raise ModbusProtocolError(f"非法协议标识: 0x{proto_id:04X}")
    if mbap_len != len(resp) - 6:
        raise ModbusProtocolError(
            f"MBAP 长度域不一致: 声明 {mbap_len}, 实际 {len(resp) - 6}"
        )

    pdu = resp[7:]
    rx_fc = pdu[0]
    if rx_fc == ((req_fc | 0x80) & 0xFF):
        if len(pdu) < 2:
            raise ModbusProtocolError("异常帧缺少异常码字节")
        raise ModbusExceptionError(req_fc, pdu[1])
    if rx_fc != (req_fc & 0xFF):
        raise ModbusProtocolError(
            f"功能码不匹配: 期望 0x{req_fc:02X}, 收到 0x{rx_fc:02X}"
        )
    return pdu


def parse_read_registers_pdu(pdu: bytes, expected_count: int) -> list[int]:
    """解析 0x03 / 0x04 正常响应 PDU，返回 uint16 寄存器值列表。"""
    if len(pdu) < 2:
        raise ModbusProtocolError("读寄存器响应 PDU 过短")
    byte_cnt = pdu[1]
    if byte_cnt != expected_count * 2 or len(pdu) != 2 + byte_cnt:
        raise ModbusProtocolError(
            f"读寄存器字节数异常: 期望 {expected_count * 2}, 声明 {byte_cnt}, 实际 {len(pdu) - 2}"
        )
    return list(struct.unpack(f">{expected_count}H", pdu[2:]))


def parse_write_single_pdu(pdu: bytes, expected_addr: int, expected_val: int) -> None:
    """校验 0x06 正常响应 PDU（回显地址与值）。"""
    if len(pdu) != 5:
        raise ModbusProtocolError(f"0x06 响应 PDU 长度异常: {len(pdu)}")
    addr, val = struct.unpack(">HH", pdu[1:5])
    if addr != (expected_addr & 0xFFFF) or val != (expected_val & 0xFFFF):
        raise ModbusProtocolError(
            f"0x06 响应回显不匹配: 期望 (0x{expected_addr:04X}, {expected_val}), "
            f"收到 (0x{addr:04X}, {val})"
        )


def parse_write_multi_pdu(pdu: bytes, expected_start: int, expected_qty: int) -> None:
    """校验 0x10 正常响应 PDU（回显起始地址与寄存器数量）。"""
    if len(pdu) != 5:
        raise ModbusProtocolError(f"0x10 响应 PDU 长度异常: {len(pdu)}")
    start, qty = struct.unpack(">HH", pdu[1:5])
    if start != (expected_start & 0xFFFF) or qty != (expected_qty & 0xFFFF):
        raise ModbusProtocolError(
            f"0x10 响应回显不匹配: 期望 (0x{expected_start:04X}, {expected_qty}), "
            f"收到 (0x{start:04X}, {qty})"
        )


def _safe_enum(enum_cls, val: int, default):
    try:
        return enum_cls(val)
    except ValueError:
        return default


def decode_snapshot(
    ro_regs: Sequence[int],
    rw_regs: Sequence[int],
    rtt_ms: float,
    captured_at: datetime | None = None,
) -> DeviceSnapshot:
    """将 0x0000..0x000B（12 个）与 0x0100..0x0105（6 个）解码为强类型 DeviceSnapshot。"""
    if len(ro_regs) != REG_RO_COUNT:
        raise ValueError(f"只读寄存器长度应为 {REG_RO_COUNT}，实际 {len(ro_regs)}")
    if len(rw_regs) != REG_RW_COUNT:
        raise ValueError(f"读写寄存器长度应为 {REG_RW_COUNT}，实际 {len(rw_regs)}")

    ts = captured_at if captured_at is not None else datetime.now()
    return DeviceSnapshot(
        captured_at=ts,
        rtt_ms=rtt_ms,
        temp_x10=to_int16(ro_regs[0]),
        humi_x10=ro_regs[1] & 0xFFFF,
        status_flags=SysStatusFlag(ro_regs[2] & 0x0F),
        fan_state=_safe_enum(FanState, ro_regs[3], FanState.STOP),
        target_rpm=ro_regs[4] & 0xFFFF,
        actual_rpm=ro_regs[5] & 0xFFFF,
        fault_mask=FaultFlag(ro_regs[6] & 0x1F),
        reset_reason=_safe_enum(ResetReason, ro_regs[7], ResetReason.UNKNOWN),
        uptime_sec=decode_u32_be(ro_regs[8], ro_regs[9]),
        rtc_local_unix=decode_u32_be(ro_regs[10], ro_regs[11]),
        ctrl_mode=_safe_enum(CtrlMode, rw_regs[0], CtrlMode.AUTO),
        manual_run=bool(rw_regs[1]),
        manual_target_rpm=rw_regs[2] & 0xFFFF,
        temp_start_x10=to_int16(rw_regs[3]),
        temp_stop_x10=to_int16(rw_regs[4]),
        backlight_pct=rw_regs[5] & 0xFFFF,
        raw_ro=tuple(v & 0xFFFF for v in ro_regs),
        raw_rw=tuple(v & 0xFFFF for v in rw_regs),
    )


def describe_fc(func_code: int) -> str:
    """返回常用 Modbus 功能码中文简称。"""
    return {
        FC_READ_HOLDING: "0x03 读保持",
        FC_READ_INPUT: "0x04 读输入",
        FC_WRITE_SINGLE: "0x06 写单寄存器",
        FC_WRITE_MULTI: "0x10 写多寄存器",
    }.get(func_code, f"0x{func_code:02X}")
