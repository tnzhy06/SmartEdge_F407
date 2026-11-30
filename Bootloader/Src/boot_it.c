/**
 * @file    boot_it.c
 * @brief   Bootloader 最小异常与 SysTick 中断服务例程
 * @date    2026-11-30
 * @note    仅在 Bootloader 运行期间生效；跳转 App 前将停止 SysTick 并重定位 SCB->VTOR 至 0x0802_0200
 */

#include "stm32f4xx_hal.h"

/**
 * @brief  NMI 不可屏蔽中断处理
 */
void NMI_Handler(void)
{
  for (;;)
  {
  }
}

/**
 * @brief  硬件错误异常处理
 */
void HardFault_Handler(void)
{
  for (;;)
  {
  }
}

/**
 * @brief  内存管理异常处理
 */
void MemManage_Handler(void)
{
  for (;;)
  {
  }
}

/**
 * @brief  总线错误异常处理
 */
void BusFault_Handler(void)
{
  for (;;)
  {
  }
}

/**
 * @brief  用法错误异常处理
 */
void UsageFault_Handler(void)
{
  for (;;)
  {
  }
}

/**
 * @brief  1 ms 系统滴答中断处理（驱动 HAL_GetTick 与串口/按键超时）
 */
void SysTick_Handler(void)
{
  HAL_IncTick();
}
