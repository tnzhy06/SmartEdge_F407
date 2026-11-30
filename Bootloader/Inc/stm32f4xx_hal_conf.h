/**
 * @file    stm32f4xx_hal_conf.h
 * @brief   SmartEdge_F407 独立 Bootloader 最小 HAL 驱动裁剪配置
 * @date    2026-11-30
 * @note    仅开启 RCC、GPIO、FLASH、UART、IWDG、PWR、CORTEX、DMA（满足 hal_uart.h 类型依赖）
 *          共 8 个最小 HAL 模块，保持裸机镜像极简（< 20 KB）
 */

#ifndef STM32F4XX_HAL_CONF_H
#define STM32F4XX_HAL_CONF_H

#ifdef __cplusplus
extern "C" {
#endif

/* 最小外设模块裁剪 */
#define HAL_MODULE_ENABLED
#define HAL_CORTEX_MODULE_ENABLED
#define HAL_DMA_MODULE_ENABLED
#define HAL_FLASH_MODULE_ENABLED
#define HAL_GPIO_MODULE_ENABLED
#define HAL_IWDG_MODULE_ENABLED
#define HAL_PWR_MODULE_ENABLED
#define HAL_RCC_MODULE_ENABLED
#define HAL_UART_MODULE_ENABLED

/* 晶振频率（对齐天空星 STM32F407VGT6 开发板：HSE 8 MHz / LSE 32.768 kHz） */
#if !defined(HSE_VALUE)
#define HSE_VALUE (8000000U)
#endif

#if !defined(HSE_STARTUP_TIMEOUT)
#define HSE_STARTUP_TIMEOUT (100U)
#endif

#if !defined(HSI_VALUE)
#define HSI_VALUE ((uint32_t)16000000U)
#endif

#if !defined(LSI_VALUE)
#define LSI_VALUE (32000U)
#endif

#if !defined(LSE_VALUE)
#define LSE_VALUE (32768U)
#endif

#if !defined(LSE_STARTUP_TIMEOUT)
#define LSE_STARTUP_TIMEOUT (5000U)
#endif

#if !defined(EXTERNAL_CLOCK_VALUE)
#define EXTERNAL_CLOCK_VALUE (12288000U)
#endif

/* 系统配置 */
#define VDD_VALUE                (3300U)
#define TICK_INT_PRIORITY        (0U)
#define USE_RTOS                 (0U)
#define PREFETCH_ENABLE          (1U)
#define INSTRUCTION_CACHE_ENABLE (1U)
#define DATA_CACHE_ENABLE        (1U)

#define USE_HAL_UART_REGISTER_CALLBACKS (0U)

#ifdef HAL_RCC_MODULE_ENABLED
#include "stm32f4xx_hal_rcc.h"
#endif

#ifdef HAL_GPIO_MODULE_ENABLED
#include "stm32f4xx_hal_gpio.h"
#endif

#ifdef HAL_CORTEX_MODULE_ENABLED
#include "stm32f4xx_hal_cortex.h"
#endif

#ifdef HAL_DMA_MODULE_ENABLED
#include "stm32f4xx_hal_dma.h"
#endif

#ifdef HAL_FLASH_MODULE_ENABLED
#include "stm32f4xx_hal_flash.h"
#endif

#ifdef HAL_IWDG_MODULE_ENABLED
#include "stm32f4xx_hal_iwdg.h"
#endif

#ifdef HAL_PWR_MODULE_ENABLED
#include "stm32f4xx_hal_pwr.h"
#endif

#ifdef HAL_UART_MODULE_ENABLED
#include "stm32f4xx_hal_uart.h"
#endif

#define assert_param(expr) ((void)0U)

#ifdef __cplusplus
}
#endif

#endif /* STM32F4XX_HAL_CONF_H */
