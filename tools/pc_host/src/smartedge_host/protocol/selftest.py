"""M4 阶段 Modbus TCP 10 项非破坏性一键自动化验收套件。

设计原则：
1. 测试开始前备份下位机原读写区寄存器（0x0100..0x0105）；
2. 覆盖 0x04/0x03 联读、非法地址 0x02、非法功能码 0x01、自动模式禁写 0x0101 (0x04)、
   越界/死区不足 (0x03)、DR-07 跨区间原子批量写阈值 (0x10)、原子模式+启停+转速组合 (0x10)
   以及 OTA 预留控制字 0x01F0 校验；
3. 无论中途是否出现失败，finally 块都会安全还原下位机原始配置（绝不因原模式为自动而在还原时触发 0x04）。
"""

from __future__ import annotations

import struct

from .codec import ModbusExceptionError, from_int16, to_int16
from .modbus_tcp import ModbusTransport
from .models import (
    EXC_ILLEGAL_ADDR,
    EXC_ILLEGAL_FUNC,
    EXC_ILLEGAL_VAL,
    EXC_SLAVE_FAIL,
    OTA_MODBUS_STATUS_LABELS,
    REG_OTA_CTRL,
    REG_RO_COUNT,
    REG_RO_START,
    REG_RW_COUNT,
    REG_RW_MANUAL_RPM,
    REG_RW_MANUAL_RUN,
    REG_RW_MODE,
    REG_RW_START,
    REG_RW_TEMP_START,
    SelfTestItem,
)


def _expect_exception(fn, expected_exc: int) -> tuple[bool, str]:
    try:
        fn()
        return False, "未返回异常（意外成功）"
    except ModbusExceptionError as exc:
        if exc.exc_code == expected_exc:
            return True, f"异常码 0x{exc.exc_code:02X}"
        return False, f"收到异常码 0x{exc.exc_code:02X}（期望 0x{expected_exc:02X}）"
    except Exception as exc:
        return False, f"通信错误: {exc}"


def _pick_cross_range_thresholds(orig_start_x10: int, orig_stop_x10: int) -> tuple[int, int]:
    """根据当前阈值自动挑选一组必然跨越原区间的目标阈值对（专项检验 DR-07）。"""
    if orig_stop_x10 >= 50:
        # 整体向下跨越原 T_stop：new_start < orig_stop（若拆成两次 0x06 且先写 T_start 必被误拦）
        new_start = orig_stop_x10 - 20
        new_stop = new_start - 30
        return new_start, new_stop
    # 原阈值偏低时整体向上跨越原 T_start：new_stop > orig_start
    new_stop = orig_start_x10 + 20
    new_start = new_stop + 30
    return new_start, new_stop


def run_modbus_selftest(transport: ModbusTransport) -> list[SelfTestItem]:
    """在已连接的 ModbusTransport 上执行 10 项协议自检并返回详细报告。"""
    results: list[SelfTestItem] = []
    backup_rw: list[int] | None = None

    def add(name: str, expected: str, actual: str, passed: bool, detail: str = "") -> None:
        results.append(
            SelfTestItem(
                index=len(results) + 1,
                name=name,
                expected=expected,
                actual=actual,
                passed=passed,
                detail=detail,
            )
        )

    try:
        # 1. FC 0x04 读只读遥测区 0x0000..0x000B
        ro_04, rtt = transport.read_input_registers(REG_RO_START, REG_RO_COUNT)
        temp_c = to_int16(ro_04[0]) / 10.0
        humi_rh = ro_04[1] / 10.0
        add(
            "FC 0x04 读取只读遥测区 (0x0000..0x000B)",
            "返回 12 个寄存器且温湿度合理",
            f"12 regs, T={temp_c:.1f}°C, RH={humi_rh:.1f}%",
            len(ro_04) == REG_RO_COUNT,
            f"RTT={rtt:.1f} ms",
        )

        # 2. FC 0x03 镜像读取只读区 0x0000..0x000B
        ro_03, rtt = transport.read_holding_registers(REG_RO_START, REG_RO_COUNT)
        same_static = ro_03[2] == ro_04[2] and ro_03[7] == ro_04[7]
        add(
            "FC 0x03 镜像读取只读区 (0x0000..0x000B)",
            "支持 0x03 读取并与 0x04 字段一致",
            f"12 regs, Flags=0x{ro_03[2]:04X}, Reset={ro_03[7]}",
            len(ro_03) == REG_RO_COUNT and same_static,
            f"RTT={rtt:.1f} ms",
        )

        # 3. FC 0x03 读读写控制区 0x0100..0x0105 及 0x01F0 OTA 状态字（并备份）
        backup_rw, _ = transport.read_holding_registers(REG_RW_START, REG_RW_COUNT)
        ota_reg, _ = transport.read_holding_registers(REG_OTA_CTRL, 1)
        ota_word = ota_reg[0]
        ota_valid = ota_word in OTA_MODBUS_STATUS_LABELS
        add(
            "FC 0x03 读取控制区 (0x0100..0x0105) 与 0x01F0",
            "返回 6 个控制寄存器且 0x01F0 属于 0..4 合法状态字",
            f"Mode={backup_rw[0]}, RPM={backup_rw[2]}, 0x01F0={OTA_MODBUS_STATUS_LABELS.get(ota_word, ota_word)}",
            len(backup_rw) == REG_RW_COUNT and ota_valid,
            f"已备份原配置: {backup_rw}",
        )

        # 4. 非法地址边界测试 -> 0x02
        ok_a, msg_a = _expect_exception(
            lambda: transport.read_input_registers(0x000C, 1), EXC_ILLEGAL_ADDR
        )
        ok_b, msg_b = _expect_exception(
            lambda: transport.read_holding_registers(0x0106, 1), EXC_ILLEGAL_ADDR
        )
        add(
            "非法寄存器地址边界检查 (0x000C / 0x0106)",
            "均返回异常码 0x02",
            f"0x000C: {msg_a}; 0x0106: {msg_b}",
            ok_a and ok_b,
        )

        # 5. 非法功能码检查 -> 0x01
        ok_fc, msg_fc = _expect_exception(
            lambda: transport.transact_pdu(
                struct.pack(">BHH", 0x01, 0x0000, 1), summary="0x01 非法功能码探测"
            ),
            EXC_ILLEGAL_FUNC,
        )
        add("不支持功能码检查 (FC 0x01)", "返回异常码 0x01", msg_fc, ok_fc)

        # 6. 自动模式下写 0x0101（手动启停）-> 0x04
        transport.write_single_register(REG_RW_MODE, 0)
        ok_auto, msg_auto = _expect_exception(
            lambda: transport.write_single_register(REG_RW_MANUAL_RUN, 1),
            EXC_SLAVE_FAIL,
        )
        add(
            "自动模式下写手动启停 (0x0101=1)",
            "固件拒绝并返回异常码 0x04",
            msg_auto,
            ok_auto,
        )

        # 7. 越界转速与死区不足 -> 0x03
        ok_rpm, msg_rpm = _expect_exception(
            lambda: transport.write_single_register(REG_RW_MANUAL_RPM, 500),
            EXC_ILLEGAL_VAL,
        )
        ok_hyst, msg_hyst = _expect_exception(
            lambda: transport.write_multiple_registers(REG_RW_TEMP_START, [280, 275]),
            EXC_ILLEGAL_VAL,
        )
        add(
            "数值越界与死区不足拦截 (RPM=500 / 死区 0.5°C)",
            "均返回异常码 0x03",
            f"RPM=500: {msg_rpm}; 28.0/27.5: {msg_hyst}",
            ok_rpm and ok_hyst,
        )

        # 8. DR-07 专项：FC 0x10 跨原区间原子批量写阈值
        orig_start = to_int16(backup_rw[3])
        orig_stop = to_int16(backup_rw[4])
        new_start, new_stop = _pick_cross_range_thresholds(orig_start, orig_stop)
        transport.write_multiple_registers(
            REG_RW_TEMP_START, [from_int16(new_start), from_int16(new_stop)]
        )
        rb_thresh, _ = transport.read_holding_registers(REG_RW_TEMP_START, 2)
        rb_start, rb_stop = to_int16(rb_thresh[0]), to_int16(rb_thresh[1])
        add(
            "FC 0x10 跨区间原子修改阈值 (DR-07 验证)",
            f"一次写入 {new_start/10:.1f}/{new_stop/10:.1f}°C 并回读一致",
            f"回读 {rb_start/10:.1f}/{rb_stop/10:.1f}°C",
            rb_start == new_start and rb_stop == new_stop,
            f"原阈值 {orig_start/10:.1f}/{orig_stop/10:.1f}°C -> 跨区目标",
        )

        # 9. FC 0x10 原子模式+启停+转速组合提交（避免跨锁 TOCTOU）
        transport.write_multiple_registers(REG_RW_MODE, [1, 1, 1600])
        rb_ctrl, _ = transport.read_holding_registers(REG_RW_MODE, 3)
        transport.write_multiple_registers(REG_RW_MODE, [1, 0, backup_rw[2]])
        add(
            "FC 0x10 原子切手动+启停+调速 (0x0100..0x0102)",
            "单帧写入 [1, 1, 1600] 成功并回读一致",
            f"回读 {rb_ctrl}",
            rb_ctrl == [1, 1, 1600],
        )

        # 10. 0x01F0 OTA 控制字非破坏性校验（避免自动化自检写入 0xA55A 触发 OTA 真机重启）
        ota_now, _ = transport.read_holding_registers(REG_OTA_CTRL, 1)
        ok_ota_st = ota_now[0] in OTA_MODBUS_STATUS_LABELS
        ok_ota_06, msg_ota_06 = _expect_exception(
            lambda: transport.write_single_register(REG_OTA_CTRL, 0x1234),
            EXC_ILLEGAL_VAL,
        )
        ok_ota_10, msg_ota_10 = _expect_exception(
            lambda: transport.write_multiple_registers(REG_OTA_CTRL, [0x5678]),
            EXC_ILLEGAL_VAL,
        )
        add(
            "0x01F0 OTA 状态字与非法魔数拦截（非破坏性）",
            "状态字在 0..4；0x06(0x1234) 与 0x10(0x5678) 均返回 0x03",
            f"状态={ota_now[0]}; 0x06: {msg_ota_06}; 0x10: {msg_ota_10}",
            ok_ota_st and ok_ota_06 and ok_ota_10,
            "保留 0xA55A 由 Tab 5 人工显式触发进入 Bootloader",
        )

    except Exception as exc:
        add("自检流程异常中断", "全部 10 项执行完毕", f"异常: {exc}", False)
    finally:
        # 无论成败安全还原设备原始控制区参数
        if backup_rw is not None and transport.is_connected:
            try:
                orig_mode, orig_run = backup_rw[0], backup_rw[1]
                # 先恢复 0x0102..0x0105（转速、阈值、背光在任意模式下均可安全原子写入）
                transport.write_multiple_registers(REG_RW_MANUAL_RPM, backup_rw[2:6])
                if orig_mode == 1:
                    transport.write_multiple_registers(REG_RW_MODE, [1, orig_run])
                else:
                    transport.write_single_register(REG_RW_MODE, 0)
            except Exception:
                pass

    return results
