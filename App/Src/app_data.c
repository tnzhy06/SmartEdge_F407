/**
 * @file    app_data.c
 * @brief   全局系统状态中心（g_sys）、控制参数校验与趋势缓存线程安全实现
 * @date    2026-11-27
 * @note    严格遵守短持锁铁律：所有 AppCfg_* 与外设调用均安排在 UnlockState() 之后执行，
 *          彻底杜绝互斥锁重入死锁或持锁执行阻塞 IO
 */

#include "app_data.h"
#include "app_control.h"
#include "app_logger.h"
#include "bsp_st7789.h"
#include "cmsis_os.h"
#include <stddef.h>
#include <string.h>

/** @brief CubeMX 在 Core/Src/freertos.c 中创建的全局互斥锁句柄 */
extern osMutexId_t sysMutexHandle;

/** @brief 全局系统共享状态实例（位于默认主 RAM） */
static AppState_t g_sys;

/** @brief 历史趋势环形数组（放置于 64 KB CCMRAM，仅 CPU 访问，严禁 DMA） */
static TrendRing_t g_trend __attribute__((section(".ccmram")));

/**
 * @brief  获取全局状态互斥锁（仅在调度器运行后实际加锁）
 */
static void LockState(void)
{
  if ((osKernelGetState() == osKernelRunning) && (sysMutexHandle != NULL))
  {
    (void)osMutexAcquire(sysMutexHandle, osWaitForever);
  }
}

/**
 * @brief  释放全局状态互斥锁
 */
static void UnlockState(void)
{
  if ((osKernelGetState() == osKernelRunning) && (sysMutexHandle != NULL))
  {
    (void)osMutexRelease(sysMutexHandle);
  }
}

/**
 * @brief  将当前控制运行参数同步到持久化配置缓存（必须在已解锁状态下调用）
 */
static void SyncConfigFromSnapshot(void)
{
  int16_t t_start;
  int16_t t_stop;
  uint16_t man_rpm;
  uint8_t bl_pct;

  LockState();
  t_start = g_sys.temp_start_x10;
  t_stop = g_sys.temp_stop_x10;
  man_rpm = g_sys.manual_target_rpm;
  bl_pct = g_sys.backlight_pct;
  UnlockState();

  AppCfg_SyncRuntimeParams(t_start, t_stop, man_rpm, bl_pct);
}

void AppData_Init(const AppConfig_t *cfg, ResetReason_t rst, uint16_t hung_mask)
{
  memset(&g_sys, 0, sizeof(g_sys));

  /* 默认链接脚本不对 .ccmram 做启动清零，此处必须显式 memset 归零 */
  memset(&g_trend, 0, sizeof(g_trend));

  /* 先装载安全默认值，若提供了有效掉电配置再覆盖对应可配参数 */
  g_sys.ctrl_mode = CTRL_MODE_AUTO;
  g_sys.fan_state = FAN_STOP;
  g_sys.manual_target_rpm = 1500U;
  g_sys.temp_start_x10 = 300;
  g_sys.temp_stop_x10 = 270;
  g_sys.backlight_pct = 80U;
  g_sys.ipv4_addr = APP_CFG_DEFAULT_STATIC_IP; /* 默认静态 192.168.31.100 */

  if (cfg != NULL)
  {
    g_sys.temp_start_x10 = cfg->temp_start_x10;
    g_sys.temp_stop_x10 = cfg->temp_stop_x10;
    g_sys.manual_target_rpm = cfg->manual_rpm_def;
    g_sys.backlight_pct = cfg->backlight_pct;
    g_sys.ipv4_addr = ((cfg->flags & APP_CFG_FLAG_DHCP) != 0U) ? 0UL : cfg->static_ip;
  }

  g_sys.reset_reason = (uint16_t)rst;
  g_sys.hung_task_mask = hung_mask;
  g_sys.rtc_unix_ts = Bsp_RtcGetUnixTime();
}

void AppData_ApplyConfig(const AppConfig_t *cfg)
{
  uint8_t bl_pct;

  if (cfg == NULL)
  {
    return;
  }

  LockState();
  g_sys.temp_start_x10 = cfg->temp_start_x10;
  g_sys.temp_stop_x10 = cfg->temp_stop_x10;
  g_sys.manual_target_rpm = cfg->manual_rpm_def;
  g_sys.backlight_pct = cfg->backlight_pct;
  g_sys.ipv4_addr = ((cfg->flags & APP_CFG_FLAG_DHCP) != 0U) ? 0UL : cfg->static_ip;
  bl_pct = g_sys.backlight_pct;
  UnlockState();

  Bsp_LcdSetBacklight(bl_pct);
  AppControl_NotifyUpdate();
}

void AppData_GetSnapshot(AppState_t *out)
{
  if (out == NULL)
  {
    return;
  }

  /* 持锁仅做极速内存拷贝（< 5 us），严禁在锁内执行任何阻塞外设 IO */
  LockState();
  memcpy(out, &g_sys, sizeof(AppState_t));
  UnlockState();
}

void AppData_UpdateSensor(int16_t temp_x10, uint16_t humi_x10, uint8_t valid)
{
  LockState();
  g_sys.temp_x10 = temp_x10;
  g_sys.humi_x10 = humi_x10;
  g_sys.sensor_valid = (valid != 0U) ? 1U : 0U;
  UnlockState();
}

void AppData_UpdateCanFeedback(uint16_t actual_rpm, uint16_t active_target_rpm,
                               uint8_t fan_state, uint8_t can_online)
{
  LockState();
  g_sys.actual_rpm = actual_rpm;
  g_sys.active_target_rpm = active_target_rpm;
  g_sys.fan_state = fan_state;
  g_sys.can_online = (can_online != 0U) ? 1U : 0U;
  UnlockState();
}

uint8_t AppData_UpdateFaultBit(FaultBit_t bit, uint8_t active)
{
  uint16_t old_mask;
  uint16_t new_mask;

  LockState();
  old_mask = g_sys.fault_mask;
  if (active != 0U)
  {
    new_mask = (uint16_t)(old_mask | (uint16_t)bit);
  }
  else
  {
    new_mask = (uint16_t)(old_mask & (uint16_t)(~(uint16_t)bit));
  }
  g_sys.fault_mask = new_mask;
  UnlockState();

  /* 传感器故障位恢复由本处投递日志（调用前已更新温湿度）；CAN 故障日志由 ControlTask 在同步反馈状态后统一投递 */
  if ((new_mask != old_mask) && (bit == FAULT_SENSOR_OFFLINE))
  {
    AppLog_PostEvent(LOG_EVT_FAULT, (active != 0U) ? "FAULT_SENS_SET" : "FAULT_SENS_CLR");
  }

  return (new_mask != old_mask) ? 1U : 0U;
}

uint8_t AppData_SetSensorOffline(void)
{
  uint16_t old_mask;
  uint16_t new_mask;

  /* 单锁原子置位 FAULT_SENSOR_OFFLINE 并清零 sensor_valid，兼顾零双锁空隙与 CSV 事件快照准确 */
  LockState();
  old_mask = g_sys.fault_mask;
  new_mask = (uint16_t)(old_mask | (uint16_t)FAULT_SENSOR_OFFLINE);
  g_sys.fault_mask = new_mask;
  g_sys.sensor_valid = 0U;
  g_sys.temp_x10 = 0;
  g_sys.humi_x10 = 0U;
  UnlockState();

  if (new_mask != old_mask)
  {
    AppLog_PostEvent(LOG_EVT_FAULT, "FAULT_SENS_SET");
    return 1U;
  }

  return 0U;
}

void AppData_IncRs485Err(void)
{
  LockState();
  g_sys.rs485_err_cnt++;
  UnlockState();
}

void AppData_IncCanErr(void)
{
  LockState();
  g_sys.can_err_cnt++;
  UnlockState();
}

void AppData_UpdateSystemTick(uint32_t uptime_sec, uint32_t rtc_unix_ts)
{
  LockState();
  g_sys.uptime_sec = uptime_sec;
  g_sys.rtc_unix_ts = rtc_unix_ts;
  UnlockState();
}

void AppData_UpdateRtcTime(uint32_t rtc_unix_ts)
{
  LockState();
  g_sys.rtc_unix_ts = rtc_unix_ts;
  UnlockState();
}

void AppData_UpdateNet(uint8_t link_up, uint32_t ipv4, uint8_t sntp_synced)
{
  LockState();
  g_sys.eth_link_up = (link_up != 0U) ? 1U : 0U;
  g_sys.ipv4_addr = ipv4;
  g_sys.sntp_synced = (sntp_synced != 0U) ? 1U : 0U;
  UnlockState();
}

void AppData_UpdateTfReady(uint8_t ready)
{
  LockState();
  g_sys.tf_ready = (ready != 0U) ? 1U : 0U;
  UnlockState();
}

void AppData_PushTrendPoint(int16_t temp_x10, uint16_t humi_x10, uint16_t rpm)
{
  LockState();
  g_trend.temp_x10[g_trend.write_idx] = temp_x10;
  g_trend.humi_x10[g_trend.write_idx] = humi_x10;
  g_trend.rpm[g_trend.write_idx] = rpm;
  g_trend.write_idx = (uint16_t)((g_trend.write_idx + 1U) % TREND_MAX_POINTS);
  if (g_trend.count < TREND_MAX_POINTS)
  {
    g_trend.count++;
  }
  UnlockState();
}

void AppData_GetTrendCopy(TrendRing_t *out)
{
  if (out == NULL)
  {
    return;
  }

  LockState();
  memcpy(out, &g_trend, sizeof(TrendRing_t));
  UnlockState();
}

AppErr_t AppCtrl_SetMode(uint8_t mode)
{
  uint8_t changed;

  if ((mode != CTRL_MODE_AUTO) && (mode != CTRL_MODE_MANUAL))
  {
    return APP_ERR_PARAM;
  }

  LockState();
  changed = (g_sys.ctrl_mode != mode) ? 1U : 0U;
  g_sys.ctrl_mode = mode;
  UnlockState();

  /* 立即唤醒高优先级 ControlTask 重算状态机并经 CAN1 下发最新指令 */
  AppControl_NotifyUpdate();
  if (changed != 0U)
  {
    AppLog_PostEvent(LOG_EVT_MODE, (mode == CTRL_MODE_MANUAL) ? "MODE_MANUAL" : "MODE_AUTO");
  }
  return APP_OK;
}

AppErr_t AppCtrl_SetManualRun(uint8_t run, uint8_t from_modbus)
{
  if (run > 1U)
  {
    return APP_ERR_PARAM;
  }

  LockState();
  if ((from_modbus != 0U) && (g_sys.ctrl_mode == CTRL_MODE_AUTO))
  {
    UnlockState();
    /* 依据 SRS/SAD：自动模式下拒绝上位机写手动启停（对应 Modbus 异常码 0x04） */
    return APP_ERR_PERM;
  }
  g_sys.manual_run = run;
  UnlockState();

  AppControl_NotifyUpdate();
  return APP_OK;
}

AppErr_t AppCtrl_SetManualRpm(uint16_t rpm)
{
  if ((rpm < APP_FAN_RPM_MIN) || (rpm > APP_FAN_RPM_MAX))
  {
    return APP_ERR_PARAM;
  }

  LockState();
  g_sys.manual_target_rpm = rpm;
  UnlockState();

  AppControl_NotifyUpdate();
  SyncConfigFromSnapshot();
  return APP_OK;
}

AppErr_t AppCtrl_SetThresholds(int16_t start_x10, int16_t stop_x10)
{
  if ((stop_x10 < APP_TEMP_THRESH_MIN_X10) || (start_x10 > APP_TEMP_THRESH_MAX_X10) ||
      (stop_x10 > APP_TEMP_THRESH_MAX_X10) || (start_x10 < APP_TEMP_THRESH_MIN_X10) ||
      ((start_x10 - stop_x10) < APP_TEMP_HYST_MIN_X10))
  {
    return APP_ERR_PARAM;
  }

  LockState();
  g_sys.temp_start_x10 = start_x10;
  g_sys.temp_stop_x10 = stop_x10;
  UnlockState();

  AppControl_NotifyUpdate();
  SyncConfigFromSnapshot();
  return APP_OK;
}

AppErr_t AppCtrl_SetBacklight(uint8_t pct)
{
  if ((pct < APP_BACKLIGHT_MIN_PCT) || (pct > APP_BACKLIGHT_MAX_PCT))
  {
    return APP_ERR_PARAM;
  }

  LockState();
  g_sys.backlight_pct = pct;
  UnlockState();

  /* 解锁后再操作定时器比较寄存器并标记 2 s 防抖写盘 */
  Bsp_LcdSetBacklight(pct);
  SyncConfigFromSnapshot();
  return APP_OK;
}

AppErr_t AppCtrl_ApplyBatch(const AppCtrlBatch_t *batch)
{
  uint8_t eff_mode;
  int16_t eff_start;
  int16_t eff_stop;
  int16_t snap_start;
  int16_t snap_stop;
  uint16_t snap_rpm;
  uint8_t snap_bl;
  uint8_t mode_changed = 0U;
  uint8_t need_ctrl_notify;
  uint8_t need_cfg_sync;

  if (batch == NULL)
  {
    return APP_ERR_PARAM;
  }

  /* 先做与共享状态无关的单字段合法性检验，减少持锁时间 */
  if ((batch->set_mode != 0U) &&
      (batch->mode != CTRL_MODE_AUTO) && (batch->mode != CTRL_MODE_MANUAL))
  {
    return APP_ERR_PARAM;
  }
  if ((batch->set_run != 0U) && (batch->manual_run > 1U))
  {
    return APP_ERR_PARAM;
  }
  if ((batch->set_rpm != 0U) &&
      ((batch->manual_rpm < APP_FAN_RPM_MIN) || (batch->manual_rpm > APP_FAN_RPM_MAX)))
  {
    return APP_ERR_PARAM;
  }
  if ((batch->set_backlight != 0U) &&
      ((batch->backlight_pct < APP_BACKLIGHT_MIN_PCT) ||
       (batch->backlight_pct > APP_BACKLIGHT_MAX_PCT)))
  {
    return APP_ERR_PARAM;
  }

  /* 单次短持 sysMutex：基于实时 g_sys 完成跨字段联合校验并原子写入，彻底消除 TOCTOU 与半写入 */
  LockState();

  eff_mode = (batch->set_mode != 0U) ? batch->mode : g_sys.ctrl_mode;
  if ((batch->set_run != 0U) && (batch->from_modbus != 0U) && (eff_mode == CTRL_MODE_AUTO))
  {
    UnlockState();
    return APP_ERR_PERM;
  }

  eff_start = (batch->set_t_start != 0U) ? batch->temp_start_x10 : g_sys.temp_start_x10;
  eff_stop = (batch->set_t_stop != 0U) ? batch->temp_stop_x10 : g_sys.temp_stop_x10;
  if ((batch->set_t_start != 0U) || (batch->set_t_stop != 0U))
  {
    if ((eff_stop < APP_TEMP_THRESH_MIN_X10) || (eff_stop > APP_TEMP_THRESH_MAX_X10) ||
        (eff_start < APP_TEMP_THRESH_MIN_X10) || (eff_start > APP_TEMP_THRESH_MAX_X10) ||
        ((eff_start - eff_stop) < APP_TEMP_HYST_MIN_X10))
    {
      UnlockState();
      return APP_ERR_PARAM;
    }
  }

  if (batch->set_mode != 0U)
  {
    if (g_sys.ctrl_mode != batch->mode)
    {
      mode_changed = 1U;
    }
    g_sys.ctrl_mode = batch->mode;
  }
  if (batch->set_run != 0U)
  {
    g_sys.manual_run = batch->manual_run;
  }
  if (batch->set_rpm != 0U)
  {
    g_sys.manual_target_rpm = batch->manual_rpm;
  }
  if (batch->set_t_start != 0U)
  {
    g_sys.temp_start_x10 = batch->temp_start_x10;
  }
  if (batch->set_t_stop != 0U)
  {
    g_sys.temp_stop_x10 = batch->temp_stop_x10;
  }
  if (batch->set_backlight != 0U)
  {
    g_sys.backlight_pct = batch->backlight_pct;
  }

  snap_start = g_sys.temp_start_x10;
  snap_stop = g_sys.temp_stop_x10;
  snap_rpm = g_sys.manual_target_rpm;
  snap_bl = g_sys.backlight_pct;
  UnlockState();

  /* 解锁后再执行背光 PWM 更新、ControlTask 唤醒与配置防抖同步 */
  if (batch->set_backlight != 0U)
  {
    Bsp_LcdSetBacklight(snap_bl);
  }

  need_ctrl_notify = (uint8_t)((batch->set_mode != 0U) || (batch->set_run != 0U) ||
                               (batch->set_rpm != 0U) || (batch->set_t_start != 0U) ||
                               (batch->set_t_stop != 0U));
  if (need_ctrl_notify != 0U)
  {
    AppControl_NotifyUpdate();
  }
  if (mode_changed != 0U)
  {
    AppLog_PostEvent(LOG_EVT_MODE, (eff_mode == CTRL_MODE_MANUAL) ? "MODE_MANUAL" : "MODE_AUTO");
  }

  need_cfg_sync = (uint8_t)((batch->set_rpm != 0U) || (batch->set_t_start != 0U) ||
                            (batch->set_t_stop != 0U) || (batch->set_backlight != 0U));
  if (need_cfg_sync != 0U)
  {
    AppCfg_SyncRuntimeParams(snap_start, snap_stop, snap_rpm, snap_bl);
  }

  return APP_OK;
}
