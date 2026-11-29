/**
 * @file    app_pm.h
 * @brief   低功耗外设挂起、恢复与唤醒源配置预留接口定义（EXT-LP-001 / EXT-LP-002）
 * @date    2026-11-29
 * @note    遵循 SDD 6.8 节简洁接口规划，为后续引入 STM32 Stop/Standby 或 FreeRTOS Tickless Idle
 *          提供统一的外设生命周期管理与 PA0 (SYS_WKUP) / RTC 定时唤醒接入桩
 */

#ifndef APP_PM_H
#define APP_PM_H

#include <stdint.h>
#include "app_err.h"

/**
 * @brief  按安全顺序挂起主要高耗电外设（关 LCD 背光 -> 刷盘卸载 TF -> 停 ETH/CAN/RS-485）
 * @note   内部通过 AppLog_SuspendAndFlush() 由 LogTask 单线程安全卸载 FatFs，绝不产生跨线程竞态
 */
void App_PmSuspendPeripherals(void);

/**
 * @brief  按逆序恢复已挂起的外设并还原掉电配置中的 LCD 背光占空比
 */
void App_PmResumePeripherals(void);

/**
 * @brief  配置低功耗唤醒源预留桩（PA0 SYS_WKUP 上升沿 + 可选 RTC 周期唤醒秒数）
 * @param[in] rtc_sec RTC 定时唤醒周期（单位：秒；0 表示仅使能 PA0 按键唤醒）
 * @return AppErr_t   APP_OK 配置完成；APP_ERR_PARAM 周期超过 16 位 RTC WakeUp 上限（65535 s）
 */
AppErr_t App_PmConfigWakeup(uint32_t rtc_sec);

#endif /* APP_PM_H */
