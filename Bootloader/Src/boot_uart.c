/**
 * @file    boot_uart.c
 * @brief   Bootloader 串口 USART1 轮询驱动实现（PA9 TX / PA10 RX, 115200-8N1）
 * @date    2026-11-30
 * @note    使用寄存器级快速轮询收发，避免 HAL_UART_Receive 在高密度 YMODEM-1K 帧间产生额外开销
 */

#include "boot_uart.h"
#include "stm32f4xx_hal.h"
#include <stdarg.h>
#include <stdio.h>

/** @brief 格式化输出静态缓冲大小（字节） */
#define BOOT_UART_PRINT_BUF_SIZE (256U)

/** @brief Bootloader USART1 句柄 */
static UART_HandleTypeDef s_huart1;

BootErr_t BootUart_Init(void)
{
  GPIO_InitTypeDef gpio = {0};

  __HAL_RCC_GPIOA_CLK_ENABLE();
  __HAL_RCC_USART1_CLK_ENABLE();

  /* PA9: USART1_TX (AF7 推挽高速) */
  gpio.Pin = GPIO_PIN_9;
  gpio.Mode = GPIO_MODE_AF_PP;
  gpio.Pull = GPIO_NOPULL;
  gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
  gpio.Alternate = GPIO_AF7_USART1;
  HAL_GPIO_Init(GPIOA, &gpio);

  /* PA10: USART1_RX (AF7 上拉输入，防浮空误触发起始位) */
  gpio.Pin = GPIO_PIN_10;
  gpio.Mode = GPIO_MODE_AF_PP;
  gpio.Pull = GPIO_PULLUP;
  gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
  gpio.Alternate = GPIO_AF7_USART1;
  HAL_GPIO_Init(GPIOA, &gpio);

  s_huart1.Instance = USART1;
  s_huart1.Init.BaudRate = 115200UL;
  s_huart1.Init.WordLength = UART_WORDLENGTH_8B;
  s_huart1.Init.StopBits = UART_STOPBITS_1;
  s_huart1.Init.Parity = UART_PARITY_NONE;
  s_huart1.Init.Mode = UART_MODE_TX_RX;
  s_huart1.Init.HwFlowCtl = UART_HWCONTROL_NONE;
  s_huart1.Init.OverSampling = UART_OVERSAMPLING_16;

  if (HAL_UART_Init(&s_huart1) != HAL_OK)
  {
    return BOOT_ERR_IO;
  }

  BootUart_FlushRx();
  return BOOT_OK;
}

void BootUart_DeInit(void)
{
  uint32_t start = HAL_GetTick();

  /* 等待最后一个字节的停止位完全移出，防止跳转 App 时串口末行截断或乱码 */
  while (__HAL_UART_GET_FLAG(&s_huart1, UART_FLAG_TC) == RESET)
  {
    if ((HAL_GetTick() - start) >= 50UL)
    {
      break;
    }
  }

  (void)HAL_UART_DeInit(&s_huart1);
  HAL_GPIO_DeInit(GPIOA, GPIO_PIN_9 | GPIO_PIN_10);
  __HAL_RCC_USART1_CLK_DISABLE();
}

void BootUart_SendByte(uint8_t byte)
{
  while ((USART1->SR & USART_SR_TXE) == 0UL)
  {
  }
  USART1->DR = (uint32_t)byte;
}

BootErr_t BootUart_RecvByte(uint8_t *out_byte, uint32_t timeout_ms)
{
  uint32_t start;

  if (out_byte == NULL)
  {
    return BOOT_ERR_PARAM;
  }

  start = HAL_GetTick();
  for (;;)
  {
    uint32_t sr = USART1->SR;

    /* 发生溢出/帧错/噪声时按 STM32F4 硬件序列先读 SR 再读 DR 丢弃坏字节，并立即 continue 防二次误读 */
    if ((sr & (USART_SR_ORE | USART_SR_FE | USART_SR_NE | USART_SR_PE)) != 0UL)
    {
      volatile uint32_t dummy = USART1->DR;
      (void)dummy;
      continue;
    }

    if ((sr & USART_SR_RXNE) != 0UL)
    {
      *out_byte = (uint8_t)(USART1->DR & 0xFFUL);
      return BOOT_OK;
    }

    if ((HAL_GetTick() - start) >= timeout_ms)
    {
      return BOOT_ERR_TIMEOUT;
    }
  }
}

BootErr_t BootUart_RecvBytes(uint8_t *buf, uint32_t len, uint32_t timeout_ms)
{
  if ((buf == NULL) && (len > 0UL))
  {
    return BOOT_ERR_PARAM;
  }

  for (uint32_t i = 0UL; i < len; i++)
  {
    BootErr_t err = BootUart_RecvByte(&buf[i], timeout_ms);
    if (err != BOOT_OK)
    {
      return err;
    }
  }
  return BOOT_OK;
}

void BootUart_FlushRx(void)
{
  while ((USART1->SR & (USART_SR_RXNE | USART_SR_ORE | USART_SR_FE | USART_SR_NE | USART_SR_PE)) !=
         0UL)
  {
    volatile uint32_t dummy = USART1->DR;
    (void)dummy;
  }
}

void BootUart_Printf(const char *fmt, ...)
{
  char buf[BOOT_UART_PRINT_BUF_SIZE];
  va_list ap;
  int n;

  if (fmt == NULL)
  {
    return;
  }

  va_start(ap, fmt);
  n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);

  if (n <= 0)
  {
    return;
  }

  size_t send_len = ((size_t)n >= sizeof(buf)) ? (sizeof(buf) - 1U) : (size_t)n;
  for (size_t i = 0U; i < send_len; i++)
  {
    BootUart_SendByte((uint8_t)buf[i]);
  }
}
