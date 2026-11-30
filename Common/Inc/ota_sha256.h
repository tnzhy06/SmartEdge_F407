/**
 * @file    ota_sha256.h
 * @brief   OTA 共享纯 C11 SHA-256 流式摘要算法接口（FIPS 180-4）
 * @date    2026-11-30
 * @note    零动态内存、栈开销极低（< 256 B），由 Bootloader 与主工程 App 共享
 */

#ifndef OTA_SHA256_H
#define OTA_SHA256_H

#include <stddef.h>
#include <stdint.h>

/** @brief SHA-256 摘要长度（字节） */
#define OTA_SHA256_DIGEST_SIZE (32U)

/** @brief SHA-256 流式计算上下文结构体 */
typedef struct
{
  uint32_t state[8];     /**< 8 个 32 位哈希状态寄存器 H0..H7 */
  uint64_t bit_len;      /**< 已输入消息累计总比特数 */
  uint8_t buf[64];       /**< 64 字节（512 bit）分组缓存 */
  uint32_t buf_len;      /**< 当前分组缓存中有效字节数（0..63） */
} OtaSha256Ctx_t;

/**
 * @brief  初始化 SHA-256 流式计算上下文
 * @param[out] ctx 上下文结构体指针（非空）
 */
void OtaSha256_Init(OtaSha256Ctx_t *ctx);

/**
 * @brief  向 SHA-256 上下文喂入任意长度数据流
 * @param[in,out] ctx  上下文结构体指针（非空）
 * @param[in]     data 输入字节缓冲区指针（len > 0 时非空）
 * @param[in]     len  输入字节数
 */
void OtaSha256_Update(OtaSha256Ctx_t *ctx, const uint8_t *data, size_t len);

/**
 * @brief  完成填充并输出 32 字节 SHA-256 摘要
 * @param[in,out] ctx    上下文结构体指针（非空）
 * @param[out]    digest 输出 32 字节摘要缓冲区（非空）
 */
void OtaSha256_Final(OtaSha256Ctx_t *ctx, uint8_t digest[OTA_SHA256_DIGEST_SIZE]);

/**
 * @brief  一次性计算连续内存块的 SHA-256 摘要
 * @param[in]  data   输入字节缓冲区指针（len > 0 时非空）
 * @param[in]  len    输入字节数
 * @param[out] digest 输出 32 字节摘要缓冲区（非空）
 */
void OtaSha256_Calc(const uint8_t *data, size_t len, uint8_t digest[OTA_SHA256_DIGEST_SIZE]);

#endif /* OTA_SHA256_H */
