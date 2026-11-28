"""协议编解码、补码负温、32 位高字在前时间戳与 MBAP 校验单元测试。"""

from __future__ import annotations

import struct
from datetime import datetime, timezone

import pytest

from smartedge_host.protocol.codec import (
    ModbusExceptionError,
    ModbusProtocolError,
    build_mbap_frame,
    build_read_pdu,
    build_write_multi_pdu,
    decode_snapshot,
    decode_u32_be,
    from_int16,
    parse_mbap_response,
    parse_read_registers_pdu,
    to_int16,
)
from smartedge_host.protocol.models import (
    CtrlMode,
    EXC_SLAVE_FAIL,
    FC_READ_INPUT,
    FC_WRITE_SINGLE,
    FanState,
    FaultFlag,
    ResetReason,
    SysStatusFlag,
)


def test_signed_int16_negative_temperature_roundtrip() -> None:
    assert from_int16(-55) == 0xFFC9
    assert to_int16(0xFFC9) == -55
    assert from_int16(-1) == 0xFFFF
    assert to_int16(0xFFFF) == -1
    assert from_int16(300) == 0x012C
    assert to_int16(0x012C) == 300


def test_decode_snapshot_full_fields_and_utc8_rtc() -> None:
    # 2026-11-29 00:05:56 本地时间（固件 RTC 以 UTC+8 本地秒存储，无额外时区换算）
    local_dt = datetime(2026, 11, 29, 0, 5, 56, tzinfo=timezone.utc)
    rtc_unix = int(local_dt.timestamp())
    uptime = 0x0001_2345  # 74565 s

    ro_regs = [
        from_int16(-125),  # -12.5 °C
        648,  # 64.8 %RH
        int(SysStatusFlag.SENSOR_VALID | SysStatusFlag.SNTP_SYNCED),
        int(FanState.FAILSAFE),
        1500,
        1490,
        int(FaultFlag.CAN_STALL | FaultFlag.TF_ERROR),
        int(ResetReason.IWDG),
        (uptime >> 16) & 0xFFFF,
        uptime & 0xFFFF,
        (rtc_unix >> 16) & 0xFFFF,
        rtc_unix & 0xFFFF,
    ]
    rw_regs = [
        int(CtrlMode.MANUAL),
        1,
        2200,
        from_int16(320),
        from_int16(285),
        75,
    ]

    snap = decode_snapshot(ro_regs, rw_regs, rtt_ms=4.2)
    assert snap.temp_x10 == -125
    assert snap.temp_c == pytest.approx(-12.5)
    assert snap.humi_rh == pytest.approx(64.8)
    assert snap.sensor_valid is True
    assert snap.sntp_synced is True
    assert snap.tf_ready is False
    assert snap.fan_state == FanState.FAILSAFE
    assert snap.target_rpm == 1500
    assert snap.actual_rpm == 1490
    assert snap.fault_mask == (FaultFlag.CAN_STALL | FaultFlag.TF_ERROR)
    assert len(snap.fault_mask.active_labels()) == 2
    assert snap.reset_reason == ResetReason.IWDG
    assert snap.uptime_sec == uptime
    assert decode_u32_be(ro_regs[8], ro_regs[9]) == uptime
    assert snap.device_rtc_str == "2026-11-29 00:05:56"
    assert snap.ctrl_mode == CtrlMode.MANUAL
    assert snap.manual_run is True
    assert snap.manual_target_rpm == 2200
    assert snap.temp_start_c == pytest.approx(32.0)
    assert snap.temp_stop_c == pytest.approx(28.5)
    assert snap.backlight_pct == 75


def test_mbap_frame_build_and_parse_errors() -> None:
    pdu = build_read_pdu(FC_READ_INPUT, 0x0000, 2)
    req = build_mbap_frame(0x0012, 1, pdu)
    assert req == bytes.fromhex("00 12 00 00 00 06 01 04 00 00 00 02")

    # 正常响应
    ok_resp = bytes.fromhex("00 12 00 00 00 07 01 04 04 01 02 02 88")
    rx_pdu = parse_mbap_response(0x0012, FC_READ_INPUT, ok_resp)
    assert parse_read_registers_pdu(rx_pdu, 2) == [0x0102, 0x0288]

    # 异常响应 FC | 0x80
    exc_resp = bytes.fromhex("00 13 00 00 00 03 01 86 04")
    with pytest.raises(ModbusExceptionError) as ei:
        parse_mbap_response(0x0013, FC_WRITE_SINGLE, exc_resp)
    assert ei.value.exc_code == EXC_SLAVE_FAIL

    # 事务号不匹配
    with pytest.raises(ModbusProtocolError):
        parse_mbap_response(0x0099, FC_READ_INPUT, ok_resp)

    # 0x10 组帧校验
    multi_pdu = build_write_multi_pdu(0x0103, [300, 270])
    assert multi_pdu == struct.pack(">BHHBHH", 0x10, 0x0103, 2, 4, 300, 270)
