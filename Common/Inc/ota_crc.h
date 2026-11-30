/**
 * @file    ota_crc.h
 * @brief   OTA 共享纯 C11 CRC 校验算法接口（IEEE CRC32 与 YMODEM CRC16-XMODEM）
 * @date    2026-11-30
 * @note    纯平台无关实现，供 Bootloader、App 与主机算法自测共同使用
 */

#ifndef OTA_CRC_H
#define OTA_CRC_H

#include <stddef.h>
#include <stdint.h>

/**
 * @brief  初始化流式 IEEE 802.3 CRC32 计算初始值
 * @return uint32_t 初始中间态 0xFFFFFFFFUL
 */
uint32_t OtaCrc32_Init(void);

/**
 * @brief  流式增量更新 IEEE CRC32（反射多项式 0xEDB88320）
 * @param[in] crc  上一轮 OtaCrc32_Init / OtaCrc32_Update 返回的中间态
 * @param[in] data 待参与计算的数据缓冲区指针（len > 0 时非空）
 * @param[in] len  数据字节数
 * @return uint32_t 更新后的中间态
 */
uint32_t OtaCrc32_Update(uint32_t crc, const uint8_t *data, size_t len);

/**
 * @brief  完成流式 IEEE CRC32 输出最终异或结果
 * @param[in] crc 中间态
 * @return uint32_t 最终 IEEE CRC32 值（与 Python zlib.crc32 一致）
 */
uint32_t OtaCrc32_Final(uint32_t crc);

/**
 * @brief  一次性计算连续内存块的 IEEE CRC32
 * @param[in] data 输入缓冲区指针（len > 0 时非空）
 * @param[in] len  数据字节数
 * @return uint32_t IEEE CRC32 校验和
 */
uint32_t OtaCrc32_Calc(const uint8_t *data, size_t len);

/**
 * @brief  计算标准 CRC16-XMODEM（多项式 0x1021，初值 0x0000，无反射，供 YMODEM-1K 使用）
 * @param[in] data 输入缓冲区指针（len > 0 时非空）
 * @param[in] len  数据字节数
 * @return uint16_t 16 位 CRC 校验值（高字节在前发送）
 */
uint16_t OtaCrc16_Xmodem(const uint8_t *data, size_t len);

#endif /* OTA_CRC_H */
