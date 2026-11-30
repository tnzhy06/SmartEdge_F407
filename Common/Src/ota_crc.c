/**
 * @file    ota_crc.c
 * @brief   OTA 共享纯 C11 CRC 算法实现（IEEE 802.3 CRC32 与 CRC16-XMODEM）
 * @date    2026-11-30
 * @note    采用按位逐字节实现，零查找表 ROM 开销，适合 48 KB Bootloader 与 App 共享
 */

#include "ota_crc.h"

/** @brief IEEE 802.3 CRC32 反射多项式 */
#define OTA_CRC32_POLY (0xEDB88320UL)

/** @brief CRC16-XMODEM 标准多项式（YMODEM-1K 使用） */
#define OTA_CRC16_XMODEM_POLY (0x1021U)

uint32_t OtaCrc32_Init(void)
{
  return 0xFFFFFFFFUL;
}

uint32_t OtaCrc32_Update(uint32_t crc, const uint8_t *data, size_t len)
{
  if ((data == NULL) || (len == 0U))
  {
    return crc;
  }

  for (size_t i = 0U; i < len; i++)
  {
    crc ^= (uint32_t)data[i];
    for (uint8_t bit = 0U; bit < 8U; bit++)
    {
      if ((crc & 1UL) != 0UL)
      {
        crc = (crc >> 1) ^ OTA_CRC32_POLY;
      }
      else
      {
        crc >>= 1;
      }
    }
  }
  return crc;
}

uint32_t OtaCrc32_Final(uint32_t crc)
{
  return ~crc;
}

uint32_t OtaCrc32_Calc(const uint8_t *data, size_t len)
{
  uint32_t crc = OtaCrc32_Init();
  crc = OtaCrc32_Update(crc, data, len);
  return OtaCrc32_Final(crc);
}

uint16_t OtaCrc16_Xmodem(const uint8_t *data, size_t len)
{
  uint16_t crc = 0x0000U;

  if ((data == NULL) || (len == 0U))
  {
    return crc;
  }

  for (size_t i = 0U; i < len; i++)
  {
    crc ^= (uint16_t)((uint16_t)data[i] << 8);
    for (uint8_t bit = 0U; bit < 8U; bit++)
    {
      if ((crc & 0x8000U) != 0U)
      {
        crc = (uint16_t)((crc << 1) ^ OTA_CRC16_XMODEM_POLY);
      }
      else
      {
        crc = (uint16_t)(crc << 1);
      }
    }
  }
  return crc;
}
