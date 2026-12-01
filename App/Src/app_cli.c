/**
 * @file    app_cli.c
 * @brief   串口调试命令行任务（CliTask）：系统诊断、总线、网络、日志、看门狗与 OTA 命令实现
 * @date    2026-11-30
 * @note    依赖 bsp_uart_cli、bsp_sys、bsp_eth、app_data、app_cfg、app_hmi、app_fansim、
 *          app_net、app_modbus_tcp、app_logger、app_monitor、app_ota 与 FreeRTOS 栈统计接口
 */

#include "app_cli.h"
#include "app_cfg.h"
#include "app_data.h"
#include "app_fansim.h"
#include "app_hmi.h"
#include "app_logger.h"
#include "app_modbus_tcp.h"
#include "app_monitor.h"
#include "app_net.h"
#include "app_ota.h"
#include "app_ota_net.h"
#include "app_ota_sd.h"
#include "bsp_can.h"
#include "bsp_eth.h"
#include "bsp_rs485.h"
#include "bsp_sdcard.h"
#include "bsp_sys.h"
#include "bsp_uart_cli.h"
#include "bsp_wdt.h"
#include "cmsis_os.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/** @brief CubeMX 在 Core/Src/freertos.c 中创建的任务句柄（供栈水位监控） */
extern osThreadId_t defaultTaskHandle;
extern osThreadId_t CliTaskHandle;
extern osThreadId_t HmiTaskHandle;
extern osThreadId_t ControlTaskHandle;
extern osThreadId_t FanSimTaskHandle;
extern osThreadId_t SensorTaskHandle;
extern osThreadId_t NetTaskHandle;
extern osThreadId_t LogTaskHandle;

/** @brief 单行命令最大缓存长度（字节） */
#define CLI_LINE_MAX 128U

/**
 * @brief  将定长十进制数字子串解析为无符号整数（避免引入重型 sscanf）
 * @param[in]  s   起始字符指针
 * @param[in]  len 连续数字字符长度（1..4）
 * @param[out] out 输出解析结果
 * @return uint8_t 1 解析成功，0 含非数字字符
 */
static uint8_t ParseDigits(const char *s, uint8_t len, uint16_t *out)
{
  uint16_t val = 0U;

  if ((s == NULL) || (out == NULL) || (len == 0U))
  {
    return 0U;
  }

  for (uint8_t i = 0U; i < len; i++)
  {
    if ((s[i] < '0') || (s[i] > '9'))
    {
      return 0U;
    }
    val = (uint16_t)((val * 10U) + (uint16_t)(s[i] - '0'));
  }

  *out = val;
  return 1U;
}

/**
 * @brief  严格解析点分十进制 IPv4 字符串（a.b.c.d，每段 0..255）为网络字节序 uint32_t
 * @param[in]  s      待解析字符串首地址
 * @param[out] out_ip 输出网络字节序 IPv4 地址
 * @return uint8_t    1 解析成功，0 格式或数值非法
 */
static uint8_t ParseIpv4(const char *s, uint32_t *out_ip)
{
  uint32_t octets[4] = {0UL, 0UL, 0UL, 0UL};
  const char *p = s;

  if ((s == NULL) || (out_ip == NULL))
  {
    return 0U;
  }

  for (uint8_t idx = 0U; idx < 4U; idx++)
  {
    uint32_t val = 0UL;
    uint8_t digits = 0U;

    while ((*p >= '0') && (*p <= '9'))
    {
      val = (val * 10UL) + (uint32_t)(*p - '0');
      if (val > 255UL)
      {
        return 0U;
      }
      p++;
      digits++;
    }
    if (digits == 0U)
    {
      return 0U;
    }
    octets[idx] = val;

    if (idx < 3U)
    {
      if (*p != '.')
      {
        return 0U;
      }
      p++;
    }
  }

  if (*p != '\0')
  {
    return 0U;
  }

  *out_ip = APP_CFG_IPV4(octets[0], octets[1], octets[2], octets[3]);
  return 1U;
}

/**
 * @brief  处理 "help" 命令：打印 M4 阶段可用命令清单
 */
static void CmdHelp(void)
{
  Bsp_CliPrintf("Available commands (M5 Full System):\r\n");
  Bsp_CliPrintf("  help                              - Show this help\r\n");
  Bsp_CliPrintf("  status                            - Show sensor/CAN/NET/TF/WDT/RTOS status\r\n");
  Bsp_CliPrintf("  bus                               - Show CAN1/CAN2 & RS-485 hardware regs\r\n");
  Bsp_CliPrintf("  net [status]                      - Show ETH PHY/IP/Modbus TCP/SNTP diag\r\n");
  Bsp_CliPrintf("  net mode static|dhcp              - Switch IP mode & auto-save\r\n");
  Bsp_CliPrintf("  net ip <ip> <mask> <gw>           - Set static IPv4/Mask/GW & auto-save\r\n");
  Bsp_CliPrintf("  net ntp <ip|auto>                 - Set custom NTP IP or public DNS pool\r\n");
  Bsp_CliPrintf("  sntp sync                         - Trigger immediate SNTP time sync\r\n");
  Bsp_CliPrintf("  log [status|test]                 - Show TF/FatFs stats or post test log\r\n");
  Bsp_CliPrintf("  fault stall on|off                - Inject/clear CAN2 fan stall fault\r\n");
  Bsp_CliPrintf("  fault timeout on|off              - Inject/clear CAN2 cmd ACK timeout\r\n");
  Bsp_CliPrintf("  fault offline on|off              - Inject/clear CAN2 node offline fault\r\n");
  Bsp_CliPrintf("  fault clear                       - Clear all injected CAN faults\r\n");
  Bsp_CliPrintf("  wdt [status]                      - Show IWDG armed state & 5-task HB mask\r\n");
  Bsp_CliPrintf("  wdt hang <control|fansim|sensor|net|hmi|monitor> - Inject task hang (~4s IWDG)\r\n");
  Bsp_CliPrintf("  rtc set YYYY-MM-DD HH:MM:SS       - Set RTC date & time\r\n");
  Bsp_CliPrintf("  bl <10..100>                      - Set LCD backlight brightness (%%)\r\n");
  Bsp_CliPrintf("  touch cal                         - Launch 4-point touch calibration\r\n");
  Bsp_CliPrintf("  cfg save                          - Flush config to Sector 11 now\r\n");
  Bsp_CliPrintf("  cfg reset                         - Restore default config & save\r\n");
  Bsp_CliPrintf("  ota [status|confirm|sd|enter]     - OTA status, confirm, SD upgrade, Boot\r\n");
  Bsp_CliPrintf("  reboot                            - Trigger software reset (SW)\r\n");
}

/**
 * @brief  处理 "status" 命令：打印复位原因、RTC、温湿度、CAN/控制状态、网络、HMI 内存与 7 任务栈水位
 */
static void CmdStatus(void)
{
  AppState_t snap;
  AppNetStatus_t net_st;
  AppHmiMemStats_t lv_mem;
  AppLogStats_t log_st;
  BspDateTime_t dt = {0};
  AppErr_t rtc_err;
  char hung_str[32];
  uint32_t mon_wm = 0U;
  uint32_t cli_wm = 0U;
  uint32_t hmi_wm = 0U;
  uint32_t ctrl_wm = 0U;
  uint32_t sim_wm = 0U;
  uint32_t sens_wm = 0U;
  uint32_t net_wm = 0U;
  uint32_t log_wm = 0U;
  int16_t abs_t;

  AppData_GetSnapshot(&snap);
  AppNet_GetStatus(&net_st);
  AppHmi_GetMemStats(&lv_mem);
  AppLog_GetStats(&log_st);
  rtc_err = Bsp_RtcGetDateTime(&dt);

  /* 读取任务剩余最小栈空间（单位：Words，乘 4 为 Bytes），便于验证栈预算是否充裕 */
  if (defaultTaskHandle != NULL)
  {
    mon_wm = (uint32_t)uxTaskGetStackHighWaterMark((TaskHandle_t)defaultTaskHandle);
  }
  if (CliTaskHandle != NULL)
  {
    cli_wm = (uint32_t)uxTaskGetStackHighWaterMark((TaskHandle_t)CliTaskHandle);
  }
  if (HmiTaskHandle != NULL)
  {
    hmi_wm = (uint32_t)uxTaskGetStackHighWaterMark((TaskHandle_t)HmiTaskHandle);
  }
  if (ControlTaskHandle != NULL)
  {
    ctrl_wm = (uint32_t)uxTaskGetStackHighWaterMark((TaskHandle_t)ControlTaskHandle);
  }
  if (FanSimTaskHandle != NULL)
  {
    sim_wm = (uint32_t)uxTaskGetStackHighWaterMark((TaskHandle_t)FanSimTaskHandle);
  }
  if (SensorTaskHandle != NULL)
  {
    sens_wm = (uint32_t)uxTaskGetStackHighWaterMark((TaskHandle_t)SensorTaskHandle);
  }
  if (NetTaskHandle != NULL)
  {
    net_wm = (uint32_t)uxTaskGetStackHighWaterMark((TaskHandle_t)NetTaskHandle);
  }
  if (LogTaskHandle != NULL)
  {
    log_wm = (uint32_t)uxTaskGetStackHighWaterMark((TaskHandle_t)LogTaskHandle);
  }

  abs_t = (snap.temp_x10 < 0) ? (int16_t)(-snap.temp_x10) : snap.temp_x10;

  Bsp_CliPrintf("---- SmartEdge_F407 Status (M5) ----\r\n");
  Bsp_CliPrintf(" Reset   : %s (code=%u, hung=0x%02X [%s])\r\n",
                Bsp_SysResetReasonStr((ResetReason_t)snap.reset_reason),
                (unsigned int)snap.reset_reason,
                (unsigned int)snap.hung_task_mask,
                AppMonitor_HungMaskStr(snap.hung_task_mask, hung_str, (uint16_t)sizeof(hung_str)));
  Bsp_CliPrintf(" Uptime  : %lu s\r\n", (unsigned long)snap.uptime_sec);
  if (rtc_err == APP_OK)
  {
    Bsp_CliPrintf(" RTC     : %04u-%02u-%02u %02u:%02u:%02u (%s, unix=%lu)\r\n",
                  (unsigned int)dt.year, (unsigned int)dt.month, (unsigned int)dt.day,
                  (unsigned int)dt.hour, (unsigned int)dt.min, (unsigned int)dt.sec,
                  (Bsp_RtcIsInitialized() != 0U) ? "CALIBRATED" : "DEFAULT",
                  (unsigned long)Bsp_RtcGetUnixTime());
  }
  else
  {
    Bsp_CliPrintf(" RTC     : READ_ERR (%d)\r\n", (int)rtc_err);
  }
  if (snap.sensor_valid != 0U)
  {
    Bsp_CliPrintf(" Sensor  : Valid=1 | T=%s%d.%d C | RH=%u.%u %% | RS485Err=%lu\r\n",
                  (snap.temp_x10 < 0) ? "-" : "",
                  (int)(abs_t / 10), (int)(abs_t % 10),
                  (unsigned int)(snap.humi_x10 / 10U), (unsigned int)(snap.humi_x10 % 10U),
                  (unsigned long)snap.rs485_err_cnt);
  }
  else
  {
    Bsp_CliPrintf(" Sensor  : Valid=0 | T=--.- C | RH=--.- %% | RS485Err=%lu\r\n",
                  (unsigned long)snap.rs485_err_cnt);
  }
  Bsp_CliPrintf(" Ctrl    : Mode=%s | FanSt=%u | ManRun=%u | Tgt=%u | Act=%u RPM\r\n",
                (snap.ctrl_mode == CTRL_MODE_MANUAL) ? "MAN" : "AUTO",
                (unsigned int)snap.fan_state,
                (unsigned int)snap.manual_run,
                (unsigned int)snap.active_target_rpm,
                (unsigned int)snap.actual_rpm);
  Bsp_CliPrintf(" CAN     : Online=%u | Fault=0x%04X | CanErr=%lu | Inj=0x%02X\r\n",
                (unsigned int)snap.can_online,
                (unsigned int)snap.fault_mask,
                (unsigned long)snap.can_err_cnt,
                (unsigned int)AppFanSim_GetInjectMask());
  Bsp_CliPrintf(" Net     : Link=%s | Mode=%s | IP=%u.%u.%u.%u | NTP=%s | Cli=%u\r\n",
                Bsp_EthLinkModeStr((BspEthLinkMode_t)net_st.link_mode),
                (net_st.use_dhcp != 0U) ? "DHCP" : "STATIC",
                (unsigned int)(snap.ipv4_addr & 0xFFU),
                (unsigned int)((snap.ipv4_addr >> 8) & 0xFFU),
                (unsigned int)((snap.ipv4_addr >> 16) & 0xFFU),
                (unsigned int)((snap.ipv4_addr >> 24) & 0xFFU),
                (snap.sntp_synced != 0U) ? "OK" : "WAIT",
                (unsigned int)net_st.active_clients);
  Bsp_CliPrintf(" TF Log  : State=%s | Ins=%u Mnt=%u | Wr=%lu Drop=%lu Q=%lu | File=%s\r\n",
                AppLog_StateStr((LogSdState_t)log_st.sd_state),
                (unsigned int)log_st.sd_diag.inserted,
                (unsigned int)log_st.sd_diag.mounted,
                (unsigned long)log_st.written_cnt,
                (unsigned long)log_st.drop_cnt,
                (unsigned long)log_st.queued_now,
                (log_st.sd_diag.cur_file[0] != '\0') ? log_st.sd_diag.cur_file : "-");
  Bsp_CliPrintf(" WDT     : Armed=%u | LastHB=0x%02lX/0x%02X\r\n",
                (unsigned int)Bsp_WdtIsStarted(),
                (unsigned long)AppMonitor_GetLastHbMask(),
                (unsigned int)HB_MASK_ALL);
  Bsp_CliPrintf(" Config  : Src=%s | T_ON=%d.%d C | T_OFF=%d.%d C | BL=%u%% | Cal=%u\r\n",
                (AppCfg_IsLoadedFromFlash() != 0U) ? "Sector11" : "DEFAULT",
                (int)(snap.temp_start_x10 / 10), (int)(snap.temp_start_x10 % 10),
                (int)(snap.temp_stop_x10 / 10), (int)(snap.temp_stop_x10 % 10),
                (unsigned int)snap.backlight_pct,
                (unsigned int)AppCfg_IsTouchCalibrated());
  Bsp_CliPrintf(" GPIO    : LED2=%u | KEY(PA0)=%u | FLASH_CS(PA4)=%u | SD_DET(PD3)=%u\r\n",
                (unsigned int)Bsp_LedIsOn(),
                (unsigned int)Bsp_KeyIsPressed(),
                (unsigned int)Bsp_FlashGuardIsHigh(),
                (unsigned int)Bsp_SdIsInserted());
  Bsp_CliPrintf(" LVGLMem : Used=%u%% | Free=%lu/%lu B | MaxUsed=%lu B (CCMRAM)\r\n",
                (unsigned int)lv_mem.used_pct,
                (unsigned long)lv_mem.free_bytes,
                (unsigned long)lv_mem.total_bytes,
                (unsigned long)lv_mem.max_used);
  Bsp_CliPrintf(" RTOS    : FreeHeap=%lu B (MinEver=%lu B)\r\n",
                (unsigned long)xPortGetFreeHeapSize(),
                (unsigned long)xPortGetMinimumEverFreeHeapSize());
  Bsp_CliPrintf(" StackWM : Mon=%lu | Cli=%lu | Hmi=%lu | Ctrl=%lu | Sim=%lu | Sens=%lu | Net=%lu | Log=%lu W\r\n",
                (unsigned long)mon_wm, (unsigned long)cli_wm, (unsigned long)hmi_wm,
                (unsigned long)ctrl_wm, (unsigned long)sim_wm, (unsigned long)sens_wm,
                (unsigned long)net_wm, (unsigned long)log_wm);
}

/**
 * @brief  处理 "bus" 命令：打印 CAN1/CAN2 硬件寄存器（TEC/REC/LEC/RX电平）与 RS-485 底层统计
 */
static void CmdBusDiag(void)
{
  BspCanChDiag_t c1;
  BspCanChDiag_t c2;
  BspRs485Diag_t r485;

  Bsp_CanGetDiag(&c1, &c2);
  Bsp_Rs485GetDiag(&r485);

  Bsp_CliPrintf("---- Hardware Bus Diag (CAN & RS-485) ----\r\n");
  Bsp_CliPrintf(" CAN1 : ESR=0x%08lX (TEC=%lu REC=%lu LEC=%lu BOFF=%lu) RXPin=%lu MSR=0x%04lX TSR=0x%08lX\r\n",
                (unsigned long)c1.esr,
                (unsigned long)((c1.esr >> 16U) & 0xFFUL),
                (unsigned long)((c1.esr >> 24U) & 0xFFUL),
                (unsigned long)((c1.esr >> 4U) & 0x07UL),
                (unsigned long)((c1.esr >> 2U) & 0x01UL),
                (unsigned long)((c1.msr >> 11U) & 0x01UL),
                (unsigned long)(c1.msr & 0xFFFFUL),
                (unsigned long)c1.tsr);
  Bsp_CliPrintf("        TxOK=%lu TxErr=%lu RxIRQ=%lu Drop=%lu\r\n",
                (unsigned long)c1.tx_ok_cnt, (unsigned long)c1.tx_err_cnt,
                (unsigned long)c1.rx_irq_cnt, (unsigned long)Bsp_CanGetRxDropCount());
  Bsp_CliPrintf(" CAN2 : ESR=0x%08lX (TEC=%lu REC=%lu LEC=%lu BOFF=%lu) RXPin=%lu MSR=0x%04lX TSR=0x%08lX\r\n",
                (unsigned long)c2.esr,
                (unsigned long)((c2.esr >> 16U) & 0xFFUL),
                (unsigned long)((c2.esr >> 24U) & 0xFFUL),
                (unsigned long)((c2.esr >> 4U) & 0x07UL),
                (unsigned long)((c2.esr >> 2U) & 0x01UL),
                (unsigned long)((c2.msr >> 11U) & 0x01UL),
                (unsigned long)(c2.msr & 0xFFFFUL),
                (unsigned long)c2.tsr);
  Bsp_CliPrintf("        TxOK=%lu TxErr=%lu RxIRQ=%lu\r\n",
                (unsigned long)c2.tx_ok_cnt, (unsigned long)c2.tx_err_cnt,
                (unsigned long)c2.rx_irq_cnt);
  Bsp_CliPrintf(" RS485: TxTC=%lu RxEvt=%lu ErrIRQ=%lu UartErr=0x%lX Ret=%ld RXPin(PD6)=%u Len=%u\r\n",
                (unsigned long)r485.tx_cplt_cnt, (unsigned long)r485.rx_evt_cnt,
                (unsigned long)r485.err_irq_cnt, (unsigned long)r485.last_uart_er,
                (long)r485.last_ret, (unsigned int)r485.rx_pin_level,
                (unsigned int)r485.last_rx_len);
  if (r485.last_rx_len > 0U)
  {
    char hex_buf[64];
    size_t pos = 0U;
    uint16_t n = (r485.last_rx_len > 16U) ? 16U : r485.last_rx_len;

    for (uint16_t i = 0U; (i < n) && (pos < (sizeof(hex_buf) - 1U)); i++)
    {
      int wrote = snprintf(hex_buf + pos, sizeof(hex_buf) - pos, " %02X",
                           (unsigned int)r485.last_rx[i]);
      if (wrote > 0)
      {
        pos += (size_t)wrote;
      }
    }
    hex_buf[sizeof(hex_buf) - 1U] = '\0';
    Bsp_CliPrintf("        LastRX:%s\r\n", hex_buf);
  }
}

/**
 * @brief  打印 ETH PHY/MAC 底层寄存器、LwIP IP/DNS、Modbus TCP、OTA TCP 与 SNTP 状态
 */
static void PrintNetDiag(void)
{
  BspEthDiag_t eth;
  AppNetStatus_t net;
  ModbusTcpStats_t mb;
  OtaNetStats_t ota_net;

  Bsp_EthGetDiag(&eth);
  AppNet_GetStatus(&net);
  ModbusTcp_GetStats(&mb);
  AppOtaNet_GetStats(&ota_net);

  Bsp_CliPrintf("---- Network & Ethernet Diag (M4) ----\r\n");
  Bsp_CliPrintf(" PHY    : Ready=%u Addr=%u ID1=0x%04X Link=%s PA4=%u\r\n",
                (unsigned int)eth.phy_ready, (unsigned int)eth.phy_addr,
                (unsigned int)eth.id1,
                Bsp_EthLinkModeStr((BspEthLinkMode_t)eth.link_mode),
                (unsigned int)eth.pa4_high);
  Bsp_CliPrintf("          BCR=0x%04X BSR=0x%04X SCSR=0x%04X MACRun=%u gState=%lu Err=0x%lX\r\n",
                (unsigned int)eth.bcr, (unsigned int)eth.bsr, (unsigned int)eth.scsr,
                (unsigned int)eth.mac_started, (unsigned long)eth.eth_gstate,
                (unsigned long)eth.eth_err_code);
  Bsp_CliPrintf(" IPv4   : Mode=%s | IP=%u.%u.%u.%u | Mask=%u.%u.%u.%u | GW=%u.%u.%u.%u\r\n",
                (net.use_dhcp != 0U) ? "DHCP" : "STATIC",
                (unsigned int)(net.ipv4_addr & 0xFFU),
                (unsigned int)((net.ipv4_addr >> 8) & 0xFFU),
                (unsigned int)((net.ipv4_addr >> 16) & 0xFFU),
                (unsigned int)((net.ipv4_addr >> 24) & 0xFFU),
                (unsigned int)(net.netmask & 0xFFU),
                (unsigned int)((net.netmask >> 8) & 0xFFU),
                (unsigned int)((net.netmask >> 16) & 0xFFU),
                (unsigned int)((net.netmask >> 24) & 0xFFU),
                (unsigned int)(net.gateway & 0xFFU),
                (unsigned int)((net.gateway >> 8) & 0xFFU),
                (unsigned int)((net.gateway >> 16) & 0xFFU),
                (unsigned int)((net.gateway >> 24) & 0xFFU));
  Bsp_CliPrintf(" DNS    : DNS0=%u.%u.%u.%u | DNS1=%u.%u.%u.%u\r\n",
                (unsigned int)(net.dns0 & 0xFFU), (unsigned int)((net.dns0 >> 8) & 0xFFU),
                (unsigned int)((net.dns0 >> 16) & 0xFFU), (unsigned int)((net.dns0 >> 24) & 0xFFU),
                (unsigned int)(net.dns1 & 0xFFU), (unsigned int)((net.dns1 >> 8) & 0xFFU),
                (unsigned int)((net.dns1 >> 16) & 0xFFU), (unsigned int)((net.dns1 >> 24) & 0xFFU));
  Bsp_CliPrintf(" Modbus : Port=%u Listen=%u Clients=%u/%u | RxOK=%lu Exc=%lu Drop=%lu (FC=0x%02X E=0x%02X)\r\n",
                (unsigned int)APP_NET_MODBUS_PORT, (unsigned int)net.listen_ready,
                (unsigned int)net.active_clients, (unsigned int)APP_NET_MAX_CLIENTS,
                (unsigned long)mb.rx_ok_cnt, (unsigned long)mb.exc_cnt,
                (unsigned long)mb.drop_cnt, (unsigned int)mb.last_fc, (unsigned int)mb.last_exc);
  Bsp_CliPrintf(" OTA    : Port=%u Listen=%u Client=%u Session=%u (%lu/%lu B) | Rx=%lu Err=%lu\r\n",
                (unsigned int)APP_OTA_NET_PORT, (unsigned int)ota_net.listen_ready,
                (unsigned int)ota_net.client_connected, (unsigned int)ota_net.session_active,
                (unsigned long)ota_net.bytes_written, (unsigned long)ota_net.total_size,
                (unsigned long)ota_net.rx_frames, (unsigned long)ota_net.err_frames);
  if (net.cfg_ntp_ip != 0UL)
  {
    Bsp_CliPrintf(" SNTP   : Run=%u Synced=%u Cnt=%lu | Custom=%u.%u.%u.%u (LAN)\r\n",
                  (unsigned int)net.sntp_running, (unsigned int)net.sntp_synced,
                  (unsigned long)net.sntp_sync_cnt,
                  (unsigned int)(net.cfg_ntp_ip & 0xFFU),
                  (unsigned int)((net.cfg_ntp_ip >> 8) & 0xFFU),
                  (unsigned int)((net.cfg_ntp_ip >> 16) & 0xFFU),
                  (unsigned int)((net.cfg_ntp_ip >> 24) & 0xFFU));
  }
  else
  {
    Bsp_CliPrintf(" SNTP   : Run=%u Synced=%u Cnt=%lu | Servers=ntp.aliyun.com / ntp.tencent.com\r\n",
                  (unsigned int)net.sntp_running, (unsigned int)net.sntp_synced,
                  (unsigned long)net.sntp_sync_cnt);
  }
}

/**
 * @brief  处理 "net ..." 命令：查看网络诊断或修改 IP 模式、静态 IP 与 NTP 服务器
 * @param[in] arg "net" 之后的参数子串（NULL 或 "status" 时打印诊断）
 */
static void CmdNet(const char *arg)
{
  if ((arg == NULL) || (*arg == '\0') || (strcmp(arg, "status") == 0))
  {
    PrintNetDiag();
    return;
  }

  if (strcmp(arg, "mode static") == 0)
  {
    AppCfg_SetNetMode(0U);
    AppNet_RequestReconfig();
    Bsp_CliPrintf("Net mode set to STATIC (auto-save in 2s).\r\n");
    return;
  }

  if (strcmp(arg, "mode dhcp") == 0)
  {
    AppCfg_SetNetMode(1U);
    AppNet_RequestReconfig();
    Bsp_CliPrintf("Net mode set to DHCP (auto-save in 2s).\r\n");
    return;
  }

  if (strncmp(arg, "ip ", 3U) == 0)
  {
    char tok_buf[64];
    char *p_ip;
    char *p_mask;
    char *p_gw;
    char *sp1;
    char *sp2;
    uint32_t ip = 0UL;
    uint32_t mask = 0UL;
    uint32_t gw = 0UL;

    if (strlen(arg + 3U) >= sizeof(tok_buf))
    {
      Bsp_CliPrintf("Usage: net ip <ip> <mask> <gw>\r\n");
      return;
    }
    strncpy(tok_buf, arg + 3U, sizeof(tok_buf) - 1U);
    tok_buf[sizeof(tok_buf) - 1U] = '\0';

    p_ip = tok_buf;
    sp1 = strchr(p_ip, ' ');
    if (sp1 == NULL)
    {
      Bsp_CliPrintf("Usage: net ip <ip> <mask> <gw>\r\n");
      return;
    }
    *sp1 = '\0';
    p_mask = sp1 + 1;
    while (*p_mask == ' ')
    {
      p_mask++;
    }
    sp2 = strchr(p_mask, ' ');
    if (sp2 == NULL)
    {
      Bsp_CliPrintf("Usage: net ip <ip> <mask> <gw>\r\n");
      return;
    }
    *sp2 = '\0';
    p_gw = sp2 + 1;
    while (*p_gw == ' ')
    {
      p_gw++;
    }

    if ((ParseIpv4(p_ip, &ip) == 0U) || (ParseIpv4(p_mask, &mask) == 0U) ||
        (ParseIpv4(p_gw, &gw) == 0U) || (AppCfg_SetStaticNet(ip, mask, gw) != APP_OK))
    {
      Bsp_CliPrintf("Error: invalid IPv4/Mask/GW format.\r\n");
      return;
    }

    AppNet_RequestReconfig();
    {
      AppNetStatus_t cur_net;
      AppNet_GetStatus(&cur_net);
      Bsp_CliPrintf("Static IP updated to %s / %s GW %s (auto-save in 2s).\r\n", p_ip, p_mask, p_gw);
      if (cur_net.use_dhcp != 0U)
      {
        Bsp_CliPrintf("Note: currently in DHCP mode; run 'net mode static' to apply.\r\n");
      }
    }
    return;
  }

  if (strncmp(arg, "ntp ", 4U) == 0)
  {
    const char *val = arg + 4U;
    uint32_t ntp_ip = 0UL;

    if (strcmp(val, "auto") == 0)
    {
      AppCfg_SetNtpIp(0UL);
      AppNet_RequestReconfig();
      Bsp_CliPrintf("SNTP server set to AUTO (ntp.aliyun.com / ntp.tencent.com).\r\n");
      return;
    }
    if ((ParseIpv4(val, &ntp_ip) == 0U) || (ntp_ip == 0UL) || (ntp_ip == 0xFFFFFFFFUL))
    {
      Bsp_CliPrintf("Usage: net ntp <ip|auto>\r\n");
      return;
    }
    AppCfg_SetNtpIp(ntp_ip);
    AppNet_RequestReconfig();
    Bsp_CliPrintf("SNTP primary server set to %s (auto-save in 2s).\r\n", val);
    return;
  }

  Bsp_CliPrintf("Usage: net [status] | net mode static|dhcp | net ip <ip> <mask> <gw> | net ntp <ip|auto>\r\n");
}

/**
 * @brief  处理 "fault ..." 命令：向 CAN2 模拟风扇节点注入或清除三类 CAN 故障
 * @param[in] arg "fault " 之后的参数子串
 */
static void CmdFault(const char *arg)
{
  uint8_t mask;

  if (arg == NULL)
  {
    Bsp_CliPrintf("Usage: fault <stall|timeout|offline> <on|off> | fault clear\r\n");
    return;
  }

  if (strcmp(arg, "clear") == 0)
  {
    AppFanSim_SetInjectMask(0U);
    Bsp_CliPrintf("All CAN fault injections cleared (mask=0x00).\r\n");
    return;
  }

  mask = AppFanSim_GetInjectMask();
  if (strcmp(arg, "stall on") == 0)
  {
    mask |= SIM_INJ_STALL;
  }
  else if (strcmp(arg, "stall off") == 0)
  {
    mask = (uint8_t)(mask & (uint8_t)(~SIM_INJ_STALL));
  }
  else if (strcmp(arg, "timeout on") == 0)
  {
    mask |= SIM_INJ_TIMEOUT;
  }
  else if (strcmp(arg, "timeout off") == 0)
  {
    mask = (uint8_t)(mask & (uint8_t)(~SIM_INJ_TIMEOUT));
  }
  else if (strcmp(arg, "offline on") == 0)
  {
    mask |= SIM_INJ_OFFLINE;
  }
  else if (strcmp(arg, "offline off") == 0)
  {
    mask = (uint8_t)(mask & (uint8_t)(~SIM_INJ_OFFLINE));
  }
  else
  {
    Bsp_CliPrintf("Usage: fault <stall|timeout|offline> <on|off> | fault clear\r\n");
    return;
  }

  AppFanSim_SetInjectMask(mask);
  Bsp_CliPrintf("CAN2 fault inject mask updated: 0x%02X (stall=%u timeout=%u offline=%u)\r\n",
                (unsigned int)mask,
                ((mask & SIM_INJ_STALL) != 0U) ? 1U : 0U,
                ((mask & SIM_INJ_TIMEOUT) != 0U) ? 1U : 0U,
                ((mask & SIM_INJ_OFFLINE) != 0U) ? 1U : 0U);
}

/**
 * @brief  处理 "rtc set YYYY-MM-DD HH:MM:SS" 命令
 * @param[in] arg 日期时间参数串（精确长度 19 字符，如 "2026-11-26 22:40:00"）
 */
static void CmdRtcSet(const char *arg)
{
  BspDateTime_t dt;
  uint16_t y = 0U;
  uint16_t mo = 0U;
  uint16_t d = 0U;
  uint16_t h = 0U;
  uint16_t mi = 0U;
  uint16_t s = 0U;

  if ((arg == NULL) || (strlen(arg) != 19U) ||
      (arg[4] != '-') || (arg[7] != '-') || (arg[10] != ' ') ||
      (arg[13] != ':') || (arg[16] != ':'))
  {
    Bsp_CliPrintf("Usage: rtc set YYYY-MM-DD HH:MM:SS\r\n");
    return;
  }

  if ((ParseDigits(&arg[0], 4U, &y) == 0U) ||
      (ParseDigits(&arg[5], 2U, &mo) == 0U) ||
      (ParseDigits(&arg[8], 2U, &d) == 0U) ||
      (ParseDigits(&arg[11], 2U, &h) == 0U) ||
      (ParseDigits(&arg[14], 2U, &mi) == 0U) ||
      (ParseDigits(&arg[17], 2U, &s) == 0U))
  {
    Bsp_CliPrintf("Error: invalid digits in datetime.\r\n");
    return;
  }

  dt.year = y;
  dt.month = (uint8_t)mo;
  dt.day = (uint8_t)d;
  dt.hour = (uint8_t)h;
  dt.min = (uint8_t)mi;
  dt.sec = (uint8_t)s;

  if (Bsp_RtcSetDateTime(&dt) == APP_OK)
  {
    /* 立即同步 g_sys.rtc_unix_ts，避免 1 s 内查 status 时出现旧时间戳 */
    AppData_UpdateRtcTime(Bsp_RtcGetUnixTime());
    Bsp_CliPrintf("RTC updated to %04u-%02u-%02u %02u:%02u:%02u.\r\n",
                  (unsigned int)dt.year, (unsigned int)dt.month, (unsigned int)dt.day,
                  (unsigned int)dt.hour, (unsigned int)dt.min, (unsigned int)dt.sec);
  }
  else
  {
    Bsp_CliPrintf("Error: datetime out of valid range.\r\n");
  }
}

/**
 * @brief  处理 "bl <10..100>" 命令：设置屏幕背光亮度并标记配置保存
 * @param[in] arg 亮度数字参数字符串
 */
static void CmdBacklight(const char *arg)
{
  size_t len;
  uint16_t pct = 0U;

  if (arg == NULL)
  {
    Bsp_CliPrintf("Usage: bl <10..100>\r\n");
    return;
  }

  len = strlen(arg);
  if ((len < 1U) || (len > 3U) || (ParseDigits(arg, (uint8_t)len, &pct) == 0U))
  {
    Bsp_CliPrintf("Usage: bl <10..100>\r\n");
    return;
  }

  /* 必须在缩窄强转 uint8_t 之前完成上界检查，防止如 bl 300 截断为 44 绕过合法性校验 */
  if ((pct < APP_BACKLIGHT_MIN_PCT) || (pct > APP_BACKLIGHT_MAX_PCT))
  {
    Bsp_CliPrintf("Error: backlight must be in 10..100.\r\n");
    return;
  }

  if (AppCtrl_SetBacklight((uint8_t)pct) == APP_OK)
  {
    Bsp_CliPrintf("Backlight set to %u%% (auto-save in 2s).\r\n", (unsigned int)pct);
  }
  else
  {
    Bsp_CliPrintf("Error: backlight must be in 10..100.\r\n");
  }
}

/**
 * @brief  处理 "log [status|test]" 命令：打印 TF 卡/FatFs 详细诊断或手动投递测试日志
 * @param[in] args 命令参数子串（可为 NULL）
 */
static void CmdLog(const char *args)
{
  AppLogStats_t st;

  if ((args != NULL) && (strcmp(args, "test") == 0))
  {
    AppLog_PostEvent(LOG_EVT_CONFIG, "CLI_TEST");
    Bsp_CliPrintf("Test CSV event 'CLI_TEST' posted to logQueue.\r\n");
    return;
  }

  if ((args != NULL) && (args[0] != '\0') && (strcmp(args, "status") != 0))
  {
    Bsp_CliPrintf("Usage: log [status|test]\r\n");
    return;
  }

  AppLog_GetStats(&st);
  Bsp_CliPrintf("---- TF Card & CSV Logger Diag (M5) ----\r\n");
  Bsp_CliPrintf(" State  : %s | PD3(Ins)=%u | Mounted=%u | LastFR=%u\r\n",
                AppLog_StateStr((LogSdState_t)st.sd_state),
                (unsigned int)st.sd_diag.inserted,
                (unsigned int)st.sd_diag.mounted,
                (unsigned int)st.sd_diag.last_fresult);
  Bsp_CliPrintf(" Media  : Type=%u | Cap=%lu MB | Free=%lu MB | Mounts=%lu\r\n",
                (unsigned int)st.sd_diag.card_type,
                (unsigned long)st.sd_diag.capacity_mb,
                (unsigned long)st.sd_diag.free_mb,
                (unsigned long)st.sd_diag.mount_cnt);
  Bsp_CliPrintf(" Queue  : Posted=%lu | Written=%lu | Err=%lu | Drop=%lu | Pending=%lu\r\n",
                (unsigned long)st.posted_cnt,
                (unsigned long)st.written_cnt,
                (unsigned long)st.sd_diag.write_err_cnt,
                (unsigned long)st.drop_cnt,
                (unsigned long)st.queued_now);
  Bsp_CliPrintf(" File   : %s\r\n",
                (st.sd_diag.cur_file[0] != '\0') ? st.sd_diag.cur_file : "(none)");
}

/**
 * @brief  处理 "wdt [status | hang <task>]" 命令：查询看门狗状态或注入指定任务受控卡死
 * @param[in] args 命令参数子串（可为 NULL）
 */
static void CmdWdt(const char *args)
{
  uint32_t bit = 0UL;

  if ((args == NULL) || (args[0] == '\0') || (strcmp(args, "status") == 0))
  {
    Bsp_CliPrintf("IWDG: Armed=%u (~4.0 s) | LastHB=0x%02lX / Expect=0x%02X\r\n",
                  (unsigned int)Bsp_WdtIsStarted(),
                  (unsigned long)AppMonitor_GetLastHbMask(),
                  (unsigned int)HB_MASK_ALL);
    return;
  }

  if (strncmp(args, "hang ", 5U) != 0)
  {
    Bsp_CliPrintf("Usage: wdt [status] | wdt hang <control|fansim|sensor|net|hmi|monitor>\r\n");
    return;
  }

  args += 5U;
  if (strcmp(args, "control") == 0)
  {
    bit = HB_BIT_CONTROL;
  }
  else if (strcmp(args, "fansim") == 0)
  {
    bit = HB_BIT_FANSIM;
  }
  else if (strcmp(args, "sensor") == 0)
  {
    bit = HB_BIT_SENSOR;
  }
  else if (strcmp(args, "net") == 0)
  {
    bit = HB_BIT_NET;
  }
  else if (strcmp(args, "hmi") == 0)
  {
    bit = HB_BIT_HMI;
  }
  else if (strcmp(args, "monitor") == 0)
  {
    bit = HB_BIT_MONITOR;
  }
  else
  {
    Bsp_CliPrintf("Unknown task '%s'. Valid: control|fansim|sensor|net|hmi|monitor\r\n", args);
    return;
  }

  if (AppMonitor_InjectHang(bit) == APP_OK)
  {
    Bsp_CliPrintf("Injected hang into '%s' (bit=0x%02lX). Expect IWDG reset in ~4-6 s.\r\n",
                  args, (unsigned long)bit);
  }
}

/**
 * @brief  处理 "ota [status|confirm|enter]" 命令：查询双槽状态、手动确认试运行或安全切入 Bootloader
 * @param[in] args 命令参数子串（NULL 表示默认 status）
 */
static void CmdOta(const char *args)
{
  if ((args == NULL) || (strcmp(args, "status") == 0))
  {
    OtaMetaRecord_t meta;
    uint8_t maj = 0U;
    uint8_t min = 0U;
    uint8_t pat = 0U;

    AppOta_GetRunningVersion(&maj, &min, &pat);
    Bsp_CliPrintf("---- OTA Dual-Slot Status ----\r\n");
    Bsp_CliPrintf(" Build  : %s | Running=v%u.%u.%u | Modbus(0x01F0)=%u | Owner=%s\r\n",
                  (AppOta_IsOtaBuild() != 0U) ? "OTA-SLOT-A (VTOR=0x08020200)"
                                              : "SINGLE-APP (0x08000000)",
                  (unsigned int)maj, (unsigned int)min, (unsigned int)pat,
                  (unsigned int)AppOta_GetModbusStatusWord(),
                  AppOta_OwnerStr(AppOta_GetActiveOwner()));

    if (AppOta_IsOtaBuild() == 0U)
    {
      /* 单工程直烧模式下 0x0800C000..0x0807FFFF 为自身代码段，跳过无意义扫描 */
      Bsp_CliPrintf(" Meta   : N/A (single-app direct flash mode)\r\n");
      Bsp_CliPrintf(" Slot A : N/A | Slot B : N/A\r\n");
      return;
    }

    {
      uint8_t has_meta = AppOta_ReadMeta(&meta);
      Bsp_CliPrintf(" Meta   : %s | seq=%lu | state=%s | attempts=%u/%u | src=%s | err=%s\r\n",
                    (has_meta != 0U) ? "VALID" : "EMPTY",
                    (unsigned long)meta.seq,
                    OtaMeta_StateStr(meta.state),
                    (unsigned int)meta.boot_attempts,
                    (unsigned int)OTA_MAX_BOOT_ATTEMPTS,
                    OtaMeta_SourceStr(meta.last_source),
                    OtaMeta_ErrStr(meta.last_err));
    }

    /* 校验通过后直接读取 Flash 只读镜像头（零栈拷贝，保护 CliTask 2 KB 栈高水位） */
    if (AppOta_VerifySlot(OTA_FLASH_SLOT_A_ADDR, NULL) != 0U)
    {
      const OtaImageHeader_t *hdr_a = (const OtaImageHeader_t *)OTA_FLASH_SLOT_A_ADDR;
      Bsp_CliPrintf(" Slot A : VALID v%u.%u.%u | %lu B | git=%.15s | sha=%02X%02X%02X%02X...\r\n",
                    (unsigned int)hdr_a->fw_major, (unsigned int)hdr_a->fw_minor,
                    (unsigned int)hdr_a->fw_patch, (unsigned long)hdr_a->image_size,
                    hdr_a->git_rev,
                    (unsigned int)hdr_a->image_sha256[0], (unsigned int)hdr_a->image_sha256[1],
                    (unsigned int)hdr_a->image_sha256[2], (unsigned int)hdr_a->image_sha256[3]);
    }
    else
    {
      Bsp_CliPrintf(" Slot A : NO_OTA_HDR / INVALID\r\n");
    }

    if (AppOta_GetActiveOwner() != OTA_OWNER_NONE)
    {
      Bsp_CliPrintf(" Slot B : DOWNLOADING (owner=%s)\r\n",
                    AppOta_OwnerStr(AppOta_GetActiveOwner()));
    }
    else if (AppOta_VerifySlot(OTA_FLASH_SLOT_B_ADDR, NULL) != 0U)
    {
      const OtaImageHeader_t *hdr_b = (const OtaImageHeader_t *)OTA_FLASH_SLOT_B_ADDR;
      if (AppOta_GetActiveOwner() != OTA_OWNER_NONE)
      {
        Bsp_CliPrintf(" Slot B : DOWNLOADING (owner=%s)\r\n",
                      AppOta_OwnerStr(AppOta_GetActiveOwner()));
      }
      else
      {
        Bsp_CliPrintf(" Slot B : VALID v%u.%u.%u | %lu B | git=%.15s | sha=%02X%02X%02X%02X...\r\n",
                      (unsigned int)hdr_b->fw_major, (unsigned int)hdr_b->fw_minor,
                      (unsigned int)hdr_b->fw_patch, (unsigned long)hdr_b->image_size,
                      hdr_b->git_rev,
                      (unsigned int)hdr_b->image_sha256[0], (unsigned int)hdr_b->image_sha256[1],
                      (unsigned int)hdr_b->image_sha256[2], (unsigned int)hdr_b->image_sha256[3]);
      }
    }
    else
    {
      Bsp_CliPrintf(" Slot B : EMPTY / INVALID\r\n");
    }
    return;
  }

  if (strcmp(args, "confirm") == 0)
  {
    AppErr_t err = AppOta_ConfirmRunningImage();
    if (err == APP_OK)
    {
      Bsp_CliPrintf("OTA running image confirmed.\r\n");
    }
    else if (err == APP_ERR_PERM)
    {
      OtaMetaRecord_t meta;
      (void)AppOta_ReadMeta(&meta);
      Bsp_CliPrintf("OTA confirm skipped: current meta state is %s (not TRIAL_BOOT).\r\n",
                    OtaMeta_StateStr(meta.state));
    }
    else
    {
      Bsp_CliPrintf("OTA confirm failed (err=%d).\r\n", (int)err);
    }
    return;
  }

  if ((strcmp(args, "sd") == 0) || (strcmp(args, "sd force") == 0))
  {
    uint8_t force = (strcmp(args, "sd force") == 0) ? 1U : 0U;
    AppErr_t err = AppOtaSd_RequestCheck(force);
    if (err == APP_OK)
    {
      Bsp_CliPrintf("TF card OTA check queued (%s, force=%u).\r\n",
                    OTA_SD_FILE_PATH, (unsigned int)force);
    }
    else if (err == APP_ERR_NOT_RDY)
    {
      Bsp_CliPrintf("Error: requires OTA-SLOT-A build and mounted TF card.\r\n");
    }
    else
    {
      Bsp_CliPrintf("Error: OTA busy (owner=%s) or reboot already pending.\r\n",
                    AppOta_OwnerStr(AppOta_GetActiveOwner()));
    }
    return;
  }

  if (strcmp(args, "enter") == 0)
  {
    /* 经单临界区原子入口申请停机，杜绝与下载会话或 Modbus 200 ms ACK 窗口发生 TOCTOU 竞态 */
    if (AppOta_TryShutdownAndReboot(1U) != APP_OK)
    {
      Bsp_CliPrintf("Error: OTA session active (%s) or reboot already pending.\r\n",
                    AppOta_OwnerStr(AppOta_GetActiveOwner()));
    }
    return;
  }

  Bsp_CliPrintf("Usage: ota [status|confirm|sd [force]|enter]\r\n");
}

/**
 * @brief  解析并分发单行串口命令（自动裁剪首尾空白字符）
 * @param[in,out] line 已去除首尾换行符的可修改命令字符串
 */
static void DispatchLine(char *line)
{
  size_t len;

  /* 跳过前导空格/制表符 */
  while ((*line == ' ') || (*line == '\t'))
  {
    line++;
  }

  /* 裁剪行尾空格/制表符，避免 "status " 这类输入被误判为未知命令 */
  len = strlen(line);
  while ((len > 0U) && ((line[len - 1U] == ' ') || (line[len - 1U] == '\t')))
  {
    line[--len] = '\0';
  }
  if (*line == '\0')
  {
    return;
  }

  if (strcmp(line, "help") == 0)
  {
    CmdHelp();
  }
  else if (strcmp(line, "status") == 0)
  {
    CmdStatus();
  }
  else if (strcmp(line, "bus") == 0)
  {
    CmdBusDiag();
  }
  else if (strcmp(line, "net") == 0)
  {
    CmdNet(NULL);
  }
  else if (strncmp(line, "net ", 4U) == 0)
  {
    CmdNet(line + 4U);
  }
  else if (strcmp(line, "sntp sync") == 0)
  {
    AppNet_RequestSntpSync();
    Bsp_CliPrintf("SNTP sync requested.\r\n");
  }
  else if (strcmp(line, "log") == 0)
  {
    CmdLog(NULL);
  }
  else if (strncmp(line, "log ", 4U) == 0)
  {
    CmdLog(line + 4U);
  }
  else if (strcmp(line, "wdt") == 0)
  {
    CmdWdt(NULL);
  }
  else if (strncmp(line, "wdt ", 4U) == 0)
  {
    CmdWdt(line + 4U);
  }
  else if (strcmp(line, "ota") == 0)
  {
    CmdOta(NULL);
  }
  else if (strncmp(line, "ota ", 4U) == 0)
  {
    CmdOta(line + 4U);
  }
  else if (strncmp(line, "fault ", 6U) == 0)
  {
    CmdFault(line + 6U);
  }
  else if (strncmp(line, "rtc set ", 8U) == 0)
  {
    CmdRtcSet(line + 8U);
  }
  else if (strncmp(line, "bl ", 3U) == 0)
  {
    CmdBacklight(line + 3U);
  }
  else if (strcmp(line, "touch cal") == 0)
  {
    AppHmi_RequestTouchCal();
    Bsp_CliPrintf("4-point touch calibration requested.\r\n");
  }
  else if (strcmp(line, "cfg save") == 0)
  {
    if (AppCfg_FlushNow() == APP_OK)
    {
      Bsp_CliPrintf("Config flushed to Sector 11.\r\n");
    }
    else
    {
      Bsp_CliPrintf("Error: failed to save config to Sector 11.\r\n");
    }
  }
  else if (strcmp(line, "cfg reset") == 0)
  {
    AppConfig_t def;

    /* 先同步重置 s_cfg、触摸矩阵、g_sys 与背光硬件，再通知网络重配并立即落盘 */
    AppCfg_ApplyDefaultMemory(&def);
    AppData_ApplyConfig(&def);
    AppNet_RequestReconfig();
    if (AppCfg_FlushNow() == APP_OK)
    {
      Bsp_CliPrintf("Config restored to defaults and saved.\r\n");
    }
    else
    {
      Bsp_CliPrintf("Config restored in RAM; Sector 11 save will retry in 2s.\r\n");
    }
  }
  else if (strcmp(line, "reboot") == 0)
  {
    Bsp_CliPrintf("Rebooting via NVIC_SystemReset()...\r\n");
    /* 留出 50 ms 给 USART1 DMA 发送完提示字符串再复位 */
    osDelay(50U);
    Bsp_SysSoftReset();
  }
  else
  {
    Bsp_CliPrintf("Unknown command: '%s' (type 'help')\r\n", line);
  }
}

void App_CliTask(void)
{
  char line[CLI_LINE_MAX];
  AppErr_t err;

  /* 传入当前任务句柄，待 USART1 IDLE 中断到来时唤醒本任务 */
  err = Bsp_CliInit(osThreadGetId());
  if (err != APP_OK)
  {
    Bsp_CliPrintf("[CLI] ERR: USART1 RX DMA init failed (%d)\r\n", (int)err);
  }

  for (;;)
  {
    /* 无串口输入时彻底挂起让出 CPU，零轮询功耗 */
    (void)osThreadFlagsWait(BSP_CLI_FLAG_RX, osFlagsWaitAny, osWaitForever);

    while (Bsp_CliReadLine(line, (uint16_t)sizeof(line)) > 0U)
    {
      DispatchLine(line);
    }
  }
}
