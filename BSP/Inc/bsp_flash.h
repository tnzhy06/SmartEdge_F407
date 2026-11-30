/**
 * @file    bsp_flash.h
 * @brief   STM32F407 片内 Flash 安全擦写板级驱动接口（配置区 Sector 11 + OTA 元数据/Slot B）
 * @date    2026-11-30
 * @note    1. 严格地址与扇区白名单：App 侧禁止擦写 Bootloader（Sector 0..2）与运行槽 Slot A（Sector 5..7）；
 *          2. 仅依赖 HAL Flash 驱动、app_err.h、bsp_wdt.h 与纯常量头 ota_format.h，绝不反向依赖 App/
 */

#ifndef BSP_FLASH_H
#define BSP_FLASH_H

#include <stdint.h>
#include "app_err.h"

/** @brief STM32F407VGT6 Sector 11 起始地址（128 KB 独立配置扇区） */
#define BSP_FLASH_SECTOR11_ADDR 0x080E0000UL

/** @brief STM32F407VGT6 Sector 11 容量（字节） */
#define BSP_FLASH_SECTOR11_SIZE (128UL * 1024UL)

/** @brief STM32F407VGT6 片内 Flash 合法起始与结束地址 */
#define BSP_FLASH_BASE_ADDR 0x08000000UL
#define BSP_FLASH_END_ADDR  0x08100000UL

/**
 * @brief  从片内 Flash 任意合法区间读取字节流
 * @param[in]  addr 源 Flash 起始地址（必须位于 0x08000000..0x080FFFFF 内）
 * @param[out] buf  目标内存缓冲区指针（非空）
 * @param[in]  len  读取字节数（> 0，且 addr + len 不越界）
 * @return AppErr_t APP_OK 成功；APP_ERR_PARAM 地址或参数非法
 */
AppErr_t Bsp_FlashRead(uint32_t addr, void *buf, uint32_t len);

/**
 * @brief  整扇区擦除 Sector 11 并按 32 位 Word 写入数据且执行回读校验
 * @param[in] data      待写入数据指针（非空）
 * @param[in] len_bytes 写入字节数（必须为 4 的整数倍且 4 <= len_bytes <= 128 KB）
 * @return AppErr_t     APP_OK 写入并校验通过；APP_ERR_PARAM 参数非法；
 *                      APP_ERR_PERM 中断上下文调用；APP_ERR_BUSY Flash 忙；APP_ERR_IO 擦写失败
 * @warning 擦除 128 KB Sector 11 耗时约 1.0~2.0 s，期间 CPU 取指暂停；调用方须在解锁后重置 CAN 计时
 */
AppErr_t Bsp_FlashEraseWriteSector11(const void *data, uint32_t len_bytes);

/**
 * @brief  擦除单个 OTA 元数据扇区（仅允许 FLASH_SECTOR_3 或 FLASH_SECTOR_4）
 * @param[in] hal_sector STM32 HAL 扇区号（仅限 FLASH_SECTOR_3 / FLASH_SECTOR_4）
 * @return AppErr_t      APP_OK 成功；APP_ERR_PERM 非法扇区或中断上下文；APP_ERR_BUSY/IO 失败
 * @note   擦除前/后自动双次喂狗 Bsp_WdtRefresh()
 */
AppErr_t Bsp_FlashEraseMetaSector(uint32_t hal_sector);

/**
 * @brief  擦除单个 OTA Slot B 下载槽扇区（仅允许 FLASH_SECTOR_8..10，单次只擦 1 个 128 KB 扇区）
 * @param[in] hal_sector STM32 HAL 扇区号（仅限 FLASH_SECTOR_8 / 9 / 10）
 * @return AppErr_t      APP_OK 成功；APP_ERR_PERM 非法扇区或中断上下文；APP_ERR_BUSY/IO 失败
 * @warning 单扇区擦除阻塞 Flash 取指 1~2 s，严禁连续不带间隔/不重置 CAN 计时连擦 3 个扇区
 */
AppErr_t Bsp_FlashEraseSlotBSector(uint32_t hal_sector);

/**
 * @brief  向 OTA 元数据区（Sector 3 或 Sector 4）或下载槽 Slot B（Sector 8..10）按字编程并回读校验
 * @param[in] dst_addr 目标 Flash 地址（须 4 字节对齐且严格落在单个白名单分区内，不可跨 S3/S4 边界）
 * @param[in] data     源字节缓冲区（非空）
 * @param[in] len      写入字节数（> 0，尾部不足 4 B 自动补 0xFF，每写 1 KB 自动刷新看门狗）
 * @return AppErr_t    APP_OK 编程并刷新 ART Cache 回读一致；APP_ERR_PARAM/PERM/BUSY/IO 失败
 */
AppErr_t Bsp_FlashProgramOtaRegion(uint32_t dst_addr, const uint8_t *data, uint32_t len);

#endif /* BSP_FLASH_H */
