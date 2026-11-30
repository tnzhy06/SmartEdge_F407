/**
 * @file    app_monitor.c
 * @brief   系统监控、5 核心任务 IWDG 心跳监督与 OTA 试运行自动确认/延迟重启轮询（defaultTask）
 * @date    2026-11-30
 * @note    严格遵循 SRS FR-DIAG-002~004 与 SDD 6.1 节 / DR-01 / DR-04 防坑设计：
 *          - 调度器与 5 大核心任务热身就绪后再启动 IWDG（~4.0 s），规避启动阶段误复位；
 *          - 连续 2 秒检测到核心任务失联即写 RTC_BKP_DR3 = 0xA5000000 | missing 并停止喂狗；
 *          - LogTask 刻意不纳入心跳掩码，保证 TF 卡拔插/异常永不拖垮系统或引发看门狗复位
 */

#include "app_monitor.h"
#include "app_cfg.h"
#include "app_data.h"
#include "app_logger.h"
#include "app_ota.h"
#include "bsp_sdcard.h"
#include "bsp_sys.h"
#include "bsp_uart_cli.h"
#include "bsp_wdt.h"
#include "cmsis_os.h"
#include "FreeRTOS.h"
#include "task.h"
#include "stm32f4xx_hal.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/** @brief 监控任务节拍（500 ms 翻转 LED2 -> 1 Hz 心跳灯；每 2 拍执行 1 s 监督逻辑） */
#define MONITOR_LOOP_MS 500U

/** @brief 历史趋势与 TF 卡周期快照采样间隔（单位：秒） */
#define MONITOR_PERIODIC_S 10U

/** @brief 开机等待 5 核心任务首次心跳就绪的最长热身时限（单位：ms） */
#define MONITOR_WARMUP_MAX_MS 1500U

/** @brief TRIAL_BOOT 试运行固件自动确认所需的连续全任务健康秒数（单位：秒） */
#define MONITOR_OTA_CONFIRM_SEC 15U

/** @brief 允许注入卡死的全部有效位掩码（5 核心任务 + defaultTask 本身） */
#define MONITOR_VALID_HANG_MASK (HB_MASK_ALL | HB_BIT_MONITOR)

/** @brief 监控任务独享静态状态与配置快照（移出 1.5 KB 栈帧，保持充裕栈水位） */
static AppState_t s_mon_snap;
static AppConfig_t s_mon_cfg;

/** @brief 5 核心任务实时心跳位图、上次采样快照、卡死注入位图与 Flash 擦写宽限标志 */
static uint32_t s_hb_mask = 0UL;
static uint32_t s_last_hb_snap = 0UL;
static uint32_t s_hang_inject_mask = 0UL;
static uint8_t s_flash_grace = 0U;

void AppMonitor_FeedBit(uint32_t hb_bit)
{
  (void)__atomic_fetch_or(&s_hb_mask, hb_bit, __ATOMIC_RELAXED);
}

void AppMonitor_CheckHang(uint32_t hb_bit)
{
  if ((__atomic_load_n(&s_hang_inject_mask, __ATOMIC_ACQUIRE) & hb_bit) != 0UL)
  {
    char name_buf[32];

    /* 若被注入的是监控任务自身，主动在阻塞前记录 MON 标志至 RTC_BKP_DR3 便于重启溯源 */
    if (hb_bit == HB_BIT_MONITOR)
    {
      Bsp_BkpWrite(RTC_BKP_DR3, BSP_WDT_HUNG_PREFIX | (uint32_t)HB_BIT_MONITOR);
    }

    Bsp_CliPrintf("[WDT] Task hang injected: %s (bit=0x%02X), stalling for IWDG reset...\r\n",
                  AppMonitor_HungMaskStr((uint16_t)hb_bit, name_buf, (uint16_t)sizeof(name_buf)),
                  (unsigned int)hb_bit);

    /* 永久阻塞不再上报心跳（或不再喂狗），由硬件 IWDG 在约 4 s 后强制复位恢复 */
    for (;;)
    {
      (void)osDelay(1000U);
    }
  }
}

AppErr_t AppMonitor_InjectHang(uint32_t hb_bit)
{
  if ((hb_bit == 0UL) || ((hb_bit & ~MONITOR_VALID_HANG_MASK) != 0UL))
  {
    return APP_ERR_PARAM;
  }

  (void)__atomic_fetch_or(&s_hang_inject_mask, hb_bit, __ATOMIC_RELEASE);
  return APP_OK;
}

void AppMonitor_NotifyFlashErase(void)
{
  __atomic_store_n(&s_flash_grace, 1U, __ATOMIC_RELEASE);
}

uint32_t AppMonitor_GetLastHbMask(void)
{
  return __atomic_load_n(&s_last_hb_snap, __ATOMIC_ACQUIRE);
}

const char *AppMonitor_HungMaskStr(uint16_t mask, char *buf, uint16_t buf_len)
{
  static const struct
  {
    uint16_t bit;
    const char *name;
  } k_map[] = {
    {HB_BIT_CONTROL, "CTRL"},
    {HB_BIT_FANSIM, "SIM"},
    {HB_BIT_SENSOR, "SENS"},
    {HB_BIT_NET, "NET"},
    {HB_BIT_HMI, "HMI"},
    {HB_BIT_MONITOR, "MON"},
  };
  size_t pos = 0U;

  if ((buf == NULL) || (buf_len < 6U))
  {
    return "NONE";
  }

  buf[0] = '\0';
  for (size_t i = 0U; i < (sizeof(k_map) / sizeof(k_map[0])); i++)
  {
    if ((mask & k_map[i].bit) != 0U)
    {
      int n = snprintf(buf + pos, (size_t)buf_len - pos, "%s%s",
                       (pos > 0U) ? "+" : "", k_map[i].name);
      if ((n > 0) && ((pos + (size_t)n) < (size_t)buf_len))
      {
        pos += (size_t)n;
      }
    }
  }

  if (pos == 0U)
  {
    (void)snprintf(buf, (size_t)buf_len, "NONE");
  }
  return buf;
}

/**
 * @brief  打印系统上电启动横幅（含固件阶段、复位与卡死任务溯源、RTC、配置、网络、TF 与堆信息）
 * @param[in] ota_handoff 1 表示本次开机检测到 RTC_BKP_DR2 OTA 升级请求标志
 */
static void PrintBootBanner(uint8_t ota_handoff)
{
  BspDateTime_t dt = {0};
  AppErr_t rtc_err;
  OtaMetaRecord_t ota_meta;
  uint8_t fw_maj = 0U;
  uint8_t fw_min = 0U;
  uint8_t fw_pat = 0U;
  char hung_str[32];

  AppData_GetSnapshot(&s_mon_snap);
  AppCfg_GetCurrent(&s_mon_cfg);
  AppOta_GetRunningVersion(&fw_maj, &fw_min, &fw_pat);
  if (AppOta_IsOtaBuild() != 0U)
  {
    (void)AppOta_ReadMeta(&ota_meta);
  }
  rtc_err = Bsp_RtcGetDateTime(&dt);

  Bsp_CliPrintf("\r\n========================================\r\n");
  Bsp_CliPrintf(" SmartEdge_F407 v%u.%u.%u [%s | OTA=%s]\r\n",
                (unsigned int)fw_maj, (unsigned int)fw_min, (unsigned int)fw_pat,
                (AppOta_IsOtaBuild() != 0U) ? "OTA-SLOT-A" : "SINGLE-APP",
                (AppOta_IsOtaBuild() != 0U) ? OtaMeta_StateStr(ota_meta.state) : "N/A");
  Bsp_CliPrintf(" Reset Reason : %s (code=%u, hung=0x%02X [%s])\r\n",
                Bsp_SysResetReasonStr((ResetReason_t)s_mon_snap.reset_reason),
                (unsigned int)s_mon_snap.reset_reason,
                (unsigned int)s_mon_snap.hung_task_mask,
                AppMonitor_HungMaskStr(s_mon_snap.hung_task_mask, hung_str,
                                       (uint16_t)sizeof(hung_str)));
  if (ota_handoff != 0U)
  {
    Bsp_CliPrintf(" OTA Handoff  : RTC_BKP_DR2=0x%08lX detected & cleared (single-app)\r\n",
                  (unsigned long)OTA_REQ_MAGIC);
  }
  if (rtc_err == APP_OK)
  {
    Bsp_CliPrintf(" RTC Time     : %04u-%02u-%02u %02u:%02u:%02u (%s)\r\n",
                  (unsigned int)dt.year, (unsigned int)dt.month, (unsigned int)dt.day,
                  (unsigned int)dt.hour, (unsigned int)dt.min, (unsigned int)dt.sec,
                  (Bsp_RtcIsInitialized() != 0U) ? "CALIBRATED" : "DEFAULT");
  }
  else
  {
    Bsp_CliPrintf(" RTC Time     : READ_ERR (%d)\r\n", (int)rtc_err);
  }
  Bsp_CliPrintf(" Config Src   : %s | T=%d.%d/%d.%d C | BL=%u%% | Cal=%u\r\n",
                (AppCfg_IsLoadedFromFlash() != 0U) ? "Sector11" : "DEFAULT",
                (int)(s_mon_snap.temp_start_x10 / 10), (int)(s_mon_snap.temp_start_x10 % 10),
                (int)(s_mon_snap.temp_stop_x10 / 10), (int)(s_mon_snap.temp_stop_x10 % 10),
                (unsigned int)s_mon_snap.backlight_pct,
                (unsigned int)AppCfg_IsTouchCalibrated());
  Bsp_CliPrintf(" Net Config   : %s | IP=%u.%u.%u.%u | GW=%u.%u.%u.%u\r\n",
                ((s_mon_cfg.flags & APP_CFG_FLAG_DHCP) != 0U) ? "DHCP" : "STATIC",
                (unsigned int)(s_mon_cfg.static_ip & 0xFFU),
                (unsigned int)((s_mon_cfg.static_ip >> 8) & 0xFFU),
                (unsigned int)((s_mon_cfg.static_ip >> 16) & 0xFFU),
                (unsigned int)((s_mon_cfg.static_ip >> 24) & 0xFFU),
                (unsigned int)(s_mon_cfg.static_gw & 0xFFU),
                (unsigned int)((s_mon_cfg.static_gw >> 8) & 0xFFU),
                (unsigned int)((s_mon_cfg.static_gw >> 16) & 0xFFU),
                (unsigned int)((s_mon_cfg.static_gw >> 24) & 0xFFU));
  Bsp_CliPrintf(" TF Card Det  : %s | PA4 Flash CS: %s | FreeHeap: %lu B\r\n",
                (Bsp_SdIsInserted() != 0U) ? "INSERTED" : "NONE",
                (Bsp_FlashGuardIsHigh() != 0U) ? "HIGH" : "LOW",
                (unsigned long)xPortGetFreeHeapSize());
  Bsp_CliPrintf(" Type 'help' for available CLI commands.\r\n");
  Bsp_CliPrintf("========================================\r\n");
}

void App_MonitorTask(void)
{
  uint32_t half_sec_cnt = 0U;
  uint32_t uptime_sec = 0U;
  uint32_t warmup_ms = 0U;
  uint8_t miss_cnt = 0U;
  uint8_t wdt_halted = 0U;
  uint8_t ota_handoff = 0U;
  uint8_t ota_trial_pending = 0U;
  uint32_t ota_healthy_sec = 0UL;
  char boot_tag[28];

  /* 检查并清除上次软复位前可能写入的 OTA 交接请求标志，并判断本次是否处于 TRIAL_BOOT 试运行 */
  ota_handoff = AppOta_ConsumeBootFlag();
  ota_trial_pending = AppOta_IsTrialPending();

  /* 稍等 200 ms 让串口适配器、CliTask 与显示初始化稳定后再打印开机横幅 */
  (void)osDelay(200U);
  PrintBootBanner(ota_handoff);

  /* 立即投递首条 BOOT 复位原因事件至 logQueue（卡在位时将在 500 ms 去抖挂载后第一时间落盘） */
  AppData_GetSnapshot(&s_mon_snap);
  if ((s_mon_snap.reset_reason == RESET_REASON_IWDG) && (s_mon_snap.hung_task_mask != 0U))
  {
    char hung_str[32];
    (void)snprintf(boot_tag, sizeof(boot_tag), "BOOT_IWDG_%s",
                   AppMonitor_HungMaskStr(s_mon_snap.hung_task_mask, hung_str,
                                          (uint16_t)sizeof(hung_str)));
  }
  else if (ota_handoff != 0U)
  {
    (void)snprintf(boot_tag, sizeof(boot_tag), "BOOT_OTA");
  }
  else
  {
    (void)snprintf(boot_tag, sizeof(boot_tag), "BOOT");
  }
  AppLog_PostEvent(LOG_EVT_BOOT, boot_tag);

  /* DR-04 防坑：最多等待 1.5 s 让 5 大受监任务全部进入主循环打卡，再启动硬件 IWDG */
  while (warmup_ms < MONITOR_WARMUP_MAX_MS)
  {
    if ((__atomic_load_n(&s_hb_mask, __ATOMIC_ACQUIRE) & HB_MASK_ALL) == HB_MASK_ALL)
    {
      break;
    }
    (void)osDelay(100U);
    warmup_ms += 100U;
  }

  __atomic_store_n(&s_hb_mask, 0UL, __ATOMIC_RELEASE);
  (void)Bsp_WdtStart();
  Bsp_CliPrintf("[WDT] IWDG armed (~4.0 s timeout, supervising 5 core tasks: 0x%02X)\r\n",
                (unsigned int)HB_MASK_ALL);

  for (;;)
  {
    (void)osDelay(MONITOR_LOOP_MS);

    /* 优先轮询来自 Modbus 0x01F0 或以太网 OTA 的延迟安全重启排期（预留 200 ms 发送 TCP ACK） */
    AppOta_PollDeferredReboot();

    /* 卡死测试钩子：若注入 monitor 卡死，写 DR3 后停止喂狗等待硬件 ~4 s 复位 */
    AppMonitor_CheckHang(HB_BIT_MONITOR);

    /* 每 500 ms 翻转板载 LED2，人眼可见稳定 1 Hz 心跳灯 */
    Bsp_LedToggle();

    half_sec_cnt++;
    if ((half_sec_cnt & 1U) == 0U)
    {
      uint32_t snap_hb;
      uint8_t flash_grace;

      uptime_sec++;
      AppData_UpdateSystemTick(uptime_sec, Bsp_RtcGetUnixTime());

      /* 每 1 s 原子收割并清零 5 核心任务心跳位图（0x1F = CTRL|SIM|SENS|NET|HMI） */
      snap_hb = __atomic_exchange_n(&s_hb_mask, 0UL, __ATOMIC_ACQ_REL);
      flash_grace = __atomic_exchange_n(&s_flash_grace, 0U, __ATOMIC_ACQ_REL);
      __atomic_store_n(&s_last_hb_snap, snap_hb, __ATOMIC_RELEASE);

      if (wdt_halted == 0U)
      {
        if ((flash_grace != 0U) || ((snap_hb & HB_MASK_ALL) == HB_MASK_ALL))
        {
          miss_cnt = 0U;
          Bsp_WdtRefresh();
        }
        else if (++miss_cnt >= 2U)
        {
          uint16_t missing = (uint16_t)((~snap_hb) & HB_MASK_ALL);
          char mask_str[32];

          Bsp_BkpWrite(RTC_BKP_DR3, BSP_WDT_HUNG_PREFIX | (uint32_t)missing);
          Bsp_CliPrintf("[WDT] Hung task mask=0x%02X (%s), stop feeding!\r\n",
                        (unsigned int)missing,
                        AppMonitor_HungMaskStr(missing, mask_str, (uint16_t)sizeof(mask_str)));
          /* 进入停喂态，禁止后续擦写或下一周期再次喂狗，静待硬件 IWDG 复位 */
          wdt_halted = 1U;
        }
        else
        {
          /* 第 1 秒宽限期继续喂狗，避免偶发调度抖动引发误复位 */
          Bsp_WdtRefresh();
        }
      }

      /* 仅在未进入看门狗停喂态且未进入 OTA 停机序列时，轮询试运行自确认与 2 s 防抖配置写盘 */
      if ((wdt_halted == 0U) && (AppOta_IsShuttingDown() == 0U))
      {
        /* OTA 试运行自动确认：5 核心任务连续健康运行满 15 s 且无心跳缺席即锁定为 CONFIRMED */
        if (ota_trial_pending != 0U)
        {
          if ((snap_hb & HB_MASK_ALL) == HB_MASK_ALL)
          {
            ota_healthy_sec++;
            if (ota_healthy_sec >= MONITOR_OTA_CONFIRM_SEC)
            {
              AppErr_t cerr = AppOta_ConfirmRunningImage();
              if ((cerr == APP_OK) || (cerr == APP_ERR_PERM))
              {
                ota_trial_pending = 0U;
              }
              else
              {
                ota_healthy_sec = 0UL;
              }
            }
          }
          else
          {
            ota_healthy_sec = 0UL;
          }
        }

        (void)AppCfg_PollSave();
      }

      /* 每 10 s 推送趋势点至 CCMRAM，并异步投递一条常规运行快照至 TF 卡日志队列 */
      if ((uptime_sec % MONITOR_PERIODIC_S) == 0U)
      {
        AppData_GetSnapshot(&s_mon_snap);
        AppData_PushTrendPoint(s_mon_snap.temp_x10, s_mon_snap.humi_x10, s_mon_snap.actual_rpm);
        AppLog_PostEvent(LOG_EVT_PERIODIC, "PERIODIC");
      }
    }
  }
}
