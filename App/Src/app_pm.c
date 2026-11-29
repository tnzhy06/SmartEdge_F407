/**
 * @file    app_pm.c
 * @brief   低功耗外设挂起、恢复与唤醒源配置预留桩实现（EXT-LP-001 / EXT-LP-002）
 * @date    2026-11-29
 * @note    本阶段提供完整有序的外设挂起/恢复骨架，不主动进入 Stop/Standby 休眠，
 *          避免阻塞实时监控与看门狗演示；ETH 挂起/恢复严格经 NetTask 协调，TF 卸载严格经 LogTask 协调
 */

#include "app_pm.h"
#include "app_data.h"
#include "app_logger.h"
#include "app_net.h"
#include "bsp_st7789.h"
#include "bsp_uart_cli.h"
#include "can.h"
#include "cmsis_os.h"
#include "main.h"
#include "rtc.h"
#include "stm32f4xx_hal.h"
#include "usart.h"

/** @brief 挂起外设时等待 LogTask 与 NetTask 安全退出的超时上限（单位：ms） */
#define PM_LOG_SUSPEND_TMO_MS 2000U
#define PM_NET_SUSPEND_TMO_MS 1500U

void App_PmSuspendPeripherals(void)
{
  /* 1. 关闭 LCD 背光 PWM 降低整板功耗 */
  Bsp_LcdSetBacklight(0U);

  /* 2. 安全刷盘并卸载 TF 卡（严格经 LogTask 单线程执行，超时报警不并发碰 FatFs） */
  if (AppLog_SuspendAndFlush(PM_LOG_SUSPEND_TMO_MS) != APP_OK)
  {
    Bsp_CliPrintf("[PM] WARN: LogTask suspend/unmount timed out.\r\n");
  }

  /* 3. 通过 NetTask 安全关闭 Socket、同步 Link Down 状态并停掉 ETH MAC，避免恢复时失步 */
  if (AppNet_Suspend(PM_NET_SUSPEND_TMO_MS) != APP_OK)
  {
    Bsp_CliPrintf("[PM] WARN: NetTask suspend timed out.\r\n");
  }

  /* 4. 停止双路 CAN 外设，中止 RS-485 USART2 DMA 并显式拉低 PD4 释放总线驱动 */
  (void)HAL_CAN_Stop(&hcan1);
  (void)HAL_CAN_Stop(&hcan2);
  (void)HAL_UART_Abort(&huart2);
  HAL_GPIO_WritePin(RS485_DE_RE_GPIO_Port, RS485_DE_RE_Pin, GPIO_PIN_RESET);
}

void App_PmResumePeripherals(void)
{
  AppState_t snap;

  /* 1. 恢复双路 CAN 外设运行 */
  (void)HAL_CAN_Start(&hcan1);
  (void)HAL_CAN_Start(&hcan2);

  /* 2. 解除 NetTask 挂起（s_link_up 已复位为 0，即使未拔插网线也将自动重新建链并拉起 ETH MAC） */
  AppNet_Resume();

  /* 3. 解除 LogTask 挂起（将自动重新检测并挂载 TF 卡） */
  AppLog_Resume();

  /* 4. 恢复当前配置的 LCD 背光占空比 */
  AppData_GetSnapshot(&snap);
  Bsp_LcdSetBacklight(snap.backlight_pct);
}

AppErr_t App_PmConfigWakeup(uint32_t rtc_sec)
{
  HAL_StatusTypeDef ret = HAL_OK;
  int32_t sched_lock = -1;

  if (rtc_sec > 65535UL)
  {
    return APP_ERR_PARAM;
  }

  /* 预留 PA0 (SYS_WKUP / 板载 SW2) 上升沿硬件唤醒使能 */
  HAL_PWR_EnableWakeUpPin(PWR_WAKEUP_PIN1);

  /* 保护共享 &hrtc 句柄避免与实时时钟读取产生 HAL_BUSY 竞态 */
  if (osKernelGetState() == osKernelRunning)
  {
    sched_lock = osKernelLock();
  }

  /* 无论 rtc_sec 是否为 0，均先停用旧的 RTC 定时唤醒器，确保 rtc_sec == 0 可彻底关闭定时唤醒 */
  (void)HAL_RTCEx_DeactivateWakeUpTimer(&hrtc);

  if (rtc_sec > 0UL)
  {
    HAL_NVIC_SetPriority(RTC_WKUP_IRQn, 8U, 0U);
    HAL_NVIC_EnableIRQ(RTC_WKUP_IRQn);
    /* 采用中断版 SetWakeUpTimer_IT，使能 RTC_IT_WUT 与 EXTI22 上升沿，真正具备 Stop/Standby 唤醒能力 */
    ret = HAL_RTCEx_SetWakeUpTimer_IT(&hrtc, rtc_sec - 1UL, RTC_WAKEUPCLOCK_CK_SPRE_16BITS);
  }
  else
  {
    HAL_NVIC_DisableIRQ(RTC_WKUP_IRQn);
  }

  if (sched_lock >= 0)
  {
    (void)osKernelRestoreLock(sched_lock);
  }

  return (ret == HAL_OK) ? APP_OK : APP_ERR_IO;
}

/**
 * @brief  覆盖启动文件弱定义的 RTC 唤醒中断服务例程，清 EXTI22 与 WUTF 标志防止落入 Default_Handler
 */
void RTC_WKUP_IRQHandler(void)
{
  HAL_RTCEx_WakeUpTimerIRQHandler(&hrtc);
}
