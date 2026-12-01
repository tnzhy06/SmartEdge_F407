/**
 * @file    app_logger.c
 * @brief   TF 卡 CSV 日志异步记录与离线 OTA 升级调度任务（LogTask）实现
 * @date    2026-11-30
 * @note    严格遵循 SRS 3.6 / 4.6 节与 SDD 6.7 节设计：
 *          - 文件命名 0:/logs/YYYYMMDD.csv（按本地 RTC 日期自动跨日切文件，新文件自动写表头）；
 *          - 维护 NO_CARD <-> READY <-> ERR_WAIT 三态 + SUSPEND 挂起态，拔卡/坏卡零阻塞业务；
 *          - 挂载就绪后及响应 CLI 'ota sd' 时在单线程内调用 AppOtaSd_CheckAndApply() 扫描 0:/ota/app.bin；
 *          - 大格式化缓冲全部置于默认 128 KB 主 RAM 静态区，兼顾 LogTask 栈裕量与 DMA 安全
 */

#include "app_logger.h"
#include "app_data.h"
#include "app_ota_sd.h"
#include "bsp_sys.h"
#include "bsp_uart_cli.h"
#include "cmsis_os.h"
#include "stm32f4xx_hal.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/** @brief CubeMX 在 Core/Src/freertos.c 中创建的日志队列句柄（16 × 48 B） */
extern osMessageQueueId_t logQueueHandle;

/** @brief 2000-01-01 00:00:00 与 2099-12-31 23:59:59 对应的本地 Unix 秒范围边界 */
#define LOG_UNIX_EPOCH_2000  946684800UL
#define LOG_UNIX_EPOCH_2099  4102444799UL

/** @brief 插卡检测周期（100 ms）、连续去抖次数（5 次 = 500 ms，兼顾热插供电稳定）与故障退避时间（5000 ms） */
#define LOG_POLL_NOCARD_MS   100U
#define LOG_DEBOUNCE_TICKS   5U
#define LOG_QUEUE_WAIT_MS    100U
#define LOG_ERR_BACKOFF_MS   5000U
#define LOG_ERR_STEP_MS      200U

/** @brief SRS 4.6 节标准 11 列 CSV 表头 */
static const char k_csv_header[] =
  "timestamp,temp_c,humi_rh,sensor_valid,mode,fan_state,"
  "target_rpm,actual_rpm,fault_mask,event,reset_reason\r\n";

/** @brief 任务独享静态缓冲（位于主 RAM，4 字节对齐便于 SDIO DMA 快路径） */
static LogMsg_t s_rx_msg;
static char s_csv_path[32];
static char s_csv_line[192] __attribute__((aligned(4)));

/** @brief 跨任务共享统计与挂起协调原子状态 */
static uint8_t s_sd_state = (uint8_t)LOG_SD_NO_CARD;
static uint8_t s_suspend_req = 0U;
static uint8_t s_suspended = 0U;
static uint32_t s_posted_cnt = 0UL;
static uint32_t s_written_cnt = 0UL;
static uint32_t s_drop_cnt = 0UL;

/**
 * @brief  判断公历年份（2000..2099）是否为闰年
 * @param[in] year 公历年份
 * @return uint8_t 1 闰年，0 平年
 */
static uint8_t IsLeapYear(uint16_t year)
{
  return (((year % 4U) == 0U) && (((year % 100U) != 0U) || ((year % 400U) == 0U))) ? 1U : 0U;
}

/**
 * @brief  将本地（UTC+8）Unix 秒级时间戳转换为日历结构体（2000..2099）
 * @param[in]  unix_ts 本地 Unix 时间戳
 * @param[out] dt      输出日历结构体
 */
static void UnixToCalendar(uint32_t unix_ts, BspDateTime_t *dt)
{
  static const uint8_t k_mdays[12] = {31U, 28U, 31U, 30U, 31U, 30U, 31U, 31U, 30U, 31U, 30U, 31U};
  uint32_t days;
  uint32_t rem_sec;
  uint16_t year = 2000U;
  uint8_t month = 1U;

  if (unix_ts < LOG_UNIX_EPOCH_2000)
  {
    dt->year = 2000U;
    dt->month = 1U;
    dt->day = 1U;
    dt->hour = 0U;
    dt->min = 0U;
    dt->sec = 0U;
    return;
  }

  /* 钳位 2099 年上界，防止非法超大时间戳导致 month 越界或 day 截断溢出 */
  if (unix_ts > LOG_UNIX_EPOCH_2099)
  {
    dt->year = 2099U;
    dt->month = 12U;
    dt->day = 31U;
    dt->hour = 23U;
    dt->min = 59U;
    dt->sec = 59U;
    return;
  }

  days = (unix_ts - LOG_UNIX_EPOCH_2000) / 86400UL;
  rem_sec = (unix_ts - LOG_UNIX_EPOCH_2000) % 86400UL;

  while (year < 2099U)
  {
    uint32_t ydays = (IsLeapYear(year) != 0U) ? 366UL : 365UL;
    if (days < ydays)
    {
      break;
    }
    days -= ydays;
    year++;
  }

  while (month <= 12U)
  {
    uint32_t md = (uint32_t)k_mdays[month - 1U];
    if ((month == 2U) && (IsLeapYear(year) != 0U))
    {
      md = 29UL;
    }
    if (days < md)
    {
      break;
    }
    days -= md;
    month++;
  }

  dt->year = year;
  dt->month = month;
  dt->day = (uint8_t)(days + 1UL);
  dt->hour = (uint8_t)(rem_sec / 3600UL);
  dt->min = (uint8_t)((rem_sec % 3600UL) / 60UL);
  dt->sec = (uint8_t)(rem_sec % 60UL);
}

/**
 * @brief  将风扇运行状态枚举转为 SRS 4.6 节短代码
 * @param[in] st FanState_t 枚举值
 * @return const char* 英文短代码
 */
static const char *FanStateCsvStr(uint8_t st)
{
  switch ((FanState_t)st)
  {
    case FAN_STOP:
      return "STOP";
    case FAN_AUTO_RUN:
      return "AUTO_RUN";
    case FAN_MAN_RUN:
      return "MAN_RUN";
    case FAN_FAILSAFE:
      return "FAILSAFE";
    case FAN_FAULT:
      return "FAULT";
    default:
      return "UNKNOWN";
  }
}

/**
 * @brief  将复位原因枚举转为 CSV 简短代码（与 PC 上位机回放兼容）
 * @param[in] rst ResetReason_t 枚举值
 * @return const char* 英文短代码
 */
static const char *ResetReasonCsvStr(uint8_t rst)
{
  switch ((ResetReason_t)rst)
  {
    case RESET_REASON_POR_BOR:
      return "POR";
    case RESET_REASON_PIN:
      return "NRST";
    case RESET_REASON_IWDG:
      return "IWDG";
    case RESET_REASON_WWDG:
      return "WWDG";
    case RESET_REASON_SW:
      return "SW";
    default:
      return "UNKNOWN";
  }
}

/**
 * @brief  按事件类型返回默认标签文本
 * @param[in] evt LogEvent_t 枚举
 * @return const char* 默认标签
 */
static const char *DefaultEventTag(LogEvent_t evt)
{
  switch (evt)
  {
    case LOG_EVT_PERIODIC:
      return "PERIODIC";
    case LOG_EVT_BOOT:
      return "BOOT";
    case LOG_EVT_MODE:
      return "MODE_CHG";
    case LOG_EVT_FAULT:
      return "FAULT_CHG";
    case LOG_EVT_CONFIG:
      return "CFG_SAVE";
    case LOG_EVT_SNTP:
      return "SNTP_SYNC";
    case LOG_EVT_OTA:
      return "OTA_REQ";
    default:
      return "EVENT";
  }
}

/**
 * @brief  将一条 LogMsg_t 格式化并追加写入当日 CSV 文件
 * @param[in] msg 日志消息指针
 * @return AppErr_t APP_OK 落盘成功；否则底层写盘错误
 */
static AppErr_t WriteMsgToCard(const LogMsg_t *msg)
{
  BspDateTime_t dt = {0};
  int16_t abs_t;
  const char *evt_str;
  const char *rst_str;

  UnixToCalendar(msg->rtc_unix, &dt);

  if (Bsp_SdHasLogsDir() != 0U)
  {
    (void)snprintf(s_csv_path, sizeof(s_csv_path), "0:/logs/%04u%02u%02u.csv",
                   (unsigned int)dt.year, (unsigned int)dt.month, (unsigned int)dt.day);
  }
  else
  {
    (void)snprintf(s_csv_path, sizeof(s_csv_path), "0:/%04u%02u%02u.csv",
                   (unsigned int)dt.year, (unsigned int)dt.month, (unsigned int)dt.day);
  }

  abs_t = (msg->temp_x10 < 0) ? (int16_t)(-msg->temp_x10) : msg->temp_x10;
  evt_str = (msg->tag[0] != '\0') ? msg->tag : DefaultEventTag((LogEvent_t)msg->event_type);
  rst_str = (msg->event_type == (uint8_t)LOG_EVT_BOOT) ? ResetReasonCsvStr(msg->reset_reason)
                                                       : "NONE";

  (void)snprintf(s_csv_line, sizeof(s_csv_line),
                 "%04u-%02u-%02u %02u:%02u:%02u,%s%d.%d,%u.%u,%u,%s,%s,%u,%u,0x%04X,%s,%s\r\n",
                 (unsigned int)dt.year, (unsigned int)dt.month, (unsigned int)dt.day,
                 (unsigned int)dt.hour, (unsigned int)dt.min, (unsigned int)dt.sec,
                 (msg->temp_x10 < 0) ? "-" : "",
                 (int)(abs_t / 10), (int)(abs_t % 10),
                 (unsigned int)(msg->humi_x10 / 10U), (unsigned int)(msg->humi_x10 % 10U),
                 (unsigned int)msg->sensor_valid,
                 (msg->ctrl_mode == CTRL_MODE_MANUAL) ? "MANUAL" : "AUTO",
                 FanStateCsvStr(msg->fan_state),
                 (unsigned int)msg->target_rpm,
                 (unsigned int)msg->actual_rpm,
                 (unsigned int)msg->fault_mask,
                 evt_str,
                 rst_str);

  return Bsp_SdAppendLine(s_csv_path, k_csv_header, s_csv_line);
}

/**
 * @brief  丢弃队列中积压的陈旧日志（用于确认无卡或写盘错误退避时防止队列长期满溢）
 */
static void DrainStaleQueue(void)
{
  LogMsg_t dummy;

  if (logQueueHandle == NULL)
  {
    return;
  }

  while (osMessageQueueGet(logQueueHandle, &dummy, NULL, 0U) == osOK)
  {
    __atomic_fetch_add(&s_drop_cnt, 1UL, __ATOMIC_RELAXED);
  }
}

void AppLog_PostEvent(LogEvent_t evt, const char *tag)
{
  AppState_t snap;
  LogMsg_t msg;
  const char *src_tag;

  /* 严禁在中断中调用，调度器未启动或队列未创建时安全返回 */
  if ((__get_IPSR() != 0U) || (osKernelGetState() != osKernelRunning) || (logQueueHandle == NULL))
  {
    return;
  }

  AppData_GetSnapshot(&snap);
  memset(&msg, 0, sizeof(msg));

  msg.rtc_unix = snap.rtc_unix_ts;
  msg.temp_x10 = snap.temp_x10;
  msg.humi_x10 = snap.humi_x10;
  msg.target_rpm = snap.active_target_rpm;
  msg.actual_rpm = snap.actual_rpm;
  msg.fault_mask = snap.fault_mask;
  msg.sensor_valid = snap.sensor_valid;
  msg.ctrl_mode = snap.ctrl_mode;
  msg.fan_state = snap.fan_state;
  msg.reset_reason = (uint8_t)snap.reset_reason;
  msg.event_type = (uint8_t)evt;

  src_tag = ((tag != NULL) && (tag[0] != '\0')) ? tag : DefaultEventTag(evt);
  (void)strncpy(msg.tag, src_tag, sizeof(msg.tag) - 1U);
  msg.tag[sizeof(msg.tag) - 1U] = '\0';

  /* 严格采用 timeout = 0 非阻塞入队，队满丢弃并统计，绝不拖慢业务任务 */
  if (osMessageQueuePut(logQueueHandle, &msg, 0U, 0U) == osOK)
  {
    __atomic_fetch_add(&s_posted_cnt, 1UL, __ATOMIC_RELAXED);
  }
  else
  {
    __atomic_fetch_add(&s_drop_cnt, 1UL, __ATOMIC_RELAXED);
  }
}

AppErr_t AppLog_SuspendAndFlush(uint32_t timeout_ms)
{
  uint32_t start_tick = osKernelGetTickCount();

  __atomic_store_n(&s_suspend_req, 1U, __ATOMIC_RELEASE);

  /* 等待期间由 defaultTask 按 5 核心任务心跳照常监督喂狗，此处严禁无条件越权喂狗 */
  while (__atomic_load_n(&s_suspended, __ATOMIC_ACQUIRE) == 0U)
  {
    if ((osKernelGetTickCount() - start_tick) >= timeout_ms)
    {
      /* 超时回滚挂起请求，防止 LogTask 稍后醒来永久停留在 SUSPEND 态 */
      __atomic_store_n(&s_suspend_req, 0U, __ATOMIC_RELEASE);
      return APP_ERR_TIMEOUT;
    }
    (void)osDelay(20U);
  }

  return APP_OK;
}

void AppLog_Resume(void)
{
  __atomic_store_n(&s_suspend_req, 0U, __ATOMIC_RELEASE);
}

void AppLog_GetStats(AppLogStats_t *out)
{
  if (out == NULL)
  {
    return;
  }

  out->sd_state = __atomic_load_n(&s_sd_state, __ATOMIC_ACQUIRE);
  out->posted_cnt = __atomic_load_n(&s_posted_cnt, __ATOMIC_RELAXED);
  out->written_cnt = __atomic_load_n(&s_written_cnt, __ATOMIC_RELAXED);
  out->drop_cnt = __atomic_load_n(&s_drop_cnt, __ATOMIC_RELAXED);
  out->queued_now = (logQueueHandle != NULL) ? (uint32_t)osMessageQueueGetCount(logQueueHandle)
                                             : 0UL;
  Bsp_SdGetDiag(&out->sd_diag);
}

const char *AppLog_StateStr(LogSdState_t state)
{
  switch (state)
  {
    case LOG_SD_NO_CARD:
      return "NO_CARD";
    case LOG_SD_READY:
      return "READY";
    case LOG_SD_ERR_WAIT:
      return "ERR_WAIT";
    case LOG_SD_SUSPEND:
      return "SUSPEND";
    default:
      return "UNKNOWN";
  }
}

void App_LogTask(void)
{
  LogSdState_t state = LOG_SD_NO_CARD;
  uint8_t debounce_cnt = 0U;
  uint8_t no_card_reported = 0U;
  uint32_t err_start_tick = 0UL;

  /* 开机初始先按物理在位引脚判定是否未插卡；若卡已在位则保留队列中的 BOOT 事件等待 500 ms 去抖后写入 */
  if (Bsp_SdIsInserted() == 0U)
  {
    AppData_UpdateTfReady(0U);
    (void)AppData_UpdateFaultBit(FAULT_TF_ERROR, 1U);
    no_card_reported = 1U;
  }

  for (;;)
  {
    /* 1. 响应来自 OTA / 低功耗的挂起请求：先排空待写日志（若已挂载），再由本任务单线程卸载 TF 卡 */
    if (__atomic_load_n(&s_suspend_req, __ATOMIC_ACQUIRE) != 0U)
    {
      if (state == LOG_SD_READY)
      {
        while ((logQueueHandle != NULL) &&
               (osMessageQueueGet(logQueueHandle, &s_rx_msg, NULL, 0U) == osOK))
        {
          if (WriteMsgToCard(&s_rx_msg) == APP_OK)
          {
            __atomic_fetch_add(&s_written_cnt, 1UL, __ATOMIC_RELAXED);
          }
          else
          {
            break;
          }
        }
        Bsp_SdUnmount();
        AppData_UpdateTfReady(0U);
      }

      state = LOG_SD_SUSPEND;
      __atomic_store_n(&s_sd_state, (uint8_t)state, __ATOMIC_RELEASE);
      __atomic_store_n(&s_suspended, 1U, __ATOMIC_RELEASE);

      while (__atomic_load_n(&s_suspend_req, __ATOMIC_ACQUIRE) != 0U)
      {
        (void)osDelay(50U);
      }

      /* 解除挂起后回到 NO_CARD 重新执行去抖与挂载，并清除挂起前残留的手动升级标志 */
      AppOtaSd_ClearRequest();
      __atomic_store_n(&s_suspended, 0U, __ATOMIC_RELEASE);
      debounce_cnt = 0U;
      state = LOG_SD_NO_CARD;
      __atomic_store_n(&s_sd_state, (uint8_t)state, __ATOMIC_RELEASE);
      continue;
    }

    __atomic_store_n(&s_sd_state, (uint8_t)state, __ATOMIC_RELEASE);

    /* 2. 三态主状态机：NO_CARD <-> READY <-> ERR_WAIT */
    switch (state)
    {
      case LOG_SD_NO_CARD:
      {
        if (Bsp_SdIsInserted() != 0U)
        {
          debounce_cnt++;
          if (debounce_cnt >= LOG_DEBOUNCE_TICKS)
          {
            debounce_cnt = 0U;
            if (Bsp_SdMount() == APP_OK)
            {
              BspSdDiag_t diag;
              Bsp_SdGetDiag(&diag);
              AppData_UpdateTfReady(1U);
              (void)AppData_UpdateFaultBit(FAULT_TF_ERROR, 0U);
              no_card_reported = 0U;
              state = LOG_SD_READY;
              __atomic_store_n(&s_sd_state, (uint8_t)state, __ATOMIC_RELEASE);
              Bsp_CliPrintf("[LOG] TF card mounted (%lu MB total, %lu MB free, dir=%s)\r\n",
                            (unsigned long)diag.capacity_mb,
                            (unsigned long)diag.free_mb,
                            (Bsp_SdHasLogsDir() != 0U) ? "0:/logs" : "0:/");

              /* 挂载就绪后自动静默扫描 0:/ota/app.bin（无文件或与 Slot A 摘要一致时自动跳过） */
              (void)AppOtaSd_CheckAndApply(0U, 0U);
            }
            else
            {
              BspSdDiag_t diag;
              Bsp_SdGetDiag(&diag);
              AppData_UpdateTfReady(0U);
              (void)AppData_UpdateFaultBit(FAULT_TF_ERROR, 1U);
              err_start_tick = osKernelGetTickCount();
              state = LOG_SD_ERR_WAIT;
              Bsp_CliPrintf("[LOG] WARN: TF mount failed (FR=%u), retry in 5s\r\n",
                            (unsigned int)diag.last_fresult);
            }
          }
        }
        else
        {
          debounce_cnt = 0U;
          if (no_card_reported == 0U)
          {
            no_card_reported = 1U;
            AppData_UpdateTfReady(0U);
            (void)AppData_UpdateFaultBit(FAULT_TF_ERROR, 1U);
            Bsp_CliPrintf("[LOG] No TF card detected (PD3=HIGH).\r\n");
          }
          DrainStaleQueue();
        }
        (void)osDelay(LOG_POLL_NOCARD_MS);
        break;
      }

      case LOG_SD_READY:
      {
        if (Bsp_SdIsInserted() == 0U)
        {
          AppOtaSd_ClearRequest();
          Bsp_SdUnmount();
          AppData_UpdateTfReady(0U);
          (void)AppData_UpdateFaultBit(FAULT_TF_ERROR, 1U);
          no_card_reported = 1U;
          debounce_cnt = 0U;
          state = LOG_SD_NO_CARD;
          Bsp_CliPrintf("[LOG] TF card removed (unmounted cleanly).\r\n");
          break;
        }

        /* 响应来自 CLI 'ota sd [force]' 的手动离线升级触发，单线程安全访问 FatFs */
        {
          uint8_t sd_req = AppOtaSd_ConsumeRequest();
          if (sd_req != 0U)
          {
            (void)AppOtaSd_CheckAndApply(1U, (sd_req == 2U) ? 1U : 0U);
          }
        }

        if ((logQueueHandle != NULL) &&
            (osMessageQueueGet(logQueueHandle, &s_rx_msg, NULL, LOG_QUEUE_WAIT_MS) == osOK))
        {
          /* 收到待写事件后再核验一次在位引脚，防止等待期间拔卡 */
          if (Bsp_SdIsInserted() == 0U)
          {
            Bsp_SdUnmount();
            AppData_UpdateTfReady(0U);
            (void)AppData_UpdateFaultBit(FAULT_TF_ERROR, 1U);
            no_card_reported = 1U;
            debounce_cnt = 0U;
            state = LOG_SD_NO_CARD;
            Bsp_CliPrintf("[LOG] TF card removed before write.\r\n");
          }
          else if (WriteMsgToCard(&s_rx_msg) == APP_OK)
          {
            __atomic_fetch_add(&s_written_cnt, 1UL, __ATOMIC_RELAXED);
          }
          else
          {
            BspSdDiag_t diag;
            Bsp_SdGetDiag(&diag);
            Bsp_SdUnmount();
            AppData_UpdateTfReady(0U);
            (void)AppData_UpdateFaultBit(FAULT_TF_ERROR, 1U);
            err_start_tick = osKernelGetTickCount();
            state = LOG_SD_ERR_WAIT;
            Bsp_CliPrintf("[LOG] ERR: TF write failed (FR=%u), retry in 5s\r\n",
                          (unsigned int)diag.last_fresult);
          }
        }
        break;
      }

      case LOG_SD_ERR_WAIT:
      default:
      {
        DrainStaleQueue();
        if (Bsp_SdIsInserted() == 0U)
        {
          debounce_cnt = 0U;
          no_card_reported = 1U;
          state = LOG_SD_NO_CARD;
          Bsp_CliPrintf("[LOG] TF card removed during backoff.\r\n");
        }
        else if ((osKernelGetTickCount() - err_start_tick) >= LOG_ERR_BACKOFF_MS)
        {
          debounce_cnt = LOG_DEBOUNCE_TICKS - 1U;
          state = LOG_SD_NO_CARD;
        }
        else
        {
          (void)osDelay(LOG_ERR_STEP_MS);
        }
        break;
      }
    }
  }
}
