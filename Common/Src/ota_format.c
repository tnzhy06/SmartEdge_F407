/**
 * @file    ota_format.c
 * @brief   OTA 镜像头校验、向量表合法性核查与元数据记录签名/解析公共实现
 * @date    2026-11-30
 * @note    纯 C11 无硬件依赖，供 Bootloader 与主工程 App 共享同一套校验真源
 */

#include "ota_format.h"
#include "ota_meta.h"
#include "ota_crc.h"
#include <stddef.h>

uint8_t OtaFormat_ValidateHeader(const OtaImageHeader_t *hdr)
{
  uint32_t calc_crc;

  if (hdr == NULL)
  {
    return 0U;
  }
  if (hdr->magic != OTA_IMG_MAGIC)
  {
    return 0U;
  }
  if ((hdr->header_ver != OTA_IMG_HEADER_VER) || (hdr->header_size != OTA_IMG_HEADER_SIZE))
  {
    return 0U;
  }
  if (hdr->hw_id != OTA_HW_ID_F407)
  {
    return 0U;
  }
  if ((hdr->image_size < OTA_PAYLOAD_MIN_SIZE) || (hdr->image_size > OTA_PAYLOAD_MAX_SIZE))
  {
    return 0U;
  }
  if ((hdr->load_addr != OTA_FLASH_SLOT_A_ADDR) || (hdr->vtor_addr != OTA_FLASH_SLOT_A_VTOR))
  {
    return 0U;
  }

  /* 头部前 252 字节受 IEEE CRC32 保护，防止头字段损坏或半写入 */
  calc_crc = OtaCrc32_Calc((const uint8_t *)hdr, offsetof(OtaImageHeader_t, header_crc32));
  if (calc_crc != hdr->header_crc32)
  {
    return 0U;
  }

  return 1U;
}

uint8_t OtaFormat_ValidateVectorTable(uint32_t msp, uint32_t reset_handler)
{
  uint32_t slot_a_end = OTA_FLASH_SLOT_A_ADDR + OTA_FLASH_SLOT_SIZE;

  /* 1. 初始主栈顶 MSP 必须落在 128 KB 主 SRAM 内且按 4 字节对齐（不可指向 CCMRAM 或越界） */
  if ((msp < (OTA_SRAM_BASE_ADDR + 0x400UL)) || (msp > OTA_SRAM_END_ADDR) || ((msp & 0x3UL) != 0UL))
  {
    return 0U;
  }

  /* 2. Cortex-M4 复位向量必须为 Thumb 奇数地址（bit0 == 1），且落在 Slot A 载荷有效范围内 */
  if ((reset_handler & 0x1UL) == 0UL)
  {
    return 0U;
  }
  if ((reset_handler < OTA_FLASH_SLOT_A_VTOR) || (reset_handler >= slot_a_end))
  {
    return 0U;
  }

  return 1U;
}

void OtaMeta_FinalizeRecord(OtaMetaRecord_t *rec)
{
  if (rec == NULL)
  {
    return;
  }

  rec->magic = OTA_META_MAGIC;
  rec->crc32 = OtaCrc32_Calc((const uint8_t *)rec, offsetof(OtaMetaRecord_t, crc32));
}

uint8_t OtaMeta_ValidateRecord(const OtaMetaRecord_t *rec)
{
  uint32_t calc_crc;

  if (rec == NULL)
  {
    return 0U;
  }
  if ((rec->magic != OTA_META_MAGIC) || (rec->seq == 0UL))
  {
    return 0U;
  }
  if (rec->state > (uint8_t)OTA_STATE_RECOVERY)
  {
    return 0U;
  }
  if (rec->last_source > (uint8_t)OTA_SRC_YMODEM)
  {
    return 0U;
  }

  calc_crc = OtaCrc32_Calc((const uint8_t *)rec, offsetof(OtaMetaRecord_t, crc32));
  return (calc_crc == rec->crc32) ? 1U : 0U;
}

const char *OtaMeta_StateStr(uint8_t state)
{
  switch ((OtaMetaState_t)state)
  {
    case OTA_STATE_IDLE:
      return "IDLE";
    case OTA_STATE_PENDING_INSTALL:
      return "PENDING_INSTALL";
    case OTA_STATE_TRIAL_BOOT:
      return "TRIAL_BOOT";
    case OTA_STATE_CONFIRMED:
      return "CONFIRMED";
    case OTA_STATE_RECOVERY:
      return "RECOVERY";
    default:
      return "UNKNOWN";
  }
}

const char *OtaMeta_SourceStr(uint8_t src)
{
  switch ((OtaSource_t)src)
  {
    case OTA_SRC_NONE:
      return "NONE";
    case OTA_SRC_ETH:
      return "ETH";
    case OTA_SRC_SD:
      return "SD";
    case OTA_SRC_YMODEM:
      return "YMODEM";
    default:
      return "UNKNOWN";
  }
}

const char *OtaMeta_ErrStr(uint8_t err)
{
  switch ((OtaBootErr_t)err)
  {
    case OTA_BERR_NONE:
      return "NONE";
    case OTA_BERR_BAD_HDR:
      return "BAD_HDR";
    case OTA_BERR_BAD_SHA:
      return "BAD_SHA";
    case OTA_BERR_ERASE_FAIL:
      return "ERASE_FAIL";
    case OTA_BERR_PROG_FAIL:
      return "PROG_FAIL";
    case OTA_BERR_VERIFY_FAIL:
      return "VERIFY_FAIL";
    case OTA_BERR_TRIAL_EXCEEDED:
      return "TRIAL_EXCEEDED";
    case OTA_BERR_BAD_SLOT_A:
      return "BAD_SLOT_A";
    default:
      return "UNKNOWN";
  }
}
