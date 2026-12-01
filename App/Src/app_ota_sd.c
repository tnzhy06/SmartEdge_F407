/**
 * @file    app_ota_sd.c
 * @brief   TF 卡离线 OTA 升级实现（0:/ota/app.bin 两趟安全校验 + 改名 0:/ota/app.bak + 异步重启）
 * @date    2026-11-30
 * @note    1. 第一趟先从 TF 卡完整校验 512 B 镜像头、Cortex-M4 向量表、CRC32 与 SHA-256，不合法绝不擦写 Slot B；
 *          2. 第二趟按 1 KB 写入 Slot B 并复核整包 SHA-256，确认可成功改名为 0:/ota/app.bak 后才写 PENDING_INSTALL，
 *             彻底杜绝改名失败引发开机循环刷机；
 *          3. 提交后调用 AppOta_ScheduleReboot(0U) 由 defaultTask 延迟 200 ms 执行安全停机与卸载，避免 LogTask 自死锁
 */

#include "app_ota_sd.h"
#include "app_logger.h"
#include "app_ota.h"
#include "bsp_sdcard.h"
#include "bsp_uart_cli.h"
#include "ff.h"
#include "ota_crc.h"
#include "ota_format.h"
#include "ota_sha256.h"
#include <stddef.h>
#include <string.h>

/** @brief TF 卡流式读取块大小（1 KB，4 字节对齐走 SDIO DMA 快路径且严格 <= APP_OTA_WRITE_CHUNK_MAX） */
#define OTA_SD_CHUNK_SIZE (1024UL)

/** @brief 静态 FatFs 文件句柄与 DMA 安全主 RAM 缓冲（严禁放入 CCMRAM 或 3 KB LogTask 栈） */
static FIL s_ota_fil;
static uint8_t s_sd_buf[OTA_SD_CHUNK_SIZE] __attribute__((aligned(4)));

/** @brief 跨任务手动升级触发请求（0=无，1=常规，2=强制；由 CliTask 写，LogTask 消费） */
static volatile uint8_t s_sd_ota_req = 0U;

/**
 * @brief  从已打开的 TF 卡文件流式校验载荷 CRC32 与 SHA-256（含已读出的前 512 B 载荷）
 * @param[in]  first_payload 指向首 1024 B 缓冲中后 512 B 载荷（紧随 512 B 镜像头之后）
 * @param[in]  first_len     首块已读载荷字节数（512 B）
 * @param[in]  total_payload 头部声明的载荷总字节数
 * @param[in]  expect_crc32  头部声明的 IEEE CRC32
 * @param[in]  expect_sha256 头部声明的 32 B SHA-256 摘要
 * @return uint8_t           1 文件完整且摘要 100% 匹配；0 读取中断或校验不通过
 */
static uint8_t VerifySdPayloadStream(const uint8_t *first_payload, uint32_t first_len,
                                     uint32_t total_payload, uint32_t expect_crc32,
                                     const uint8_t expect_sha256[OTA_SHA256_DIGEST_SIZE])
{
  OtaSha256Ctx_t sha_ctx;
  uint32_t crc;
  uint32_t hashed = 0UL;
  uint8_t calc_sha[OTA_SHA256_DIGEST_SIZE];

  crc = OtaCrc32_Init();
  OtaSha256_Init(&sha_ctx);

  crc = OtaCrc32_Update(crc, first_payload, (size_t)first_len);
  OtaSha256_Update(&sha_ctx, first_payload, (size_t)first_len);
  hashed += first_len;

  while (hashed < total_payload)
  {
    UINT br = 0U;
    uint32_t remain = total_payload - hashed;
    uint32_t to_read = (remain > OTA_SD_CHUNK_SIZE) ? OTA_SD_CHUNK_SIZE : remain;
    FRESULT fr;

    if ((Bsp_SdIsInserted() == 0U) || (AppOta_IsShuttingDown() != 0U))
    {
      return 0U;
    }

    fr = f_read(&s_ota_fil, s_sd_buf, (UINT)to_read, &br);
    if ((fr != FR_OK) || (br != (UINT)to_read))
    {
      return 0U;
    }

    crc = OtaCrc32_Update(crc, s_sd_buf, (size_t)br);
    OtaSha256_Update(&sha_ctx, s_sd_buf, (size_t)br);
    hashed += (uint32_t)br;
  }

  crc = OtaCrc32_Final(crc);
  if (crc != expect_crc32)
  {
    return 0U;
  }

  OtaSha256_Final(&sha_ctx, calc_sha);
  return (memcmp(calc_sha, expect_sha256, OTA_SHA256_DIGEST_SIZE) == 0) ? 1U : 0U;
}

/**
 * @brief  将已通过完整性验证的 0:/ota/app.bin 从头按 1 KB 流式写入 Slot B
 * @param[in] file_size .ota 文件总字节数（含 512 B 镜像头）
 * @return AppErr_t     APP_OK 写入成功；APP_ERR_IO 定位/读取/拔卡或 Flash 写入失败
 */
static AppErr_t ProgramSdFileToSlotB(uint32_t file_size)
{
  uint32_t offset = 0UL;
  FRESULT fr;

  fr = f_lseek(&s_ota_fil, 0UL);
  if (fr != FR_OK)
  {
    return APP_ERR_IO;
  }

  while (offset < file_size)
  {
    UINT br = 0U;
    uint32_t remain = file_size - offset;
    uint32_t to_read = (remain > OTA_SD_CHUNK_SIZE) ? OTA_SD_CHUNK_SIZE : remain;
    AppErr_t err;

    if ((Bsp_SdIsInserted() == 0U) || (AppOta_IsShuttingDown() != 0U))
    {
      return APP_ERR_IO;
    }

    fr = f_read(&s_ota_fil, s_sd_buf, (UINT)to_read, &br);
    if ((fr != FR_OK) || (br != (UINT)to_read))
    {
      return APP_ERR_IO;
    }

    err = AppOta_SessionWrite(OTA_OWNER_SD, offset, s_sd_buf, (uint32_t)br);
    if (err != APP_OK)
    {
      return err;
    }
    offset += (uint32_t)br;
  }

  return APP_OK;
}

AppErr_t AppOtaSd_RequestCheck(uint8_t force)
{
  if ((AppOta_IsOtaBuild() == 0U) || (Bsp_SdIsMounted() == 0U))
  {
    return APP_ERR_NOT_RDY;
  }
  if ((AppOta_GetActiveOwner() != OTA_OWNER_NONE) ||
      (AppOta_IsShuttingDown() != 0U) ||
      (AppOta_GetModbusStatusWord() == OTA_MODBUS_ST_REBOOTING))
  {
    return APP_ERR_BUSY;
  }

  __atomic_store_n(&s_sd_ota_req, (force != 0U) ? 2U : 1U, __ATOMIC_RELEASE);
  return APP_OK;
}

uint8_t AppOtaSd_ConsumeRequest(void)
{
  return __atomic_exchange_n(&s_sd_ota_req, 0U, __ATOMIC_ACQ_REL);
}

void AppOtaSd_ClearRequest(void)
{
  __atomic_store_n(&s_sd_ota_req, 0U, __ATOMIC_RELEASE);
}

AppErr_t AppOtaSd_CheckAndApply(uint8_t verbose, uint8_t force)
{
  FRESULT fr;
  UINT br = 0U;
  uint32_t file_size;
  uint32_t img_size;
  uint32_t exp_crc;
  uint32_t msp;
  uint32_t reset_fn;
  uint8_t fw_maj;
  uint8_t fw_min;
  uint8_t fw_pat;
  uint8_t exp_sha[OTA_SHA256_DIGEST_SIZE];
  const OtaImageHeader_t *hdr;
  AppErr_t err;

  if ((AppOta_IsOtaBuild() == 0U) || (Bsp_SdIsMounted() == 0U) ||
      (Bsp_SdIsInserted() == 0U) || (AppOta_IsShuttingDown() != 0U))
  {
    return APP_ERR_NOT_RDY;
  }

  fr = f_open(&s_ota_fil, OTA_SD_FILE_PATH, FA_READ);
  if ((fr == FR_NO_FILE) || (fr == FR_NO_PATH))
  {
    if (verbose != 0U)
    {
      Bsp_CliPrintf("[OTA-SD] No upgrade package at %s.\r\n", OTA_SD_FILE_PATH);
    }
    return APP_ERR_NOT_RDY;
  }
  if (fr != FR_OK)
  {
    Bsp_CliPrintf("[OTA-SD] WARN: Failed to open %s (FR=%u).\r\n",
                  OTA_SD_FILE_PATH, (unsigned int)fr);
    return APP_ERR_IO;
  }

  file_size = (uint32_t)f_size(&s_ota_fil);
  if ((file_size < (OTA_IMG_HEADER_SIZE + OTA_PAYLOAD_MIN_SIZE)) ||
      (file_size > OTA_FLASH_SLOT_SIZE))
  {
    (void)f_close(&s_ota_fil);
    Bsp_CliPrintf("[OTA-SD] ERR: Invalid %s size (%lu B).\r\n",
                  OTA_SD_FILE_PATH, (unsigned long)file_size);
    return APP_ERR_IO;
  }

  /* 先读前 1024 B：同时校验 512 B 镜像头与紧随其后的 App Cortex-M4 向量表 */
  fr = f_read(&s_ota_fil, s_sd_buf, (UINT)OTA_SD_CHUNK_SIZE, &br);
  if ((fr != FR_OK) || (br != (UINT)OTA_SD_CHUNK_SIZE))
  {
    (void)f_close(&s_ota_fil);
    Bsp_CliPrintf("[OTA-SD] ERR: Failed to read header from %s (FR=%u).\r\n",
                  OTA_SD_FILE_PATH, (unsigned int)fr);
    return APP_ERR_IO;
  }

  hdr = (const OtaImageHeader_t *)s_sd_buf;
  if ((OtaFormat_ValidateHeader(hdr) == 0U) ||
      ((OTA_IMG_HEADER_SIZE + hdr->image_size) != file_size))
  {
    (void)f_close(&s_ota_fil);
    Bsp_CliPrintf("[OTA-SD] ERR: Invalid OTA image header in %s.\r\n", OTA_SD_FILE_PATH);
    return APP_ERR_IO;
  }

  memcpy(&msp, s_sd_buf + OTA_IMG_HEADER_SIZE, sizeof(msp));
  memcpy(&reset_fn, s_sd_buf + OTA_IMG_HEADER_SIZE + 4U, sizeof(reset_fn));
  if ((OtaFormat_ValidateVectorTable(msp, reset_fn) == 0U) ||
      (reset_fn >= (OTA_FLASH_SLOT_A_VTOR + hdr->image_size)))
  {
    (void)f_close(&s_ota_fil);
    Bsp_CliPrintf("[OTA-SD] ERR: Invalid App vector table in %s.\r\n", OTA_SD_FILE_PATH);
    return APP_ERR_IO;
  }

  fw_maj = hdr->fw_major;
  fw_min = hdr->fw_minor;
  fw_pat = hdr->fw_patch;
  img_size = hdr->image_size;
  exp_crc = hdr->image_crc32;
  memcpy(exp_sha, hdr->image_sha256, sizeof(exp_sha));

  /* 非强制模式下比对运行中 Slot A 镜像摘要，完全一致时直接跳过防止重复刷机 */
  if (force == 0U)
  {
    const OtaImageHeader_t *hdr_a = (const OtaImageHeader_t *)OTA_FLASH_SLOT_A_ADDR;
    if ((OtaFormat_ValidateHeader(hdr_a) != 0U) &&
        (memcmp(hdr_a->image_sha256, exp_sha, sizeof(exp_sha)) == 0))
    {
      (void)f_close(&s_ota_fil);
      Bsp_CliPrintf("[OTA-SD] %s (v%u.%u.%u) matches running Slot A, skipped.\r\n",
                    OTA_SD_FILE_PATH, (unsigned int)fw_maj, (unsigned int)fw_min,
                    (unsigned int)fw_pat);
      return APP_OK;
    }
  }

  Bsp_CliPrintf("[OTA-SD] Found %s: v%u.%u.%u (%lu B), verifying SHA-256...\r\n",
                OTA_SD_FILE_PATH, (unsigned int)fw_maj, (unsigned int)fw_min,
                (unsigned int)fw_pat, (unsigned long)file_size);

  /* 第一趟整包流式校验：TF 卡文件损坏时直接拦截，绝不无谓擦除磨损 Slot B */
  if (VerifySdPayloadStream(s_sd_buf + OTA_IMG_HEADER_SIZE,
                            OTA_SD_CHUNK_SIZE - OTA_IMG_HEADER_SIZE,
                            img_size, exp_crc, exp_sha) == 0U)
  {
    (void)f_close(&s_ota_fil);
    Bsp_CliPrintf("[OTA-SD] ERR: CRC32 / SHA-256 verification failed on TF card!\r\n");
    return APP_ERR_IO;
  }

  /* 申请 OTA_OWNER_SD 独占锁（与以太网 OTA 互斥），再执行第二趟写入 Slot B */
  err = AppOta_SessionBegin(OTA_OWNER_SD, file_size);
  if (err != APP_OK)
  {
    (void)f_close(&s_ota_fil);
    Bsp_CliPrintf("[OTA-SD] WARN: Cannot start SD OTA session (err=%d, owner=%s).\r\n",
                  (int)err, AppOta_OwnerStr(AppOta_GetActiveOwner()));
    return err;
  }

  Bsp_CliPrintf("[OTA-SD] Verified OK, programming Slot B...\r\n");
  err = ProgramSdFileToSlotB(file_size);
  /* 无论成败必须先关闭 s_ota_fil，否则 _FS_LOCK=2 下 f_rename 会报 FR_LOCKED */
  (void)f_close(&s_ota_fil);

  if (err != APP_OK)
  {
    AppOta_SessionAbort(OTA_OWNER_SD);
    Bsp_CliPrintf("[OTA-SD] ERR: Failed to program Slot B (err=%d).\r\n", (int)err);
    return err;
  }

  /* 写入后复核 Slot B 全量摘要，确认片内写入无误再将 TF 源文件改名归档 */
  if (AppOta_VerifySlot(OTA_FLASH_SLOT_B_ADDR, NULL) == 0U)
  {
    AppOta_SessionAbort(OTA_OWNER_SD);
    Bsp_CliPrintf("[OTA-SD] ERR: Slot B readback SHA-256 check failed!\r\n");
    return APP_ERR_IO;
  }

  /* 先删除旧归档并将 app.bin 改名为 8.3 短文件名 app.bak，改名失败绝不提交 PENDING_INSTALL */
  (void)f_unlink(OTA_SD_APPLIED_PATH);
  fr = f_rename(OTA_SD_FILE_PATH, OTA_SD_APPLIED_PATH);
  if (fr != FR_OK)
  {
    AppOta_SessionAbort(OTA_OWNER_SD);
    Bsp_CliPrintf("[OTA-SD] ERR: Rename %s -> %s failed (FR=%u), aborted!\r\n",
                  OTA_SD_FILE_PATH, OTA_SD_APPLIED_PATH, (unsigned int)fr);
    return APP_ERR_IO;
  }

  /* 原子提交 PENDING_INSTALL 并交由 defaultTask 延迟 200 ms 执行安全停机/卸载（防 LogTask 自死锁） */
  err = AppOta_SessionCommit(OTA_OWNER_SD, OTA_SRC_SD);
  if (err != APP_OK)
  {
    return err;
  }

  AppLog_PostEvent(LOG_EVT_OTA, "OTA_SD_READY");
  err = AppOta_ScheduleReboot(0U);
  if (err == APP_OK)
  {
    Bsp_CliPrintf("[OTA-SD] Archived to %s, rebooting in 200 ms to install v%u.%u.%u...\r\n",
                  OTA_SD_APPLIED_PATH, (unsigned int)fw_maj, (unsigned int)fw_min,
                  (unsigned int)fw_pat);
  }
  else
  {
    Bsp_CliPrintf("[OTA-SD] WARN: Committed PENDING_INSTALL but reboot schedule busy (%d).\r\n",
                  (int)err);
  }
  return err;
}
