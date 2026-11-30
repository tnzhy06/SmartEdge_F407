/**
 * @file    boot_uart.h
 * @brief   Bootloader 调试与 YMODEM 串口驱动接口（USART1: PA9/PA10, 115200-8N1）
 * @date    2026-11-30
 * @note    纯轮询模式实现，零 DMA / 零中断复杂性，跳转 App 前必须调用 BootUart_DeInit()
 */

#ifndef BOOT_UART_H
#define BOOT_UART_H

#include <stdint.h>
#include "boot_err.h"

/**
 * @brief  初始化 USART1（PA9 TX / PA10 RX，115200 bps, 8N1）
 * @return BootErr_t BOOT_OK 成功；BOOT_ERR_IO HAL 初始化失败
 */
BootErr_t BootUart_Init(void);

/**
 * @brief  等待最后一字节发送完全结束（TC）并反初始化 USART1 与 GPIO，为跳转 App 做好准备
 */
void BootUart_DeInit(void);

/**
 * @brief  发送单个字节（阻塞等待 TXE）
 * @param[in] byte 待发送字节
 */
void BootUart_SendByte(uint8_t byte);

/**
 * @brief  在指定超时时间内接收单个字节（自动清除 ORE/FE/NE 帧错误标志）
 * @param[out] out_byte   接收到的字节指针（非空）
 * @param[in]  timeout_ms 最长等待超时（单位：ms）
 * @return BootErr_t      BOOT_OK 成功；BOOT_ERR_TIMEOUT 超时；BOOT_ERR_PARAM 参数非法
 */
BootErr_t BootUart_RecvByte(uint8_t *out_byte, uint32_t timeout_ms);

/**
 * @brief  连续接收指定长度字节流（每个字节独立计超时上限）
 * @param[out] buf        目标接收缓冲区（非空）
 * @param[in]  len        期望接收字节数
 * @param[in]  timeout_ms 单字节最大间隔超时（单位：ms）
 * @return BootErr_t      BOOT_OK 成功；BOOT_ERR_TIMEOUT 超时；BOOT_ERR_PARAM 参数非法
 */
BootErr_t BootUart_RecvBytes(uint8_t *buf, uint32_t len, uint32_t timeout_ms);

/**
 * @brief  清空 USART1 硬件接收寄存器与错误标志（用于 YMODEM 错误重试前去残渣）
 */
void BootUart_FlushRx(void);

/**
 * @brief  格式化输出调试字符串至 USART1（内部限长 256 B，禁用不安全 sprintf）
 * @param[in] fmt printf 风格格式串（非空）
 */
void BootUart_Printf(const char *fmt, ...);

#endif /* BOOT_UART_H */
