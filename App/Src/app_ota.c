/**
 * @file    app_ota.c
 * @brief   App 侧 IAP / OTA 元数据管理、试运行自确认、Slot B 写入事务与安全停机重启实现
 * @date    2026-11-30
 * @note    1. 严格复刻与 Bootloader 一致的 Sector 3 (256 槽 Append-Only) + Sector 4 回卷安全算法；
 *          2. s_owner / s_reboot_pending / s_shutting_down 统一纳入单临界区管理，杜绝 TOCTOU 竞态；
 *          3. Slot B 擦除按需单扇区进行且编程按 1 KB 切片，配合 DR-01 双喂狗与 CAN 计时重置防误复位
 */

#include "app_ota.h"
#include "app_cfg.h"
#include "app_control.h"
#include "app_data.h"
#include "app_logger.h"
#include "app_monitor.h"
#include "bsp_flash.h"
#include "bsp_sys.h"
#include "bsp_uart_cli.h"
#include "bsp_wdt.h"
#include "cmsis_compiler.h"
#include "cmsis_os.h"
#include "ota_crc.h"
#include "ota_sha256.h"
#include "stm32f4xx_hal.h"
#include <stddef.h>
#include <string.h>

#ifndef SMARTEDGE_OTA_APP
#define SMARTEDGE_OTA_APP 0
#endif

#ifndef APP_FW_VER_MAJOR
#define APP_FW_VER_MAJOR 1U
#endif
#ifndef APP_FW_VER_MINOR
#define APP_FW_VER_MINOR 1U
#endif
#ifndef APP_FW_VER_PATCH
#define APP_FW_VER_PATCH 0U
#endif

/** @brief OTA 复位前停扇等待、TF 卸载超时、串口冲刷、异步重启延迟与编程切片尺寸 */
#define OTA_FAN_STOP_WAIT_MS     (300U)
#define OTA_LOG_FLUSH_TMO_MS     (2000U)
#define OTA_CLI_DRAIN_WAIT_MS    (60U)
#define OTA_DEFERRED_REBOOT_MS   (200UL)
#define OTA_FLASH_128K_SIZE      (128UL * 1024UL)
#define OTA_SECTOR_BREATHE_DELAY (50U)
#define OTA_PROG_SLICE_BYTES     (1024UL)

/** @brief Slot B 写入事务运行时上下文 */
typedef struct
{
  uint32_t total_size; /**< 期望写入的总字节数（含 512 B 镜像头） */
  uint32_t written;    /**< 当前已成功写入 Slot B 的字节数 */
  uint8_t erased_mask; /**< 已擦除的 Slot B 扇区位图（bit0=S8, bit1=S9, bit2=S10） */
  uint8_t hdr_checked; /**< 1 表示前 512 B 镜像头已通过合法性预检 */
} OtaSession_t;

/** @brief Slot B 下载事务上下文（仅由当前 s_owner 持有任务读写） */
static OtaSession_t s_session;

/** @brief 全局 OTA 生命周期状态（所有读写与跃迁统一受微秒级 PRIMASK 临界区保护，零 TOCTOU） */
static volatile uint8_t s_owner = (uint8_t)OTA_OWNER_NONE;
static volatile uint8_t s_reboot_pending = 0U;
static volatile uint8_t s_reboot_set_dr2 = 0U;
static volatile uint32_t s_reboot_req_tick = 0UL;
static volatile uint8_t s_shutting_down = 0U;

/** @brief Sector 3/4 元数据写事务互斥标志（串行化 ConfirmRunningImage 与 SessionCommit） */
static volatile uint8_t s_meta_busy = 0U;

/**
 * @brief  判断指定片内 Flash 区间是否全部为擦除态 0xFF
 * @param[in] addr 起始 Flash 地址
 * @param[in] len  检查字节数
 * @return uint8_t 1 全为 0xFF；0 存在非 0xFF 字节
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
 * @brief  扫描 Sector 3 全部 256 槽，找出最新合法记录与下一可写空槽下标
 * @param[out] out_best      可选输出 Sector 3 内 seq 最大的合法记录
 * @param[out] out_next_slot 可选输出下一空槽下标（0..256）
 * @return uint8_t           1 找到合法记录；0 无合法记录
 * @note   直接指向 64 B 对齐的只读 Flash 槽位校验，仅在末尾拷贝一次，节省 128 B 任务栈空间
 */
static uint8_t ScanPrimaryMeta(OtaMetaRecord_t *out_best, uint32_t *out_next_slot)
{
  const OtaMetaRecord_t *best_ptr = NULL;
  uint32_t best_seq = 0UL;
  uint32_t next_slot = 0UL;

  for (uint32_t idx = 0UL; idx < OTA_META_SLOTS_PRI; idx++)
  {
    uint32_t addr = OTA_FLASH_META_PRI_ADDR + (idx * OTA_META_RECORD_SIZE);

    if (IsRegionBlank(addr, OTA_META_RECORD_SIZE) != 0U)
    {
      continue;
    }

    next_slot = idx + 1UL;
    {
      const OtaMetaRecord_t *cand = (const OtaMetaRecord_t *)addr;
      if ((OtaMeta_ValidateRecord(cand) != 0U) && (cand->seq >= best_seq))
      {
        best_ptr = cand;
        best_seq = cand->seq;
      }
    }
  }

  if ((best_ptr != NULL) && (out_best != NULL))
  {
    memcpy(out_best, best_ptr, sizeof(OtaMetaRecord_t));
  }
  if (out_next_slot != NULL)
  {
    *out_next_slot = next_slot;
  }
  return (best_ptr != NULL) ? 1U : 0U;
}

/**
 * @brief  同时检查 Sector 3 主区与 Sector 4 回卷备份区，返回最新记录、下一空槽及来源标记
 * @param[out] out_rec        最新合法记录（空片时填充默认 IDLE）
 * @param[out] out_next_slot  可选输出 Sector 3 下一空槽下标
 * @param[out] out_bak_is_new 可选输出 1 表示唯一最新记录在 Sector 4（上次主区回卷曾断电）
 * @return uint8_t            1 找到有效记录；0 空片
 */
static uint8_t ReadLatestMetaInternal(OtaMetaRecord_t *out_rec,
                                      uint32_t *out_next_slot,
                                      uint8_t *out_bak_is_new)
{
  OtaMetaRecord_t best = {0};
  const OtaMetaRecord_t *bak = (const OtaMetaRecord_t *)OTA_FLASH_META_BAK_ADDR;
  uint8_t found;
  uint8_t bak_newer = 0U;

  found = ScanPrimaryMeta(&best, out_next_slot);

  if (OtaMeta_ValidateRecord(bak) != 0U)
  {
    if ((found == 0U) || (bak->seq > best.seq))
    {
      memcpy(&best, bak, sizeof(best));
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

/**
 * @brief  在调度锁与 DR-01 保护下执行单扇区擦除（擦完立刻置位 CAN 重置与看门狗宽限）
 * @param[in] is_meta    1 擦除元数据扇区（S3/S4）；0 擦除 Slot B 扇区（S8..S10）
 * @param[in] hal_sector HAL 扇区号
 * @return AppErr_t      擦除结果
 */
static AppErr_t EraseSectorWithRtosGuard(uint8_t is_meta, uint32_t hal_sector)
{
  AppErr_t err;
  int32_t sched_lock = (osKernelGetState() == osKernelRunning) ? osKernelLock() : -1;

  if (is_meta != 0U)
  {
    err = Bsp_FlashEraseMetaSector(hal_sector);
  }
  else
  {
    err = Bsp_FlashEraseSlotBSector(hal_sector);
  }

  /* 单 Bank 擦除阻塞取指期间提前在解锁前原子置位 CAN 计时重置与监控宽限 */
  AppControl_MarkCanTimerReset();
  AppMonitor_NotifyFlashErase();

  if (sched_lock >= 0)
  {
    (void)osKernelRestoreLock(sched_lock);
  }
  AppControl_NotifyUpdate();
  return err;
}

/**
 * @brief  在极短调度锁下向允许的 OTA Flash 区域写入单段小切片（<= 1 KB，最坏持锁 < 25 ms）
 * @param[in] dst_addr 目标 Flash 地址
 * @param[in] data     源数据
 * @param[in] len      字节数（调用方约束 <= OTA_PROG_SLICE_BYTES）
 * @return AppErr_t    写入结果
 */
static AppErr_t ProgramOtaWithRtosGuard(uint32_t dst_addr, const uint8_t *data, uint32_t len)
{
  AppErr_t err;
  int32_t sched_lock = (osKernelGetState() == osKernelRunning) ? osKernelLock() : -1;

  err = Bsp_FlashProgramOtaRegion(dst_addr, data, len);

  if (sched_lock >= 0)
  {
    (void)osKernelRestoreLock(sched_lock);
  }
  return err;
}

/**
 * @brief  以与 Bootloader 严格一致的掉电原子策略向 Sector 3/4 追加一条 OTA 元数据记录
 * @param[in,out] rec 待持久化记录（自动分配递增 seq 并填充 magic/CRC32）
 * @return AppErr_t   APP_OK 成功；APP_ERR_PARAM/IO 失败
 * @note   调用方须已持有 s_meta_busy 写锁，保证读取 next_slot 到写入落盘全程串行
 */
static AppErr_t AppendMetaAtomic(OtaMetaRecord_t *rec)
{
  OtaMetaRecord_t latest = {0};
  uint32_t next_slot = 0UL;
  uint8_t bak_is_newer = 0U;
  uint8_t has_latest;

  if (rec == NULL)
  {
    return APP_ERR_PARAM;
  }

  has_latest = ReadLatestMetaInternal(&latest, &next_slot, &bak_is_newer);
  if ((has_latest != 0U) && (latest.seq == 0xFFFFFFFFUL))
  {
    return APP_ERR_IO;
  }

  rec->seq = (has_latest != 0U) ? (latest.seq + 1UL) : 1UL;
  OtaMeta_FinalizeRecord(rec);

  /* 常规快速路径：直接追加至 Sector 3 下一个全 0xFF 空槽（< 1 ms，零擦除） */
  if (next_slot < OTA_META_SLOTS_PRI)
  {
    uint32_t dst = OTA_FLASH_META_PRI_ADDR + (next_slot * OTA_META_RECORD_SIZE);
    return ProgramOtaWithRtosGuard(dst, (const uint8_t *)rec, (uint32_t)sizeof(OtaMetaRecord_t));
  }

  /* 回卷安全路径：仅当 Sector 3 持有最新记录时先写 Sector 4；若 Sector 4 已是唯一新副本则跳过擦 S4 */
  if (bak_is_newer == 0U)
  {
    if (EraseSectorWithRtosGuard(1U, FLASH_SECTOR_4) != APP_OK)
    {
      return APP_ERR_IO;
    }
    if (ProgramOtaWithRtosGuard(OTA_FLASH_META_BAK_ADDR, (const uint8_t *)rec,
                                (uint32_t)sizeof(OtaMetaRecord_t)) != APP_OK)
    {
      return APP_ERR_IO;
    }
  }

  if (EraseSectorWithRtosGuard(1U, FLASH_SECTOR_3) != APP_OK)
  {
    return APP_ERR_IO;
  }
  return ProgramOtaWithRtosGuard(OTA_FLASH_META_PRI_ADDR, (const uint8_t *)rec,
                                 (uint32_t)sizeof(OtaMetaRecord_t));
}

/**
 * @brief  执行停风扇、刷脏配置、卸载 TF、写 DR2 标志与软复位的不可逆停机序列
 * @param[in] set_dr2_magic 非 0 写 RTC_BKP_DR2 = OTA_REQ_MAGIC 进救砖菜单；0 清零自动搬运 Slot B
 * @warning 调用方必须已原子置位 s_shutting_down = 1U；本函数最终触发 NVIC_SystemReset() 不返回
 */
static void RunShutdownSequence(uint8_t set_dr2_magic)
{
  /* 停机排空阶段总耗时可达 ~2.5 s，每步前主动喂狗，避免依赖单一任务或 LSI 偏快触发误复位 */
  Bsp_WdtRefresh();
  Bsp_CliPrintf("[OTA] Safe shutdown for %s: stopping fan & flushing storage...\r\n",
                (set_dr2_magic != 0U) ? "Bootloader YMODEM" : "Slot B Install");

  /* 1. 切换手动模式并请求停风扇，留出 300 ms 确保 CAN1 停机帧送达执行节点 */
  (void)AppCtrl_SetMode(CTRL_MODE_MANUAL);
  (void)AppCtrl_SetManualRun(0U, 0U);
  (void)osDelay(OTA_FAN_STOP_WAIT_MS);
  Bsp_WdtRefresh();

  /* 2. 先将未落盘的脏配置刷入 Sector 11（干净时不擦写，且 CFG_SAVE 日志可在卸载 TF 前一并落盘） */
  if (AppCfg_FlushIfDirty() != APP_OK)
  {
    Bsp_CliPrintf("[OTA] WARN: Dirty config flush failed, proceeding.\r\n");
  }
  Bsp_WdtRefresh();

  /* 3. 投递 OTA 事件日志并等待 LogTask 排空队列后单线程安全卸载 TF 卡（2000 ms 上限） */
  AppLog_PostEvent(LOG_EVT_OTA, (set_dr2_magic != 0U) ? "OTA_ENTER" : "OTA_INSTALL");
  if (AppLog_SuspendAndFlush(OTA_LOG_FLUSH_TMO_MS) != APP_OK)
  {
    Bsp_CliPrintf("[OTA] WARN: TF flush/unmount timed out, proceeding.\r\n");
  }
  Bsp_WdtRefresh();

  /* 4. 仅当请求强制进入 Bootloader 串口救砖菜单时才写入 RTC_BKP_DR2 = OTA_REQ_MAGIC */
  if (set_dr2_magic != 0U)
  {
    Bsp_BkpWrite(RTC_BKP_DR2, OTA_REQ_MAGIC);
    Bsp_CliPrintf("[OTA] RTC_BKP_DR2=0x%08lX written, resetting via NVIC_SystemReset()...\r\n",
                  (unsigned long)OTA_REQ_MAGIC);
  }
  else
  {
    Bsp_BkpWrite(RTC_BKP_DR2, 0UL);
    Bsp_CliPrintf("[OTA] PENDING_INSTALL ready, resetting via NVIC_SystemReset()...\r\n");
  }

  (void)osDelay(OTA_CLI_DRAIN_WAIT_MS);
  Bsp_SysSoftReset();
}

uint8_t AppOta_IsOtaBuild(void)
{
  return (SMARTEDGE_OTA_APP != 0) ? 1U : 0U;
}

void AppOta_GetRunningVersion(uint8_t *maj, uint8_t *min, uint8_t *pat)
{
  uint8_t v_maj = (uint8_t)APP_FW_VER_MAJOR;
  uint8_t v_min = (uint8_t)APP_FW_VER_MINOR;
  uint8_t v_pat = (uint8_t)APP_FW_VER_PATCH;

  if (AppOta_IsOtaBuild() != 0U)
  {
    const OtaImageHeader_t *hdr = (const OtaImageHeader_t *)OTA_FLASH_SLOT_A_ADDR;
    if (OtaFormat_ValidateHeader(hdr) != 0U)
    {
      v_maj = hdr->fw_major;
      v_min = hdr->fw_minor;
      v_pat = hdr->fw_patch;
    }
  }

  if (maj != NULL)
  {
    *maj = v_maj;
  }
  if (min != NULL)
  {
    *min = v_min;
  }
  if (pat != NULL)
  {
    *pat = v_pat;
  }
}

uint8_t AppOta_ReadMeta(OtaMetaRecord_t *out_rec)
{
  if (out_rec == NULL)
  {
    return 0U;
  }
  if (AppOta_IsOtaBuild() == 0U)
  {
    /* 单工程直烧模式下 0x0800C000 存放自身代码段，避免无意义扫描 .text */
    memset(out_rec, 0, sizeof(OtaMetaRecord_t));
    out_rec->state = (uint8_t)OTA_STATE_IDLE;
    return 0U;
  }
  return ReadLatestMetaInternal(out_rec, NULL, NULL);
}

uint8_t AppOta_VerifySlot(uint32_t slot_addr, OtaImageHeader_t *out_hdr)
{
  const OtaImageHeader_t *hdr;
  const uint8_t *payload;
  uint32_t msp;
  uint32_t reset_fn;
  uint32_t calc_crc;
  uint8_t calc_sha[OTA_SHA256_DIGEST_SIZE];

  if ((slot_addr != OTA_FLASH_SLOT_A_ADDR) && (slot_addr != OTA_FLASH_SLOT_B_ADDR))
  {
    return 0U;
  }

  hdr = (const OtaImageHeader_t *)slot_addr;
  if (OtaFormat_ValidateHeader(hdr) == 0U)
  {
    return 0U;
  }

  payload = (const uint8_t *)(slot_addr + OTA_IMG_HEADER_SIZE);
  memcpy(&msp, payload, sizeof(msp));
  memcpy(&reset_fn, payload + 4U, sizeof(reset_fn));
  if ((OtaFormat_ValidateVectorTable(msp, reset_fn) == 0U) ||
      (reset_fn >= (OTA_FLASH_SLOT_A_VTOR + hdr->image_size)))
  {
    return 0U;
  }

  calc_crc = OtaCrc32_Calc(payload, (size_t)hdr->image_size);
  if (calc_crc != hdr->image_crc32)
  {
    return 0U;
  }

  OtaSha256_Calc(payload, (size_t)hdr->image_size, calc_sha);
  if (memcmp(calc_sha, hdr->image_sha256, OTA_SHA256_DIGEST_SIZE) != 0)
  {
    return 0U;
  }

  if (out_hdr != NULL)
  {
    memcpy(out_hdr, hdr, sizeof(OtaImageHeader_t));
  }
  return 1U;
}

uint8_t AppOta_IsTrialPending(void)
{
  OtaMetaRecord_t meta;

  if (AppOta_IsOtaBuild() == 0U)
  {
    return 0U;
  }
  if (AppOta_ReadMeta(&meta) == 0U)
  {
    return 0U;
  }
  return (meta.state == (uint8_t)OTA_STATE_TRIAL_BOOT) ? 1U : 0U;
}

AppErr_t AppOta_ConfirmRunningImage(void)
{
  OtaMetaRecord_t meta;
  const OtaImageHeader_t *hdr_a;
  OtaMetaRecord_t confirmed = {0};
  uint32_t primask;
  uint8_t busy;
  AppErr_t err;

  if (AppOta_IsOtaBuild() == 0U)
  {
    return APP_ERR_NOT_RDY;
  }

  /* 与 SessionCommit 串行化元数据读写，避免在升级提交窗口内将 PENDING_INSTALL 覆盖为 CONFIRMED */
  if (__atomic_exchange_n(&s_meta_busy, 1U, __ATOMIC_ACQ_REL) != 0U)
  {
    return APP_ERR_BUSY;
  }

  primask = __get_PRIMASK();
  __disable_irq();
  busy = ((s_owner != (uint8_t)OTA_OWNER_NONE) || (s_shutting_down != 0U)) ? 1U : 0U;
  __set_PRIMASK(primask);
  if (busy != 0U)
  {
    __atomic_store_n(&s_meta_busy, 0U, __ATOMIC_RELEASE);
    return APP_ERR_BUSY;
  }

  (void)AppOta_ReadMeta(&meta);
  if ((meta.state == (uint8_t)OTA_STATE_IDLE) || (meta.state == (uint8_t)OTA_STATE_CONFIRMED))
  {
    __atomic_store_n(&s_meta_busy, 0U, __ATOMIC_RELEASE);
    return APP_OK;
  }
  if (meta.state != (uint8_t)OTA_STATE_TRIAL_BOOT)
  {
    /* PENDING_INSTALL 或 RECOVERY 不可误报为已确认，交由调用方识别当前状态 */
    __atomic_store_n(&s_meta_busy, 0U, __ATOMIC_RELEASE);
    return APP_ERR_PERM;
  }

  /* 校验通过后直接读取 Flash 只读镜像头，避免在 1.5 KB 的 defaultTask 栈上分配 512 B 副本 */
  if (AppOta_VerifySlot(OTA_FLASH_SLOT_A_ADDR, NULL) == 0U)
  {
    __atomic_store_n(&s_meta_busy, 0U, __ATOMIC_RELEASE);
    Bsp_CliPrintf("[OTA] ERR: Slot A verification failed during confirm!\r\n");
    return APP_ERR_IO;
  }
  hdr_a = (const OtaImageHeader_t *)OTA_FLASH_SLOT_A_ADDR;

  confirmed.state = (uint8_t)OTA_STATE_CONFIRMED;
  confirmed.boot_attempts = 0U;
  confirmed.last_source = meta.last_source;
  confirmed.last_err = (uint8_t)OTA_BERR_NONE;
  confirmed.target_size = hdr_a->image_size;
  confirmed.fw_version_u32 = OTA_MAKE_VERSION(hdr_a->fw_major, hdr_a->fw_minor, hdr_a->fw_patch);
  memcpy(confirmed.target_sha256, hdr_a->image_sha256, OTA_SHA256_DIGEST_SIZE);

  err = AppendMetaAtomic(&confirmed);
  __atomic_store_n(&s_meta_busy, 0U, __ATOMIC_RELEASE);

  if (err == APP_OK)
  {
    AppLog_PostEvent(LOG_EVT_OTA, "OTA_CONFIRMED");
    Bsp_CliPrintf("[OTA] Trial firmware v%u.%u.%u CONFIRMED (seq=%lu, src=%s).\r\n",
                  (unsigned int)hdr_a->fw_major, (unsigned int)hdr_a->fw_minor,
                  (unsigned int)hdr_a->fw_patch, (unsigned long)confirmed.seq,
                  OtaMeta_SourceStr(confirmed.last_source));
  }
  else
  {
    Bsp_CliPrintf("[OTA] ERR: Failed to write CONFIRMED metadata (%d).\r\n", (int)err);
  }

  return err;
}

uint16_t AppOta_GetModbusStatusWord(void)
{
  uint32_t primask;
  uint8_t owner;
  uint8_t rebooting;

  if (AppOta_IsOtaBuild() == 0U)
  {
    return OTA_MODBUS_ST_SINGLE;
  }

  primask = __get_PRIMASK();
  __disable_irq();
  owner = s_owner;
  rebooting = ((s_reboot_pending != 0U) || (s_shutting_down != 0U)) ? 1U : 0U;
  __set_PRIMASK(primask);

  if (rebooting != 0U)
  {
    return OTA_MODBUS_ST_REBOOTING;
  }
  if (owner != (uint8_t)OTA_OWNER_NONE)
  {
    return OTA_MODBUS_ST_DOWNLOADING;
  }
  if (AppOta_IsTrialPending() != 0U)
  {
    return OTA_MODBUS_ST_TRIAL;
  }
  return OTA_MODBUS_ST_CONFIRMED;
}

uint8_t AppOta_ConsumeBootFlag(void)
{
  if (Bsp_BkpRead(RTC_BKP_DR2) == OTA_REQ_MAGIC)
  {
    Bsp_BkpWrite(RTC_BKP_DR2, 0UL);
    return 1U;
  }
  return 0U;
}

uint8_t AppOta_IsShuttingDown(void)
{
  return __atomic_load_n(&s_shutting_down, __ATOMIC_ACQUIRE);
}

AppErr_t AppOta_ScheduleReboot(uint8_t set_dr2_magic)
{
  uint32_t primask;
  uint32_t now_tick;

  if (AppOta_IsOtaBuild() == 0U)
  {
    return APP_ERR_NOT_RDY;
  }

  now_tick = HAL_GetTick();
  /* 与 SessionBegin / TryShutdownAndReboot 共享同一关中断临界区，杜绝 TOCTOU 竞态 */
  primask = __get_PRIMASK();
  __disable_irq();
  if ((s_owner != (uint8_t)OTA_OWNER_NONE) || (s_reboot_pending != 0U) ||
      (s_shutting_down != 0U))
  {
    __set_PRIMASK(primask);
    return APP_ERR_BUSY;
  }
  s_reboot_set_dr2 = (set_dr2_magic != 0U) ? 1U : 0U;
  s_reboot_req_tick = now_tick;
  s_reboot_pending = 1U;
  __set_PRIMASK(primask);
  return APP_OK;
}

void AppOta_PollDeferredReboot(void)
{
  uint32_t primask;
  uint32_t now_tick;
  uint8_t do_reboot = 0U;
  uint8_t set_dr2 = 0U;

  now_tick = HAL_GetTick();
  primask = __get_PRIMASK();
  __disable_irq();
  /* 仅在确实排期且尚未由其他任务进入停机时触发，杜绝 CLI ota enter 引发 defaultTask 误重入卡死 */
  if ((s_reboot_pending != 0U) && (s_shutting_down == 0U) &&
      ((now_tick - s_reboot_req_tick) >= OTA_DEFERRED_REBOOT_MS))
  {
    s_shutting_down = 1U;
    s_reboot_pending = 0U;
    set_dr2 = s_reboot_set_dr2;
    do_reboot = 1U;
  }
  __set_PRIMASK(primask);

  if (do_reboot != 0U)
  {
    RunShutdownSequence(set_dr2);
  }
}

AppErr_t AppOta_TryShutdownAndReboot(uint8_t set_dr2_magic)
{
  uint32_t primask;

  /* 原子独占停机权：若下载会话在途、已有延迟重启（如 Modbus 200 ms ACK 窗）或停机已启动则拒绝 */
  primask = __get_PRIMASK();
  __disable_irq();
  if ((s_owner != (uint8_t)OTA_OWNER_NONE) || (s_reboot_pending != 0U) ||
      (s_shutting_down != 0U))
  {
    __set_PRIMASK(primask);
    return APP_ERR_BUSY;
  }
  s_shutting_down = 1U;
  __set_PRIMASK(primask);

  RunShutdownSequence(set_dr2_magic);
  return APP_OK;
}

void App_OtaRequestUpgrade(void)
{
  if (AppOta_TryShutdownAndReboot(1U) != APP_OK)
  {
    Bsp_CliPrintf("[OTA] Busy: active download or reboot already scheduled.\r\n");
  }
}

OtaOwner_t AppOta_GetActiveOwner(void)
{
  return (OtaOwner_t)__atomic_load_n(&s_owner, __ATOMIC_ACQUIRE);
}

const char *AppOta_OwnerStr(OtaOwner_t owner)
{
  switch (owner)
  {
    case OTA_OWNER_NONE:
      return "NONE";
    case OTA_OWNER_NET:
      return "NET";
    case OTA_OWNER_SD:
      return "SD";
    default:
      return "UNKNOWN";
  }
}

AppErr_t AppOta_SessionBegin(OtaOwner_t owner, uint32_t total_size)
{
  uint32_t primask;

  if (AppOta_IsOtaBuild() == 0U)
  {
    return APP_ERR_NOT_RDY;
  }
  if ((owner != OTA_OWNER_NET) && (owner != OTA_OWNER_SD))
  {
    return APP_ERR_PARAM;
  }
  if ((total_size < (OTA_IMG_HEADER_SIZE + OTA_PAYLOAD_MIN_SIZE)) ||
      (total_size > OTA_FLASH_SLOT_SIZE))
  {
    return APP_ERR_PARAM;
  }

  /* 关中断区原子检查并占有 s_owner，确保与 ScheduleReboot / TryShutdownAndReboot 零竞态 */
  primask = __get_PRIMASK();
  __disable_irq();
  if ((s_owner != (uint8_t)OTA_OWNER_NONE) || (s_reboot_pending != 0U) ||
      (s_shutting_down != 0U))
  {
    __set_PRIMASK(primask);
    return APP_ERR_BUSY;
  }
  s_owner = (uint8_t)owner;
  __set_PRIMASK(primask);

  memset(&s_session, 0, sizeof(s_session));
  s_session.total_size = total_size;
  return APP_OK;
}

AppErr_t AppOta_SessionWrite(OtaOwner_t owner, uint32_t offset, const uint8_t *data, uint32_t len)
{
  static const uint32_t s_slotb_sectors[3] = {
    FLASH_SECTOR_8,
    FLASH_SECTOR_9,
    FLASH_SECTOR_10,
  };
  uint32_t first_idx;
  uint32_t last_idx;
  uint32_t written_now = 0UL;
  AppErr_t err;

  if ((owner == OTA_OWNER_NONE) ||
      (__atomic_load_n(&s_owner, __ATOMIC_ACQUIRE) != (uint8_t)owner))
  {
    return APP_ERR_PERM;
  }
  if ((data == NULL) || (len == 0UL) || (len > APP_OTA_WRITE_CHUNK_MAX))
  {
    return APP_ERR_PARAM;
  }
  if ((offset != s_session.written) || ((offset & 0x3UL) != 0UL) ||
      (len > (s_session.total_size - offset)))
  {
    return APP_ERR_PARAM;
  }
  /* 非末片长度必须 4 字节对齐，确保下一片偏移地址依然 4 字节对齐 */
  if (((offset + len) < s_session.total_size) && ((len & 0x3UL) != 0UL))
  {
    return APP_ERR_PARAM;
  }

  /* 按需逐扇区单擦 Slot B（因 len <= 4 KB，单次调用至多触发 1 个新 128 KB 扇区擦除） */
  first_idx = offset / OTA_FLASH_128K_SIZE;
  last_idx = (offset + len - 1UL) / OTA_FLASH_128K_SIZE;
  for (uint32_t idx = first_idx; idx <= last_idx; idx++)
  {
    uint8_t bit = (uint8_t)(1U << idx);
    if ((s_session.erased_mask & bit) == 0U)
    {
      if (owner == OTA_OWNER_NET)
      {
        AppMonitor_FeedBit(HB_BIT_NET);
      }
      err = EraseSectorWithRtosGuard(0U, s_slotb_sectors[idx]);
      if (owner == OTA_OWNER_NET)
      {
        AppMonitor_FeedBit(HB_BIT_NET);
      }
      if (err != APP_OK)
      {
        AppOta_SessionAbort(owner);
        return err;
      }
      s_session.erased_mask |= bit;

      /* 单扇区擦完后让出 CPU 50 ms，保障 defaultTask/ControlTask/HmiTask 正常打卡与流畅刷屏 */
      if (osKernelGetState() == osKernelRunning)
      {
        (void)osDelay(OTA_SECTOR_BREATHE_DELAY);
      }
    }
  }

  /* 内部按 <= 1 KB 切片编程，确保单次 osKernelLock() 持锁严格 < 25 ms，零 CAN 超时/看门狗风险 */
  while (written_now < len)
  {
    uint32_t slice = len - written_now;
    if (slice > OTA_PROG_SLICE_BYTES)
    {
      slice = OTA_PROG_SLICE_BYTES;
    }

    err = ProgramOtaWithRtosGuard(OTA_FLASH_SLOT_B_ADDR + offset + written_now,
                                  data + written_now, slice);
    if (err != APP_OK)
    {
      AppOta_SessionAbort(owner);
      return err;
    }
    written_now += slice;
  }

  s_session.written += len;

  /* 收到前 512 B 镜像头后立即预检，若非合法 F407 OTA 镜像立刻中止节省时间与 Flash 寿命 */
  if ((s_session.hdr_checked == 0U) && (s_session.written >= OTA_IMG_HEADER_SIZE))
  {
    const OtaImageHeader_t *hdr = (const OtaImageHeader_t *)OTA_FLASH_SLOT_B_ADDR;
    if ((OtaFormat_ValidateHeader(hdr) == 0U) ||
        ((OTA_IMG_HEADER_SIZE + hdr->image_size) != s_session.total_size))
    {
      AppOta_SessionAbort(owner);
      return APP_ERR_IO;
    }
    s_session.hdr_checked = 1U;
  }

  return APP_OK;
}

AppErr_t AppOta_SessionCommit(OtaOwner_t owner, OtaSource_t src)
{
  const OtaImageHeader_t *hdr_b;
  OtaMetaRecord_t pending = {0};
  uint8_t fw_maj;
  uint8_t fw_min;
  uint8_t fw_pat;
  uint32_t img_size;
  AppErr_t err;

  if ((owner == OTA_OWNER_NONE) ||
      (__atomic_load_n(&s_owner, __ATOMIC_ACQUIRE) != (uint8_t)owner))
  {
    return APP_ERR_PERM;
  }
  if ((src != OTA_SRC_ETH) && (src != OTA_SRC_SD))
  {
    AppOta_SessionAbort(owner);
    return APP_ERR_PARAM;
  }
  if ((s_session.written != s_session.total_size) || (s_session.hdr_checked == 0U))
  {
    AppOta_SessionAbort(owner);
    return APP_ERR_IO;
  }

  /* 全量校验 Slot B 镜像头、App 向量表、CRC32 与 SHA-256（直接读 Flash 头节省 512 B 任务栈） */
  if (AppOta_VerifySlot(OTA_FLASH_SLOT_B_ADDR, NULL) == 0U)
  {
    Bsp_CliPrintf("[OTA] ERR: Slot B SHA-256 / CRC32 verify failed!\r\n");
    AppOta_SessionAbort(owner);
    return APP_ERR_IO;
  }
  hdr_b = (const OtaImageHeader_t *)OTA_FLASH_SLOT_B_ADDR;

  /* 提前拷贝日志打印所需标量，避免释放 s_owner 后再次解引用 Slot B Flash 遇上并发擦除 */
  fw_maj = hdr_b->fw_major;
  fw_min = hdr_b->fw_minor;
  fw_pat = hdr_b->fw_patch;
  img_size = hdr_b->image_size;

  pending.state = (uint8_t)OTA_STATE_PENDING_INSTALL;
  pending.boot_attempts = 0U;
  pending.last_source = (uint8_t)src;
  pending.last_err = (uint8_t)OTA_BERR_NONE;
  pending.target_size = img_size;
  pending.fw_version_u32 = OTA_MAKE_VERSION(fw_maj, fw_min, fw_pat);
  memcpy(pending.target_sha256, hdr_b->image_sha256, OTA_SHA256_DIGEST_SIZE);

  /* 等待可能在途的试运行自确认释放元数据写锁（最多 3 s；NetTask 等待期间持续打卡防误报卡死） */
  err = APP_ERR_BUSY;
  for (uint32_t wait_i = 0UL; wait_i < 300UL; wait_i++)
  {
    if (__atomic_exchange_n(&s_meta_busy, 1U, __ATOMIC_ACQ_REL) == 0U)
    {
      err = AppendMetaAtomic(&pending);
      __atomic_store_n(&s_meta_busy, 0U, __ATOMIC_RELEASE);
      break;
    }
    if (osKernelGetState() != osKernelRunning)
    {
      break;
    }
    if (owner == OTA_OWNER_NET)
    {
      AppMonitor_FeedBit(HB_BIT_NET);
    }
    (void)osDelay(10U);
  }
  AppOta_SessionAbort(owner);

  if (err == APP_OK)
  {
    Bsp_CliPrintf("[OTA] Slot B verified & committed (v%u.%u.%u, %lu B, src=%s, seq=%lu).\r\n",
                  (unsigned int)fw_maj, (unsigned int)fw_min, (unsigned int)fw_pat,
                  (unsigned long)img_size, OtaMeta_SourceStr((uint8_t)src),
                  (unsigned long)pending.seq);
  }
  else
  {
    Bsp_CliPrintf("[OTA] ERR: Failed to write PENDING_INSTALL metadata (%d).\r\n", (int)err);
  }

  return err;
}

void AppOta_SessionAbort(OtaOwner_t owner)
{
  uint32_t primask;

  if (owner == OTA_OWNER_NONE)
  {
    return;
  }

  primask = __get_PRIMASK();
  __disable_irq();
  if (s_owner == (uint8_t)owner)
  {
    memset(&s_session, 0, sizeof(s_session));
    s_owner = (uint8_t)OTA_OWNER_NONE;
  }
  __set_PRIMASK(primask);
}
