/**
 * @file    boot_meta.c
 * @brief   Bootloader 侧 OTA 元数据掉电原子持久化实现（Sector 3 256 槽 + Sector 4 回卷备份）
 * @date    2026-11-30
 * @note    1. 每次状态迁移向 Sector 3 下一个全 0xFF 空槽追加 64 B 记录，耗时 < 1 ms 且零擦除；
 *          2. 仅在 256 槽全部写满时先写 Sector 4 槽 0 兜底，再擦除 Sector 3 写槽 0，
 *             任一时刻断电都能通过扫描最大合法 seq 恢复最新状态
 */

#include "boot_meta.h"
#include "boot_flash.h"
#include "stm32f4xx_hal.h"
#include <stddef.h>
#include <string.h>

/**
 * @brief  判断指定 Flash 区间是否全部处于未编程擦除态（全 0xFF）
 * @param[in] addr 起始 Flash 地址
 * @param[in] len  检查字节数
 * @return uint8_t 1 表示全 0xFF 空槽；0 表示已写入数据
 */
static uint8_t IsRegionBlank(uint32_t addr, uint32_t len)
{
  const uint8_t *p = (const uint8_t *)addr;

  for (uint32_t i = 0UL; i < len; i++)
  {
    if (p[i] != 0xFFU)
    {
      return 0U;
    }
  }
  return 1U;
}

/**
 * @brief  扫描 Sector 3 全部 256 槽，找出最新合法记录与最后一个非空槽下标
 * @param[out] out_best        若找到有效记录则输出最大 seq 的记录（允许为 NULL）
 * @param[out] out_next_slot   输出下一个可写入的空槽下标（0..256，256 表示 Sector 3 已满）
 * @return uint8_t             1 找到合法记录；0 Sector 3 中无合法记录
 */
static uint8_t ScanPrimarySector(OtaMetaRecord_t *out_best, uint32_t *out_next_slot)
{
  uint8_t found = 0U;
  uint32_t best_seq = 0UL;
  uint32_t next_slot = 0UL;
  OtaMetaRecord_t best = {0};

  for (uint32_t idx = 0UL; idx < OTA_META_SLOTS_PRI; idx++)
  {
    uint32_t addr = OTA_FLASH_META_PRI_ADDR + (idx * OTA_META_RECORD_SIZE);

    if (IsRegionBlank(addr, OTA_META_RECORD_SIZE) != 0U)
    {
      continue;
    }

    /* 记录最后一个非空槽的后继下标，确保跳过异常断电残留的半写槽而不覆盖旧槽 */
    next_slot = idx + 1UL;

    {
      OtaMetaRecord_t tmp;
      memcpy(&tmp, (const void *)addr, sizeof(tmp));
      if ((OtaMeta_ValidateRecord(&tmp) != 0U) && (tmp.seq >= best_seq))
      {
        best = tmp;
        best_seq = tmp.seq;
        found = 1U;
      }
    }
  }

  if ((found != 0U) && (out_best != NULL))
  {
    *out_best = best;
  }
  if (out_next_slot != NULL)
  {
    *out_next_slot = next_slot;
  }
  return found;
}

/**
 * @brief  同时检查 Sector 3 主区与 Sector 4 回卷备份区，返回最新记录、主区下一空槽及来源标记
 * @param[out] out_rec         输出最新有效记录（未找到时填充默认 IDLE）
 * @param[out] out_next_slot   可选输出 Sector 3 下一个可写空槽下标（0..256）
 * @param[out] out_bak_is_new  可选输出 1 表示唯一最新记录位于 Sector 4（上次主区回卷曾断电）
 * @return uint8_t             1 找到有效记录；0 空片尚无记录
 */
static uint8_t ReadLatestInternal(OtaMetaRecord_t *out_rec,
                                  uint32_t *out_next_slot,
                                  uint8_t *out_bak_is_new)
{
  OtaMetaRecord_t best = {0};
  OtaMetaRecord_t bak = {0};
  uint8_t found;
  uint8_t bak_newer = 0U;

  found = ScanPrimarySector(&best, out_next_slot);

  /* 检查 Sector 4 槽 0 回卷备份：若在 Sector 3 擦除期间断电，此处保存着更高 seq 的唯一最新记录 */
  memcpy(&bak, (const void *)OTA_FLASH_META_BAK_ADDR, sizeof(bak));
  if (OtaMeta_ValidateRecord(&bak) != 0U)
  {
    if ((found == 0U) || (bak.seq > best.seq))
    {
      best = bak;
      found = 1U;
      bak_newer = 1U;
    }
  }

  if (out_bak_is_new != NULL)
  {
    *out_bak_is_new = bak_newer;
  }

  if (out_rec != NULL)
  {
    if (found != 0U)
    {
      *out_rec = best;
    }
    else
    {
      memset(out_rec, 0, sizeof(OtaMetaRecord_t));
      out_rec->state = (uint8_t)OTA_STATE_IDLE;
    }
  }

  return found;
}

uint8_t BootMeta_ReadLatest(OtaMetaRecord_t *out_rec)
{
  if (out_rec == NULL)
  {
    return 0U;
  }
  return ReadLatestInternal(out_rec, NULL, NULL);
}

BootErr_t BootMeta_Append(OtaMetaRecord_t *rec)
{
  OtaMetaRecord_t latest = {0};
  uint32_t next_slot = 0UL;
  uint8_t bak_is_newer = 0U;
  uint8_t has_latest;

  if (rec == NULL)
  {
    return BOOT_ERR_PARAM;
  }

  has_latest = ReadLatestInternal(&latest, &next_slot, &bak_is_newer);

  /* 32 位单调序号远超 Flash 擦写寿命（2^32 次），若达上限则拒绝回绕防止旧值覆盖新值 */
  if ((has_latest != 0U) && (latest.seq == 0xFFFFFFFFUL))
  {
    return BOOT_ERR_IO;
  }
  rec->seq = (has_latest != 0U) ? (latest.seq + 1UL) : 1UL;
  OtaMeta_FinalizeRecord(rec);

  /* 常规快速路径：直接追加至 Sector 3 下一个全 0xFF 空槽（零擦除，耗时 < 1 ms） */
  if (next_slot < OTA_META_SLOTS_PRI)
  {
    uint32_t dst = OTA_FLASH_META_PRI_ADDR + (next_slot * OTA_META_RECORD_SIZE);
    return BootFlash_Program(dst, (const uint8_t *)rec, sizeof(OtaMetaRecord_t));
  }

  /* M1 防坑：仅当最新记录位于 Sector 3 时才先擦写 Sector 4 备份；若 Sector 4 已持有上次断电后的
     唯一最新副本（bak_is_newer == 1），严禁先擦除 Sector 4，直接擦写 Sector 3 槽 0 即可完成安全恢复 */
  if (bak_is_newer == 0U)
  {
    if (BootFlash_EraseSector(FLASH_SECTOR_4) != BOOT_OK)
    {
      return BOOT_ERR_IO;
    }
    if (BootFlash_Program(OTA_FLASH_META_BAK_ADDR, (const uint8_t *)rec, sizeof(OtaMetaRecord_t)) !=
        BOOT_OK)
    {
      return BOOT_ERR_IO;
    }
  }

  if (BootFlash_EraseSector(FLASH_SECTOR_3) != BOOT_OK)
  {
    return BOOT_ERR_IO;
  }
  return BootFlash_Program(OTA_FLASH_META_PRI_ADDR, (const uint8_t *)rec, sizeof(OtaMetaRecord_t));
}
