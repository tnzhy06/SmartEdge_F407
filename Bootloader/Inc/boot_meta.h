/**
 * @file    boot_meta.h
 * @brief   Bootloader 侧 OTA 元数据掉电原子持久化接口（Sector 3 256 槽追加 + Sector 4 兜底）
 * @date    2026-11-30
 * @note    与 App 侧共享同一套 OtaMetaRecord_t 格式（Common/Inc/ota_meta.h）
 */

#ifndef BOOT_META_H
#define BOOT_META_H

#include <stdint.h>
#include "boot_err.h"
#include "ota_meta.h"

/**
 * @brief  从 Sector 3（主区）及 Sector 4（满槽回卷备份区）扫描并读取序号最大的有效元数据记录
 * @param[out] out_rec 输出最新有效记录（若尚无记录则填充默认 IDLE 记录且 seq = 0）
 * @return uint8_t     1 表示找到有效持久化记录；0 表示空片/尚未写入（返回默认 IDLE）
 */
uint8_t BootMeta_ReadLatest(OtaMetaRecord_t *out_rec);

/**
 * @brief  以掉电原子方式追加一条新元数据记录（自动递增 seq 并填充 magic/CRC32）
 * @param[in,out] rec 待写入的记录（调用方填写业务字段，本函数自动分配 seq 与 crc32）
 * @return BootErr_t  BOOT_OK 写入成功；BOOT_ERR_IO Flash 擦写失败
 * @note   常规写入直接落在 Sector 3 下一个全 0xFF 槽（< 1 ms，零擦除）；
 *         仅当 256 槽全部占满时先写入 Sector 4 兜底备份再擦除 Sector 3 回卷至槽 0
 */
BootErr_t BootMeta_Append(OtaMetaRecord_t *rec);

#endif /* BOOT_META_H */
