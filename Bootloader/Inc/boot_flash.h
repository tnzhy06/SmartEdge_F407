/**
 * @file    boot_flash.h
 * @brief   Bootloader 专用片内 Flash 安全擦写、镜像校验与双槽搬运接口
 * @date    2026-11-30
 * @note    严格地址白名单守卫：严禁任何接口擦除或改写 Sector 0..2（Bootloader）与 Sector 11（配置区）
 */

#ifndef BOOT_FLASH_H
#define BOOT_FLASH_H

#include <stdint.h>
#include "boot_err.h"
#include "ota_format.h"
#include "ota_meta.h"

/**
 * @brief  擦除单个指定 Flash 扇区（仅允许 Sector 3..10，严禁碰 Bootloader 与 Sector 11）
 * @param[in] hal_sector STM32 HAL 扇区号（FLASH_SECTOR_3 .. FLASH_SECTOR_10）
 * @return BootErr_t     BOOT_OK 成功；BOOT_ERR_PERM 扇区越界；BOOT_ERR_IO 硬件擦除失败
 * @note   擦除前/后自动刷新 IWDG（若看门狗已启动），防止 128 KB 扇区擦除阻塞导致误复位
 */
BootErr_t BootFlash_EraseSector(uint32_t hal_sector);

/**
 * @brief  按 32 位字向允许的 Flash 目标区间写入字节流（尾部不足 4 字节自动补 0xFF）
 * @param[in] dst_addr 目标 Flash 起始地址（必须 4 字节对齐且位于 Sector 3..10 内）
 * @param[in] data     源数据缓冲区（非空）
 * @param[in] len      写入字节数（> 0，且末地址不得越出 Sector 10）
 * @return BootErr_t   BOOT_OK 写入并逐字节回读一致；BOOT_ERR_PARAM/PERM/IO 失败
 */
BootErr_t BootFlash_Program(uint32_t dst_addr, const uint8_t *data, uint32_t len);

/**
 * @brief  按需擦除 Slot B（Sector 8..10）中覆盖 [offset, offset + len) 的未擦除扇区
 * @param[in]     offset      相对于 Slot B 基址的写入偏移
 * @param[in]     len         本次待写入字节数
 * @param[in,out] erased_mask 已擦除扇区位图（bit0=S8, bit1=S9, bit2=S10），由调用方初始化为 0
 * @return BootErr_t          BOOT_OK 成功；BOOT_ERR_PARAM 越界；BOOT_ERR_IO 擦除失败
 */
BootErr_t BootFlash_EnsureSlotBErased(uint32_t offset, uint32_t len, uint8_t *erased_mask);

/**
 * @brief  完整校验指定槽位（Slot A 或 Slot B）中的 512 B 镜像头、向量表、CRC32 与 SHA-256
 * @param[in]  slot_addr 槽位基址（OTA_FLASH_SLOT_A_ADDR 或 OTA_FLASH_SLOT_B_ADDR）
 * @param[out] out_hdr   可选输出校验通过的镜像头副本（允许为 NULL）
 * @param[out] out_err   可选输出细化 Bootloader 错误码（OtaBootErr_t，允许为 NULL）
 * @return BootErr_t     BOOT_OK 镜像完整合法；BOOT_ERR_IO 校验失败
 */
BootErr_t BootFlash_VerifySlot(uint32_t slot_addr, OtaImageHeader_t *out_hdr, uint8_t *out_err);

/**
 * @brief  校验 Slot B 并搬运完整镜像（512 B 头 + 载荷）至 Slot A，随后执行双校验
 * @param[in]  expected_sha 可选期望的 32 字节 SHA-256（来自元数据；若为 NULL 则仅按头内摘要校验）
 * @param[out] out_hdr      可选输出安装成功的镜像头副本（允许为 NULL）
 * @param[out] out_err      可选输出细化错误码（OtaBootErr_t，允许为 NULL）
 * @return BootErr_t        BOOT_OK 搬运与回读校验全部通过；否则返回错误码
 * @note   调用前 Slot A 未被擦除时若 Slot B 校验失败，将直接返回失败且不破坏现有 Slot A
 */
BootErr_t BootFlash_InstallSlotBToSlotA(const uint8_t *expected_sha,
                                        OtaImageHeader_t *out_hdr,
                                        uint8_t *out_err);

#endif /* BOOT_FLASH_H */
