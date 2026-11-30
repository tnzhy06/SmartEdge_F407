/**
 * @file    bsp_flash.c
 * @brief   STM32F407 片内 Flash 安全擦写板级驱动实现（Sector 11 + OTA 元数据区 + Slot B）
 * @date    2026-11-30
 * @note    1. 每次编程完成后均显式调用 FLASH_FlushCaches() + DSB/ISB，规避 STM32F407 ART 128 B
 *             数据缓存命中陈旧 0xFF 导致 memcmp 误报失败的硬件暗坑；
 *          2. 通过原子忙守卫 s_flash_busy 防止 app_cfg 与 app_ota 并发操作 FLASH->CR 寄存器
 */

#include "bsp_flash.h"
#include "bsp_wdt.h"
#include "ota_format.h"
#include "stm32f4xx_hal.h"
#include <stddef.h>
#include <string.h>

/** @brief 片内 Flash 控制器重入互斥标志（0=空闲，1=擦写中） */
static volatile uint8_t s_flash_busy = 0U;

/**
 * @brief  尝试占用片内 Flash 擦写权限（禁止在中断上下文中调用）
 * @return AppErr_t APP_OK 占用成功；APP_ERR_PERM 中断上下文；APP_ERR_BUSY 正忙
 */
static AppErr_t AcquireFlashHw(void)
{
  if (__get_IPSR() != 0U)
  {
    return APP_ERR_PERM;
  }
  if (__atomic_exchange_n(&s_flash_busy, 1U, __ATOMIC_ACQUIRE) != 0U)
  {
    return APP_ERR_BUSY;
  }
  return APP_OK;
}

/**
 * @brief  释放片内 Flash 擦写权限
 */
static void ReleaseFlashHw(void)
{
  __atomic_store_n(&s_flash_busy, 0U, __ATOMIC_RELEASE);
}

/**
 * @brief  擦除单个指定物理扇区的内部公共实现（已通过调用方白名单校验）
 * @param[in] hal_sector HAL 扇区号
 * @return AppErr_t      APP_OK 成功；APP_ERR_IO 失败
 */
static AppErr_t EraseSingleSectorLocked(uint32_t hal_sector)
{
  FLASH_EraseInitTypeDef erase = {0};
  uint32_t sector_err = 0UL;
  HAL_StatusTypeDef hal_st;

  /* DR-01 防坑：擦除前先满血喂狗，拉满 4 s 硬件看门狗倒计时 */
  Bsp_WdtRefresh();

  if (HAL_FLASH_Unlock() != HAL_OK)
  {
    return APP_ERR_IO;
  }

  __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_EOP | FLASH_FLAG_OPERR | FLASH_FLAG_WRPERR |
                         FLASH_FLAG_PGAERR | FLASH_FLAG_PGPERR | FLASH_FLAG_PGSERR);

  erase.TypeErase = FLASH_TYPEERASE_SECTORS;
  erase.VoltageRange = FLASH_VOLTAGE_RANGE_3; /* 2.7~3.6 V 支持 32 位 Word 并行擦写 */
  erase.Sector = hal_sector;
  erase.NbSectors = 1UL;

  hal_st = HAL_FLASHEx_Erase(&erase, &sector_err);
  (void)HAL_FLASH_Lock();
  __DSB();
  __ISB();

  /* DR-01 防坑：擦除完成后立刻二次喂狗，为任务恢复调度留足时间裕量 */
  Bsp_WdtRefresh();

  if ((hal_st != HAL_OK) || (sector_err != 0xFFFFFFFFUL))
  {
    return APP_ERR_IO;
  }

  return APP_OK;
}

/**
 * @brief  校验目标地址与对齐后的写入区间是否严格落在单个允许的 OTA 写分区内
 * @param[in] dst_addr    目标地址（须 4 字节对齐）
 * @param[in] aligned_len 向上对齐至 4 字节后的编程总字节数
 * @return uint8_t        1 合法（Sector 3、Sector 4 或 Slot B 独立区间）；0 非法
 */
static uint8_t IsOtaWritableRange(uint32_t dst_addr, uint32_t aligned_len)
{
  if ((aligned_len == 0UL) || ((dst_addr & 0x3UL) != 0UL))
  {
    return 0U;
  }

  /* 白名单区间 1：OTA 主元数据区 Sector 3（0x0800_C000..0x0800_FFFF，禁止跨至 S4） */
  if ((dst_addr >= OTA_FLASH_META_PRI_ADDR) && (dst_addr < OTA_FLASH_META_BAK_ADDR))
  {
    return (aligned_len <= (OTA_FLASH_META_BAK_ADDR - dst_addr)) ? 1U : 0U;
  }

  /* 白名单区间 2：OTA 回卷备份区 Sector 4（0x0801_0000..0x0801_FFFF，禁止跨至 Slot A） */
  if ((dst_addr >= OTA_FLASH_META_BAK_ADDR) && (dst_addr < OTA_FLASH_SLOT_A_ADDR))
  {
    return (aligned_len <= (OTA_FLASH_SLOT_A_ADDR - dst_addr)) ? 1U : 0U;
  }

  /* 白名单区间 3：OTA 下载槽 Slot B Sector 8..10（0x0808_0000..0x080D_FFFF） */
  if ((dst_addr >= OTA_FLASH_SLOT_B_ADDR) && (dst_addr < OTA_FLASH_CFG_ADDR))
  {
    return (aligned_len <= (OTA_FLASH_CFG_ADDR - dst_addr)) ? 1U : 0U;
  }

  return 0U;
}

AppErr_t Bsp_FlashRead(uint32_t addr, void *buf, uint32_t len)
{
  if ((buf == NULL) || (len == 0U))
  {
    return APP_ERR_PARAM;
  }
  if ((addr < BSP_FLASH_BASE_ADDR) || (addr >= BSP_FLASH_END_ADDR) ||
      (len > (BSP_FLASH_END_ADDR - addr)))
  {
    return APP_ERR_PARAM;
  }

  memcpy(buf, (const void *)addr, len);
  return APP_OK;
}

AppErr_t Bsp_FlashEraseWriteSector11(const void *data, uint32_t len_bytes)
{
  FLASH_EraseInitTypeDef erase = {0};
  uint32_t sector_err = 0UL;
  const uint8_t *src = (const uint8_t *)data;
  HAL_StatusTypeDef hal_st;
  AppErr_t ret;

  if ((data == NULL) || (len_bytes == 0U) || (len_bytes > BSP_FLASH_SECTOR11_SIZE) ||
      ((len_bytes & 0x3UL) != 0UL))
  {
    return APP_ERR_PARAM;
  }

  ret = AcquireFlashHw();
  if (ret != APP_OK)
  {
    return ret;
  }

  /* DR-01 防坑：擦除 128 KB Sector 11 阻塞取指 1~2 s，擦除前先喂狗拉满 4 s 倒计时 */
  Bsp_WdtRefresh();

  if (HAL_FLASH_Unlock() != HAL_OK)
  {
    ReleaseFlashHw();
    return APP_ERR_IO;
  }

  /* 清除可能残留的历史错误标志，否则后续擦除/编程会被硬件拒绝 */
  __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_EOP | FLASH_FLAG_OPERR | FLASH_FLAG_WRPERR |
                         FLASH_FLAG_PGAERR | FLASH_FLAG_PGPERR | FLASH_FLAG_PGSERR);

  erase.TypeErase = FLASH_TYPEERASE_SECTORS;
  erase.VoltageRange = FLASH_VOLTAGE_RANGE_3; /* 2.7~3.6 V 供电支持 32-bit 并行度 */
  erase.Sector = FLASH_SECTOR_11;
  erase.NbSectors = 1UL;

  hal_st = HAL_FLASHEx_Erase(&erase, &sector_err);
  if ((hal_st != HAL_OK) || (sector_err != 0xFFFFFFFFUL))
  {
    ret = APP_ERR_IO;
  }

  if (ret == APP_OK)
  {
    for (uint32_t offset = 0UL; offset < len_bytes; offset += 4UL)
    {
      uint32_t word = 0UL;

      /* 使用 memcpy 装入 32 位字，避免调用方指针非 4 字节对齐引发未定义行为 */
      memcpy(&word, src + offset, sizeof(word));
      hal_st = HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD,
                                 BSP_FLASH_SECTOR11_ADDR + offset,
                                 (uint64_t)word);
      if (hal_st != HAL_OK)
      {
        ret = APP_ERR_IO;
        break;
      }
    }
  }

  (void)HAL_FLASH_Lock();

  /* 编程后显式刷新 ART 指令/数据缓存，防止 memcmp 回读命中陈旧缓存行 */
  FLASH_FlushCaches();
  __DSB();
  __ISB();

  /* DR-01 防坑：擦写与锁 Flash 完成后立即二次喂狗，为任务调度恢复留足余量 */
  Bsp_WdtRefresh();

  /* 写入结束后逐字节回读比对，确认 Flash 内容与源缓冲 100% 一致 */
  if (ret == APP_OK)
  {
    if (memcmp((const void *)BSP_FLASH_SECTOR11_ADDR, data, len_bytes) != 0)
    {
      ret = APP_ERR_IO;
    }
  }

  ReleaseFlashHw();
  return ret;
}

AppErr_t Bsp_FlashEraseMetaSector(uint32_t hal_sector)
{
  AppErr_t ret;

  if ((hal_sector != FLASH_SECTOR_3) && (hal_sector != FLASH_SECTOR_4))
  {
    return APP_ERR_PERM;
  }

  ret = AcquireFlashHw();
  if (ret != APP_OK)
  {
    return ret;
  }

  ret = EraseSingleSectorLocked(hal_sector);
  ReleaseFlashHw();
  return ret;
}

AppErr_t Bsp_FlashEraseSlotBSector(uint32_t hal_sector)
{
  AppErr_t ret;

  if ((hal_sector < FLASH_SECTOR_8) || (hal_sector > FLASH_SECTOR_10))
  {
    return APP_ERR_PERM;
  }

  ret = AcquireFlashHw();
  if (ret != APP_OK)
  {
    return ret;
  }

  ret = EraseSingleSectorLocked(hal_sector);
  ReleaseFlashHw();
  return ret;
}

AppErr_t Bsp_FlashProgramOtaRegion(uint32_t dst_addr, const uint8_t *data, uint32_t len)
{
  AppErr_t ret;
  uint32_t aligned_len;

  if ((data == NULL) || (len == 0UL) || (len > OTA_FLASH_SLOT_SIZE))
  {
    return APP_ERR_PARAM;
  }

  aligned_len = (len + 3UL) & ~3UL;
  if (IsOtaWritableRange(dst_addr, aligned_len) == 0U)
  {
    return APP_ERR_PERM;
  }

  ret = AcquireFlashHw();
  if (ret != APP_OK)
  {
    return ret;
  }

  if (len >= 1024UL)
  {
    Bsp_WdtRefresh();
  }

  if (HAL_FLASH_Unlock() != HAL_OK)
  {
    ReleaseFlashHw();
    return APP_ERR_IO;
  }

  __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_EOP | FLASH_FLAG_OPERR | FLASH_FLAG_WRPERR |
                         FLASH_FLAG_PGAERR | FLASH_FLAG_PGPERR | FLASH_FLAG_PGSERR);

  for (uint32_t off = 0UL; off < len; off += 4UL)
  {
    uint32_t word = 0xFFFFFFFFUL;
    uint32_t remain = len - off;
    uint32_t copy_n = (remain >= 4UL) ? 4UL : remain;

    /* 每编程 1 KB 刷新一次看门狗，兜底防止任意大块编程在最坏 Flash 时序下触发 IWDG 复位 */
    if ((off > 0UL) && ((off & 0x3FFUL) == 0UL))
    {
      Bsp_WdtRefresh();
    }

    memcpy(&word, data + off, copy_n);
    if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, dst_addr + off, (uint64_t)word) != HAL_OK)
    {
      ret = APP_ERR_IO;
      break;
    }
  }

  (void)HAL_FLASH_Lock();

  /* 刷新 ART 指令/数据缓存，确保紧随其后的 memcmp 及后续 SHA-256 读到真实新写入字节 */
  FLASH_FlushCaches();
  __DSB();
  __ISB();

  if (len >= 1024UL)
  {
    Bsp_WdtRefresh();
  }

  if (ret == APP_OK)
  {
    if (memcmp((const void *)dst_addr, data, len) != 0)
    {
      ret = APP_ERR_IO;
    }
  }

  ReleaseFlashHw();
  return ret;
}
