/**
 * @file    bsp_wdt.c
 * @brief   独立看门狗（IWDG）板级驱动实现
 * @date    2026-11-29
 * @note    通过原子标志 s_wdt_started 保护未启动阶段调用 Bsp_WdtRefresh() 不访问未初始化句柄
 */

#include "bsp_wdt.h"
#include "iwdg.h"

/** @brief IWDG 是否已启动原子标志（0=未启动，1=已启动） */
static uint8_t s_wdt_started = 0U;

AppErr_t Bsp_WdtStart(void)
{
  /* 保证重复调用幂等，不反复重配 IWDG 寄存器 */
  if (__atomic_load_n(&s_wdt_started, __ATOMIC_ACQUIRE) != 0U)
  {
    return APP_OK;
  }

  MX_IWDG_Init();
  __atomic_store_n(&s_wdt_started, 1U, __ATOMIC_RELEASE);
  return APP_OK;
}

void Bsp_WdtRefresh(void)
{
  if (__atomic_load_n(&s_wdt_started, __ATOMIC_ACQUIRE) != 0U)
  {
    (void)HAL_IWDG_Refresh(&hiwdg);
  }
}

uint8_t Bsp_WdtIsStarted(void)
{
  return __atomic_load_n(&s_wdt_started, __ATOMIC_ACQUIRE);
}
