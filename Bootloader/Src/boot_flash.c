/**
 * @file    boot_flash.c
 * @brief   Bootloader 专用片内 Flash 安全擦写、镜像校验与 Slot B -> Slot A 搬运实现
 * @date    2026-11-30
 * @note    1. 严格地址白名单：仅允许操作 Sector 3..10（0x0800_C000..0x080D_FFFF），
 *             绝不允许擦写 Bootloader（Sector 0..2）或系统配置区（Sector 11）；
 *          2. 写 IWDG->KR = 0xAAAA 仅在看门狗已启封时喂狗，不会主动启动看门狗
 */

#include "boot_flash.h"
#include "ota_crc.h"
#include "ota_sha256.h"
#include "stm32f4xx_hal.h"
#include <stddef.h>
#include <string.h>

/** @brief 128 KB 扇区尺寸（Slot A/B 每槽含 3 个 128 KB 扇区） */
#define BOOT_FLASH_128K_SIZE (128UL * 1024UL)

/** @brief 搬运过程中单次编程与喂狗的分片步长（字节，必须为 4 的倍数） */
#define BOOT_COPY_CHUNK_SIZE (1024UL)

/** @brief 写 IWDG 键值 0xAAAA（硬件仅在 IWDG 已启动时重装计数器，未启动时无副作用） */
static void RefreshIwdgIfRunning(void)
{
  IWDG->KR = 0x0000AAAAUL;
}

/** @brief 校验目标 Flash 写入范围是否严格位于允许的 Sector 3..10 白名单内 */
static uint8_t IsWritableAddrRange(uint32_t addr, uint32_t len)
{
  if ((len == 0UL) || ((addr & 0x3UL) != 0UL))
  {
    return 0U;
  }
  if ((addr < OTA_FLASH_META_PRI_ADDR) || (addr >= OTA_FLASH_CFG_ADDR))
  {
    return 0U;
  }
  if (len > (OTA_FLASH_CFG_ADDR - addr))
  {
    return 0U;
  }
  return 1U;
}

BootErr_t BootFlash_EraseSector(uint32_t hal_sector)
{
  FLASH_EraseInitTypeDef erase = {0};
  uint32_t sector_err = 0UL;
  HAL_StatusTypeDef st;

  /* 严守扇区白名单：仅允许擦除 Sector 3..10，物理隔离 Bootloader(0..2) 与配置区(11) */
  if ((hal_sector < FLASH_SECTOR_3) || (hal_sector > FLASH_SECTOR_10))
  {
    return BOOT_ERR_PERM;
  }

  RefreshIwdgIfRunning();

  if (HAL_FLASH_Unlock() != HAL_OK)
  {
    return BOOT_ERR_IO;
  }

  __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_EOP | FLASH_FLAG_OPERR | FLASH_FLAG_WRPERR |
                         FLASH_FLAG_PGAERR | FLASH_FLAG_PGPERR | FLASH_FLAG_PGSERR);

  erase.TypeErase = FLASH_TYPEERASE_SECTORS;
  erase.VoltageRange = FLASH_VOLTAGE_RANGE_3; /* 2.7~3.6 V 支持 32 位 Word 并行擦写 */
  erase.Sector = hal_sector;
  erase.NbSectors = 1UL;

  st = HAL_FLASHEx_Erase(&erase, &sector_err);
  (void)HAL_FLASH_Lock();

  RefreshIwdgIfRunning();

  if ((st != HAL_OK) || (sector_err != 0xFFFFFFFFUL))
  {
    return BOOT_ERR_IO;
  }

  return BOOT_OK;
}

BootErr_t BootFlash_Program(uint32_t dst_addr, const uint8_t *data, uint32_t len)
{
  BootErr_t ret = BOOT_OK;
  uint32_t aligned_end;

  if ((data == NULL) || (len == 0UL))
  {
    return BOOT_ERR_PARAM;
  }
  if (IsWritableAddrRange(dst_addr, len) == 0U)
  {
    return BOOT_ERR_PERM;
  }

  /* 若末字节非 4 字节对齐，向上取整后的末 Word 也不得越过 Sector 10 上界 */
  aligned_end = (len + 3UL) & ~3UL;
  if (aligned_end > (OTA_FLASH_CFG_ADDR - dst_addr))
  {
    return BOOT_ERR_PERM;
  }

  if (HAL_FLASH_Unlock() != HAL_OK)
  {
    return BOOT_ERR_IO;
  }

  __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_EOP | FLASH_FLAG_OPERR | FLASH_FLAG_WRPERR |
                         FLASH_FLAG_PGAERR | FLASH_FLAG_PGPERR | FLASH_FLAG_PGSERR);

  for (uint32_t off = 0UL; off < len; off += 4UL)
  {
    uint32_t word = 0xFFFFFFFFUL;
    uint32_t remain = len - off;
    uint32_t copy_n = (remain >= 4UL) ? 4UL : remain;

    /* 尾字不足 4 字节时高位保持 0xFF，既免越界读又不污染未编程比特 */
    memcpy(&word, data + off, copy_n);

    if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, dst_addr + off, (uint64_t)word) != HAL_OK)
    {
      ret = BOOT_ERR_IO;
      break;
    }
  }

  (void)HAL_FLASH_Lock();

  /* B2 防坑：STM32F407 HAL_FLASH_Program 不刷新 ART 缓存，写后必须显式刷指令/数据缓存防 memcmp 命中旧 0xFF */
  FLASH_FlushCaches();
  __DSB();
  __ISB();

  if (ret == BOOT_OK)
  {
    if (memcmp((const void *)dst_addr, data, len) != 0)
    {
      ret = BOOT_ERR_IO;
    }
  }

  return ret;
}

BootErr_t BootFlash_EnsureSlotBErased(uint32_t offset, uint32_t len, uint8_t *erased_mask)
{
  static const uint32_t s_slotb_sectors[3] = {
    FLASH_SECTOR_8,
    FLASH_SECTOR_9,
    FLASH_SECTOR_10,
  };
  uint32_t first_idx;
  uint32_t last_idx;

  if (erased_mask == NULL)
  {
    return BOOT_ERR_PARAM;
  }
  if (len == 0UL)
  {
    return BOOT_OK;
  }
  if ((offset >= OTA_FLASH_SLOT_SIZE) || (len > (OTA_FLASH_SLOT_SIZE - offset)))
  {
    return BOOT_ERR_PARAM;
  }

  first_idx = offset / BOOT_FLASH_128K_SIZE;
  last_idx = (offset + len - 1UL) / BOOT_FLASH_128K_SIZE;

  for (uint32_t idx = first_idx; idx <= last_idx; idx++)
  {
    uint8_t bit = (uint8_t)(1U << idx);
    if ((*erased_mask & bit) == 0U)
    {
      BootErr_t err = BootFlash_EraseSector(s_slotb_sectors[idx]);
      if (err != BOOT_OK)
      {
        return err;
      }
      *erased_mask |= bit;
    }
  }

  return BOOT_OK;
}

BootErr_t BootFlash_VerifySlot(uint32_t slot_addr, OtaImageHeader_t *out_hdr, uint8_t *out_err)
{
  const OtaImageHeader_t *hdr;
  const uint8_t *payload;
  uint32_t msp;
  uint32_t reset_fn;
  uint32_t calc_crc;
  uint8_t calc_sha[OTA_SHA256_DIGEST_SIZE];

  if (out_err != NULL)
  {
    *out_err = (uint8_t)OTA_BERR_NONE;
  }

  if ((slot_addr != OTA_FLASH_SLOT_A_ADDR) && (slot_addr != OTA_FLASH_SLOT_B_ADDR))
  {
    return BOOT_ERR_PARAM;
  }

  hdr = (const OtaImageHeader_t *)slot_addr;
  if (OtaFormat_ValidateHeader(hdr) == 0U)
  {
    if (out_err != NULL)
    {
      *out_err = (uint8_t)OTA_BERR_BAD_HDR;
    }
    return BOOT_ERR_IO;
  }

  /* 核查紧随 512 B 镜像头后的 App 向量表首两字（MSP 与 Reset_Handler）及载荷末界是否合法 */
  payload = (const uint8_t *)(slot_addr + OTA_IMG_HEADER_SIZE);
  memcpy(&msp, payload, sizeof(msp));
  memcpy(&reset_fn, payload + 4U, sizeof(reset_fn));
  if ((OtaFormat_ValidateVectorTable(msp, reset_fn) == 0U) ||
      (reset_fn >= (OTA_FLASH_SLOT_A_VTOR + hdr->image_size)))
  {
    if (out_err != NULL)
    {
      *out_err = (uint8_t)OTA_BERR_BAD_HDR;
    }
    return BOOT_ERR_IO;
  }

  /* 计算载荷 IEEE CRC32 与 SHA-256 并与镜像头字段逐字节比对 */
  calc_crc = OtaCrc32_Calc(payload, (size_t)hdr->image_size);
  if (calc_crc != hdr->image_crc32)
  {
    if (out_err != NULL)
    {
      *out_err = (uint8_t)OTA_BERR_BAD_SHA;
    }
    return BOOT_ERR_IO;
  }

  OtaSha256_Calc(payload, (size_t)hdr->image_size, calc_sha);
  if (memcmp(calc_sha, hdr->image_sha256, OTA_SHA256_DIGEST_SIZE) != 0)
  {
    if (out_err != NULL)
    {
      *out_err = (uint8_t)OTA_BERR_BAD_SHA;
    }
    return BOOT_ERR_IO;
  }

  if (out_hdr != NULL)
  {
    memcpy(out_hdr, hdr, sizeof(OtaImageHeader_t));
  }

  return BOOT_OK;
}

BootErr_t BootFlash_InstallSlotBToSlotA(const uint8_t *expected_sha,
                                        OtaImageHeader_t *out_hdr,
                                        uint8_t *out_err)
{
  static const uint32_t s_slota_sectors[3] = {
    FLASH_SECTOR_5,
    FLASH_SECTOR_6,
    FLASH_SECTOR_7,
  };
  OtaImageHeader_t hdr;
  uint8_t vfy_err = (uint8_t)OTA_BERR_NONE;
  uint32_t total_len;
  uint32_t sectors_needed;

  if (out_err != NULL)
  {
    *out_err = (uint8_t)OTA_BERR_NONE;
  }

  /* 1. 擦除 Slot A 前必须先完整校验 Slot B，防止坏包破坏现有可运行固件 */
  if (BootFlash_VerifySlot(OTA_FLASH_SLOT_B_ADDR, &hdr, &vfy_err) != BOOT_OK)
  {
    if (out_err != NULL)
    {
      *out_err = vfy_err;
    }
    return BOOT_ERR_IO;
  }

  if ((expected_sha != NULL) &&
      (memcmp(hdr.image_sha256, expected_sha, OTA_SHA256_DIGEST_SIZE) != 0))
  {
    if (out_err != NULL)
    {
      *out_err = (uint8_t)OTA_BERR_BAD_SHA;
    }
    return BOOT_ERR_IO;
  }

  total_len = OTA_IMG_HEADER_SIZE + hdr.image_size;
  sectors_needed = (total_len + BOOT_FLASH_128K_SIZE - 1UL) / BOOT_FLASH_128K_SIZE;
  if (sectors_needed > 3UL)
  {
    sectors_needed = 3UL;
  }

  /* 2. 按镜像实际大小逐个擦除 Slot A 对应扇区（Sector 5..7） */
  for (uint32_t i = 0UL; i < sectors_needed; i++)
  {
    if (BootFlash_EraseSector(s_slota_sectors[i]) != BOOT_OK)
    {
      if (out_err != NULL)
      {
        *out_err = (uint8_t)OTA_BERR_ERASE_FAIL;
      }
      return BOOT_ERR_IO;
    }
  }

  /* 3. 分片从 Slot B 拷贝 512 B 头 + 载荷至 Slot A（每 1 KB 刷新一次看门狗） */
  for (uint32_t off = 0UL; off < total_len; off += BOOT_COPY_CHUNK_SIZE)
  {
    uint32_t remain = total_len - off;
    uint32_t chunk = (remain > BOOT_COPY_CHUNK_SIZE) ? BOOT_COPY_CHUNK_SIZE : remain;

    RefreshIwdgIfRunning();
    if (BootFlash_Program(OTA_FLASH_SLOT_A_ADDR + off,
                          (const uint8_t *)(OTA_FLASH_SLOT_B_ADDR + off), chunk) != BOOT_OK)
    {
      if (out_err != NULL)
      {
        *out_err = (uint8_t)OTA_BERR_PROG_FAIL;
      }
      return BOOT_ERR_IO;
    }
  }

  /* 4. 搬运结束后逐字节比对并重算 Slot A SHA-256，双重确认无写入位翻转 */
  if ((memcmp((const void *)OTA_FLASH_SLOT_A_ADDR, (const void *)OTA_FLASH_SLOT_B_ADDR,
              (size_t)total_len) != 0) ||
      (BootFlash_VerifySlot(OTA_FLASH_SLOT_A_ADDR, out_hdr, &vfy_err) != BOOT_OK))
  {
    if (out_err != NULL)
    {
      *out_err = (uint8_t)OTA_BERR_VERIFY_FAIL;
    }
    return BOOT_ERR_IO;
  }

  return BOOT_OK;
}
