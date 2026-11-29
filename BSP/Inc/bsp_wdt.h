/**
 * @file    bsp_wdt.h
 * @brief   独立看门狗（IWDG）板级驱动接口
 * @date    2026-11-29
 * @note    依赖 CubeMX 生成的 Core/Inc/iwdg.h（hiwdg，Prescaler=64，Reload=2000，理论超时约 4.0 s）；
 *          不在 main() 中自动启动，由 defaultTask 调度就绪后统一调用 Bsp_WdtStart() 开启，避免 DR-04 误复位
 */

#ifndef BSP_WDT_H
#define BSP_WDT_H

#include <stdint.h>
#include "app_err.h"

/**
 * @brief  启动片内独立看门狗（IWDG，约 4.0 s 硬件超时）
 * @return AppErr_t APP_OK 启动成功（重复调用幂等返回 APP_OK）
 * @note   一旦启动硬件看门狗，STM32F407 无法通过软件关闭，只能持续按期调用 Bsp_WdtRefresh() 喂狗
 */
AppErr_t Bsp_WdtStart(void);

/**
 * @brief  执行一次 IWDG 硬件喂狗（重装计数值 2000）
 * @note   若尚未调用 Bsp_WdtStart()，本函数安全空返回；可供 Sector 11 擦写前后双喂狗调用
 */
void Bsp_WdtRefresh(void);

/**
 * @brief  查询硬件 IWDG 是否已经启动
 * @return uint8_t 1 表示已启动，0 表示尚未启动
 */
uint8_t Bsp_WdtIsStarted(void);

#endif /* BSP_WDT_H */
