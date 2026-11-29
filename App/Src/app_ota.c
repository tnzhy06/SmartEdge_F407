/**
 * @file    app_ota.c
 * @brief   IAP / OTA 固件升级安全切换钩子实现（EXT-OTA-002）
 * @date    2026-11-29
 * @note    单工程模式下软复位后将在开机横幅打印 RTC_BKP_DR2 标志验证结果并自动清除，
 *          同时投递 BOOT_OTA 启动日志验证完整交接闭环
 */

#include "app_ota.h"
#include "app_cfg.h"
#include "app_data.h"
#include "app_logger.h"
#include "bsp_sys.h"
#include "bsp_uart_cli.h"
#include "cmsis_os.h"
#include "stm32f4xx_hal.h"

/** @brief OTA 复位前停扇等待、TF 日志排空与串口冲刷延时（单位：ms） */
#define OTA_FAN_STOP_WAIT_MS  300U
#define OTA_LOG_FLUSH_TMO_MS  2000U
#define OTA_CLI_DRAIN_WAIT_MS 60U

uint8_t AppOta_ConsumeBootFlag(void)
{
  if (Bsp_BkpRead(RTC_BKP_DR2) == OTA_REQ_MAGIC)
  {
    Bsp_BkpWrite(RTC_BKP_DR2, 0UL);
    return 1U;
  }
  return 0U;
}

void App_OtaRequestUpgrade(void)
{
  Bsp_CliPrintf("[OTA] Upgrade entry triggered: stopping fan & flushing storage...\r\n");

  /* 1. 切换手动模式并请求停风扇，留出 300 ms 确保 CAN1 停机帧送达执行节点 */
  (void)AppCtrl_SetMode(CTRL_MODE_MANUAL);
  (void)AppCtrl_SetManualRun(0U, 0U);
  (void)osDelay(OTA_FAN_STOP_WAIT_MS);

  /* 2. 先将未落盘的脏配置刷入 Sector 11（干净时不擦写，且 CFG_SAVE 日志可在卸载 TF 前一并落盘） */
  if (AppCfg_FlushIfDirty() != APP_OK)
  {
    Bsp_CliPrintf("[OTA] WARN: Dirty config flush failed, proceeding.\r\n");
  }

  /* 3. 投递 OTA 事件日志并等待 LogTask 排空队列后单线程安全卸载 TF 卡（2000 ms 上限） */
  AppLog_PostEvent(LOG_EVT_OTA, "OTA_REQ");
  if (AppLog_SuspendAndFlush(OTA_LOG_FLUSH_TMO_MS) != APP_OK)
  {
    Bsp_CliPrintf("[OTA] WARN: TF flush/unmount timed out, proceeding.\r\n");
  }

  /* 4. 写入 RTC_BKP_DR2 升级请求标志并触发软复位（后续 Bootloader 读到此魔数即进入刷机流程） */
  Bsp_BkpWrite(RTC_BKP_DR2, OTA_REQ_MAGIC);
  Bsp_CliPrintf("[OTA] RTC_BKP_DR2=0x%08lX written, resetting via NVIC_SystemReset()...\r\n",
                (unsigned long)OTA_REQ_MAGIC);
  (void)osDelay(OTA_CLI_DRAIN_WAIT_MS);
  Bsp_SysSoftReset();
}
