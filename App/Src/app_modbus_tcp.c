/**
 * @file    app_modbus_tcp.c
 * @brief   轻量级 Modbus TCP 从站协议解析、异常映射、原子寄存器读写与 0x01F0 OTA 控制字实现
 * @date    2026-11-30
 * @note    严格遵守 SRS 4.4 节地址布局与 SDD 5.4 节 / DR-07 防坑要求：
 *          - 只读状态区 0x0000..0x000B（支持 0x04 输入寄存器与 0x03 保持寄存器镜像读取）
 *          - 读写控制区 0x0100..0x0105 与 OTA 预留字 0x01F0（支持 0x03 / 0x06 / 0x10）
 *          - 0x06 与 0x10 统一通过 AppCtrl_ApplyBatch() 单次短持 sysMutex 原子提交，
 *            彻底消除跨锁 TOCTOU 覆盖、半写入状态以及 DR-07 批量阈值误拦截
 */

#include "app_modbus_tcp.h"
#include "app_data.h"
#include "app_ota.h"
#include "bsp_uart_cli.h"
#include "cmsis_compiler.h"
#include <stddef.h>
#include <string.h>

/** @brief Modbus 功能码常量 */
#define MB_FC_READ_HOLDING  0x03U
#define MB_FC_READ_INPUT    0x04U
#define MB_FC_WRITE_SINGLE  0x06U
#define MB_FC_WRITE_MULTI   0x10U

/** @brief Modbus 标准异常码常量 */
#define MB_EXC_ILLEGAL_FUNC 0x01U /**< 不支持的功能码 */
#define MB_EXC_ILLEGAL_ADDR 0x02U /**< 非法寄存器地址 */
#define MB_EXC_ILLEGAL_VAL  0x03U /**< 数值越界、字节数不匹配或阈值死区不足 */
#define MB_EXC_SLAVE_FAIL   0x04U /**< 当前运行模式拒绝操作或功能未启用 */

/** @brief 寄存器地址边界常量（与 SRS 4.4 节逐项一致，只读区起始地址恒为 0x0000） */
#define REG_RO_END          0x000BU
#define REG_RW_START        0x0100U
#define REG_RW_MODE         0x0100U
#define REG_RW_MANUAL_RUN   0x0101U
#define REG_RW_MANUAL_RPM   0x0102U
#define REG_RW_TEMP_START   0x0103U
#define REG_RW_TEMP_STOP    0x0104U
#define REG_RW_BACKLIGHT    0x0105U
#define REG_RW_END          0x0105U
#define REG_OTA_CTRL        0x01F0U
#define REG_OTA_MAGIC       0xA55AU

/** @brief 协议统计计数器（读写均由微秒级短临界区对称保护） */
static ModbusTcpStats_t s_stats;

/**
 * @brief  从大端字节流读取 16 位无符号整数
 * @param[in] p 指向高字节的指针
 * @return uint16_t 主机序 16 位值
 */
static uint16_t ReadBe16(const uint8_t *p)
{
  return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

/**
 * @brief  以大端字节序向缓冲区写入 16 位无符号整数
 * @param[out] p   目标缓冲区指针（至少 2 字节）
 * @param[in]  val 待写入 16 位值
 */
static void WriteBe16(uint8_t *p, uint16_t val)
{
  p[0] = (uint8_t)((val >> 8) & 0xFFU);
  p[1] = (uint8_t)(val & 0xFFU);
}

/**
 * @brief  在短临界区内原子记录一次合法帧处理统计（与 ModbusTcp_GetStats 对称）
 * @param[in] fc 已处理的功能码
 */
static void RecordStatOk(uint8_t fc)
{
  uint32_t primask = __get_PRIMASK();
  __disable_irq();
  s_stats.rx_ok_cnt++;
  s_stats.last_fc = fc;
  s_stats.last_exc = 0U;
  __set_PRIMASK(primask);
}

/**
 * @brief  在短临界区内原子记录一次异常响应统计
 * @param[in] fc  原始功能码
 * @param[in] exc 返回的 Modbus 异常码
 */
static void RecordStatExc(uint8_t fc, uint8_t exc)
{
  uint32_t primask = __get_PRIMASK();
  __disable_irq();
  s_stats.exc_cnt++;
  s_stats.last_fc = fc;
  s_stats.last_exc = exc;
  __set_PRIMASK(primask);
}

/**
 * @brief  在短临界区内原子递增静默丢弃帧计数
 */
static void RecordStatDrop(void)
{
  uint32_t primask = __get_PRIMASK();
  __disable_irq();
  s_stats.drop_cnt++;
  __set_PRIMASK(primask);
}

/**
 * @brief  按规范构造 9 字节 Modbus TCP 异常响应帧并更新异常统计
 * @param[in]  req      原始请求帧（用于回显 Transaction ID 与 Unit ID）
 * @param[in]  fc       原始功能码
 * @param[in]  exc_code 标准异常码（0x01..0x04）
 * @param[out] resp     响应缓冲区
 * @param[in]  resp_max 响应缓冲区容量
 * @return uint16_t     固定 9 字节（缓冲区不足时返回 0）
 */
static uint16_t BuildException(const uint8_t *req, uint8_t fc, uint8_t exc_code,
                               uint8_t *resp, uint16_t resp_max)
{
  if (resp_max < 9U)
  {
    RecordStatDrop();
    return 0U;
  }

  resp[0] = req[0];
  resp[1] = req[1];
  resp[2] = 0x00U;
  resp[3] = 0x00U;
  resp[4] = 0x00U;
  resp[5] = 0x03U; /* MBAP 长度 = UnitID(1) + ErrFC(1) + ExcCode(1) */
  resp[6] = req[6];
  resp[7] = (uint8_t)(fc | 0x80U);
  resp[8] = exc_code;

  RecordStatExc(fc, exc_code);
  return 9U;
}

/**
 * @brief  将全局模块错误码 AppErr_t 映射为 Modbus 协议异常码
 * @param[in] err AppCtrl_* 返回码
 * @return uint8_t 对应 Modbus 异常码
 */
static uint8_t ErrToModbusExc(AppErr_t err)
{
  switch (err)
  {
    case APP_ERR_ADDR:
      return MB_EXC_ILLEGAL_ADDR;
    case APP_ERR_PARAM:
      return MB_EXC_ILLEGAL_VAL;
    case APP_ERR_PERM:
    case APP_ERR_NOT_RDY:
    default:
      return MB_EXC_SLAVE_FAIL;
  }
}

/**
 * @brief  从系统快照按寄存器地址读取单个 16 位寄存器数值
 * @param[in]  snap 已加锁复制的只读系统快照
 * @param[in]  addr 寄存器地址
 * @param[out] val  输出寄存器值
 * @return uint8_t  1 地址有效，0 地址非法
 */
static uint8_t ReadSingleReg(const AppState_t *snap, uint16_t addr, uint16_t *val)
{
  switch (addr)
  {
    case 0x0000U:
      /* 温度按 16 位有符号补码传输（0.1 °C），直接保留补码位模式 */
      *val = (uint16_t)snap->temp_x10;
      return 1U;
    case 0x0001U:
      *val = snap->humi_x10;
      return 1U;
    case 0x0002U:
    {
      uint16_t flags = 0U;
      if (snap->sensor_valid != 0U)
      {
        flags |= (1U << 0);
      }
      if (snap->fan_state == FAN_FAILSAFE)
      {
        flags |= (1U << 1);
      }
      if (snap->sntp_synced != 0U)
      {
        flags |= (1U << 2);
      }
      if (snap->tf_ready != 0U)
      {
        flags |= (1U << 3);
      }
      *val = flags;
      return 1U;
    }
    case 0x0003U:
      *val = (uint16_t)snap->fan_state;
      return 1U;
    case 0x0004U:
      *val = snap->active_target_rpm;
      return 1U;
    case 0x0005U:
      *val = snap->actual_rpm;
      return 1U;
    case 0x0006U:
      *val = snap->fault_mask;
      return 1U;
    case 0x0007U:
      *val = snap->reset_reason;
      return 1U;
    case 0x0008U:
      /* Uptime 高 16 位在前（高字在前，符合 SRS 4.4 节） */
      *val = (uint16_t)((snap->uptime_sec >> 16) & 0xFFFFUL);
      return 1U;
    case 0x0009U:
      *val = (uint16_t)(snap->uptime_sec & 0xFFFFUL);
      return 1U;
    case 0x000AU:
      /* 本地 UTC+8 RTC Unix 时间戳，高 16 位在前 */
      *val = (uint16_t)((snap->rtc_unix_ts >> 16) & 0xFFFFUL);
      return 1U;
    case 0x000BU:
      *val = (uint16_t)(snap->rtc_unix_ts & 0xFFFFUL);
      return 1U;

    case REG_RW_MODE:
      *val = (uint16_t)snap->ctrl_mode;
      return 1U;
    case REG_RW_MANUAL_RUN:
      *val = (uint16_t)snap->manual_run;
      return 1U;
    case REG_RW_MANUAL_RPM:
      *val = snap->manual_target_rpm;
      return 1U;
    case REG_RW_TEMP_START:
      *val = (uint16_t)snap->temp_start_x10;
      return 1U;
    case REG_RW_TEMP_STOP:
      *val = (uint16_t)snap->temp_stop_x10;
      return 1U;
    case REG_RW_BACKLIGHT:
      *val = (uint16_t)snap->backlight_pct;
      return 1U;
    case REG_OTA_CTRL:
      *val = AppOta_GetModbusStatusWord();
      return 1U;
    default:
      return 0U;
  }
}

/**
 * @brief  将单个读写区寄存器（0x0100..0x0105）装入原子批量控制结构体（并在缩窄前做溢出保护）
 * @param[in,out] batch 目标批量请求结构体
 * @param[in]     addr  寄存器地址（0x0100..0x0105）
 * @param[in]     val   Modbus 大端解码后的原始 16 位值
 * @return AppErr_t     APP_OK 装入成功；APP_ERR_PARAM 值超出 8 位或布尔上界；APP_ERR_ADDR 地址非法
 */
static AppErr_t StageRwRegister(AppCtrlBatch_t *batch, uint16_t addr, uint16_t val)
{
  switch (addr)
  {
    case REG_RW_MODE:
      if (val > 1U)
      {
        return APP_ERR_PARAM;
      }
      batch->set_mode = 1U;
      batch->mode = (uint8_t)val;
      return APP_OK;

    case REG_RW_MANUAL_RUN:
      if (val > 1U)
      {
        return APP_ERR_PARAM;
      }
      batch->set_run = 1U;
      batch->manual_run = (uint8_t)val;
      return APP_OK;

    case REG_RW_MANUAL_RPM:
      batch->set_rpm = 1U;
      batch->manual_rpm = val;
      return APP_OK;

    case REG_RW_TEMP_START:
      batch->set_t_start = 1U;
      batch->temp_start_x10 = (int16_t)val;
      return APP_OK;

    case REG_RW_TEMP_STOP:
      batch->set_t_stop = 1U;
      batch->temp_stop_x10 = (int16_t)val;
      return APP_OK;

    case REG_RW_BACKLIGHT:
      /* 先判高字节防止如 300 缩窄为 44 绕过背光范围校验 */
      if (val > 0xFFU)
      {
        return APP_ERR_PARAM;
      }
      batch->set_backlight = 1U;
      batch->backlight_pct = (uint8_t)val;
      return APP_OK;

    default:
      return APP_ERR_ADDR;
  }
}

/**
 * @brief  处理 0x03（读保持寄存器）与 0x04（读输入寄存器）请求
 * @param[in]  req      请求 ADU
 * @param[in]  req_len  请求长度
 * @param[in]  fc       功能码（0x03 或 0x04）
 * @param[out] resp     响应缓冲区
 * @param[in]  resp_max 响应缓冲区容量
 * @return uint16_t     响应字节数
 */
static uint16_t HandleReadRegs(const uint8_t *req, uint16_t req_len, uint8_t fc,
                               uint8_t *resp, uint16_t resp_max)
{
  uint16_t start;
  uint16_t qty;
  uint32_t end_addr;
  uint16_t byte_cnt;
  uint16_t total_len;
  AppState_t snap;
  uint8_t range_ok = 0U;

  if (req_len != 12U)
  {
    return BuildException(req, fc, MB_EXC_ILLEGAL_VAL, resp, resp_max);
  }

  start = ReadBe16(&req[8]);
  qty = ReadBe16(&req[10]);
  if ((qty < 1U) || (qty > 125U))
  {
    return BuildException(req, fc, MB_EXC_ILLEGAL_VAL, resp, resp_max);
  }

  /* 用 32 位计算末地址，防止如 start=0xFFFF, qty=2 发生 16 位加法回绕 */
  end_addr = (uint32_t)start + (uint32_t)qty - 1UL;

  if (fc == MB_FC_READ_INPUT)
  {
    if (end_addr <= REG_RO_END)
    {
      range_ok = 1U;
    }
  }
  else
  {
    if ((end_addr <= REG_RO_END) ||
        ((start >= REG_RW_START) && (end_addr <= REG_RW_END)) ||
        ((start == REG_OTA_CTRL) && (end_addr == REG_OTA_CTRL)))
    {
      range_ok = 1U;
    }
  }

  if (range_ok == 0U)
  {
    return BuildException(req, fc, MB_EXC_ILLEGAL_ADDR, resp, resp_max);
  }

  byte_cnt = (uint16_t)(qty * 2U);
  total_len = (uint16_t)(9U + byte_cnt);
  if (resp_max < total_len)
  {
    RecordStatDrop();
    return 0U;
  }

  /* 一次短锁快照保证多寄存器读取（如 32 位 Uptime/RTC）完全原子一致 */
  AppData_GetSnapshot(&snap);

  resp[0] = req[0];
  resp[1] = req[1];
  resp[2] = 0x00U;
  resp[3] = 0x00U;
  WriteBe16(&resp[4], (uint16_t)(3U + byte_cnt)); /* UnitID(1) + FC(1) + ByteCnt(1) + Data */
  resp[6] = req[6];
  resp[7] = fc;
  resp[8] = (uint8_t)byte_cnt;

  for (uint16_t i = 0U; i < qty; i++)
  {
    uint16_t reg_val = 0U;
    (void)ReadSingleReg(&snap, (uint16_t)(start + i), &reg_val);
    WriteBe16(&resp[9U + (i * 2U)], reg_val);
  }

  RecordStatOk(fc);
  return total_len;
}

/**
 * @brief  处理 0x06（写单个保持寄存器）请求
 * @param[in]  req      请求 ADU
 * @param[in]  req_len  请求长度
 * @param[out] resp     响应缓冲区
 * @param[in]  resp_max 响应缓冲区容量
 * @return uint16_t     响应字节数
 */
static uint16_t HandleWriteSingle(const uint8_t *req, uint16_t req_len,
                                  uint8_t *resp, uint16_t resp_max)
{
  uint16_t addr;
  uint16_t val;
  AppCtrlBatch_t batch;
  AppErr_t err;

  /* 先确保响应缓冲区足够，严禁在已修改全局状态后才因缓冲区不足静默返回 0 */
  if (resp_max < 12U)
  {
    RecordStatDrop();
    return 0U;
  }

  if (req_len != 12U)
  {
    return BuildException(req, MB_FC_WRITE_SINGLE, MB_EXC_ILLEGAL_VAL, resp, resp_max);
  }

  addr = ReadBe16(&req[8]);
  val = ReadBe16(&req[10]);

  if (addr == REG_OTA_CTRL)
  {
    if (val != REG_OTA_MAGIC)
    {
      return BuildException(req, MB_FC_WRITE_SINGLE, MB_EXC_ILLEGAL_VAL, resp, resp_max);
    }
    if (AppOta_IsOtaBuild() != 0U)
    {
      /* OTA 模式下先返回标准 0x06 写成功应答帧，再由 defaultTask 延迟 200 ms 安全切入 Bootloader */
      if (AppOta_ScheduleReboot(1U) == APP_OK)
      {
        Bsp_CliPrintf("[MODBUS] OTA 0xA55A accepted, entering Bootloader in 200 ms.\r\n");
        memcpy(resp, req, 12U);
        RecordStatOk(MB_FC_WRITE_SINGLE);
        return 12U;
      }
      return BuildException(req, MB_FC_WRITE_SINGLE, MB_EXC_SLAVE_FAIL, resp, resp_max);
    }
    Bsp_CliPrintf("[MODBUS] OTA 0xA55A verified (single-app build; use CLI 'ota enter').\r\n");
    return BuildException(req, MB_FC_WRITE_SINGLE, MB_EXC_SLAVE_FAIL, resp, resp_max);
  }

  memset(&batch, 0, sizeof(batch));
  batch.from_modbus = 1U;

  err = StageRwRegister(&batch, addr, val);
  if (err == APP_OK)
  {
    /* 经单锁原子接口提交，即使仅改单侧阈值也基于锁内最新 g_sys 校验，零 TOCTOU 覆盖 */
    err = AppCtrl_ApplyBatch(&batch);
  }

  if (err != APP_OK)
  {
    return BuildException(req, MB_FC_WRITE_SINGLE, ErrToModbusExc(err), resp, resp_max);
  }

  /* 0x06 正常响应与 12 字节请求帧逐字节一致 */
  memcpy(resp, req, 12U);
  RecordStatOk(MB_FC_WRITE_SINGLE);
  return 12U;
}

/**
 * @brief  处理 0x10（写多个保持寄存器）请求
 * @param[in]  req      请求 ADU
 * @param[in]  req_len  请求长度
 * @param[out] resp     响应缓冲区
 * @param[in]  resp_max 响应缓冲区容量
 * @return uint16_t     响应字节数
 * @note   整批字段装入 AppCtrlBatch_t 后通过 AppCtrl_ApplyBatch() 单锁原子提交，
 *         彻底杜绝跨锁竞态半写入与 DR-07 批量阈值误拦截
 */
static uint16_t HandleWriteMulti(const uint8_t *req, uint16_t req_len,
                                 uint8_t *resp, uint16_t resp_max)
{
  uint16_t start;
  uint16_t qty;
  uint8_t byte_cnt;
  uint32_t end_addr;
  AppCtrlBatch_t batch;
  AppErr_t err;

  /* 先确保响应缓冲区足够，避免产生无响应的状态副作用 */
  if (resp_max < 12U)
  {
    RecordStatDrop();
    return 0U;
  }

  if (req_len < 13U)
  {
    return BuildException(req, MB_FC_WRITE_MULTI, MB_EXC_ILLEGAL_VAL, resp, resp_max);
  }

  start = ReadBe16(&req[8]);
  qty = ReadBe16(&req[10]);
  byte_cnt = req[12];
  if ((qty < 1U) || (qty > 123U) || ((uint16_t)byte_cnt != (uint16_t)(qty * 2U)) ||
      (req_len != (uint16_t)(13U + byte_cnt)))
  {
    return BuildException(req, MB_FC_WRITE_MULTI, MB_EXC_ILLEGAL_VAL, resp, resp_max);
  }

  end_addr = (uint32_t)start + (uint32_t)qty - 1UL;

  /* 单独处理 0x01F0 OTA 控制字 */
  if ((start == REG_OTA_CTRL) && (end_addr == REG_OTA_CTRL))
  {
    uint16_t val = ReadBe16(&req[13]);
    if (val != REG_OTA_MAGIC)
    {
      return BuildException(req, MB_FC_WRITE_MULTI, MB_EXC_ILLEGAL_VAL, resp, resp_max);
    }
    if (AppOta_IsOtaBuild() != 0U)
    {
      if (AppOta_ScheduleReboot(1U) == APP_OK)
      {
        Bsp_CliPrintf("[MODBUS] OTA 0xA55A accepted via 0x10, entering Bootloader.\r\n");
        resp[0] = req[0];
        resp[1] = req[1];
        resp[2] = 0x00U;
        resp[3] = 0x00U;
        WriteBe16(&resp[4], 6U);
        resp[6] = req[6];
        resp[7] = MB_FC_WRITE_MULTI;
        WriteBe16(&resp[8], start);
        WriteBe16(&resp[10], qty);
        RecordStatOk(MB_FC_WRITE_MULTI);
        return 12U;
      }
      return BuildException(req, MB_FC_WRITE_MULTI, MB_EXC_SLAVE_FAIL, resp, resp_max);
    }
    Bsp_CliPrintf("[MODBUS] OTA control word 0xA55A verified via 0x10 (single-app build).\r\n");
    return BuildException(req, MB_FC_WRITE_MULTI, MB_EXC_SLAVE_FAIL, resp, resp_max);
  }

  if ((start < REG_RW_START) || (end_addr > REG_RW_END))
  {
    return BuildException(req, MB_FC_WRITE_MULTI, MB_EXC_ILLEGAL_ADDR, resp, resp_max);
  }

  memset(&batch, 0, sizeof(batch));
  batch.from_modbus = 1U;

  for (uint16_t i = 0U; i < qty; i++)
  {
    uint16_t addr = (uint16_t)(start + i);
    uint16_t val = ReadBe16(&req[13U + (i * 2U)]);

    err = StageRwRegister(&batch, addr, val);
    if (err != APP_OK)
    {
      return BuildException(req, MB_FC_WRITE_MULTI, ErrToModbusExc(err), resp, resp_max);
    }
  }

  /* 单锁完成跨字段联合校验（含 DR-07 阈值对与模式+启停组合）并原子提交 */
  err = AppCtrl_ApplyBatch(&batch);
  if (err != APP_OK)
  {
    return BuildException(req, MB_FC_WRITE_MULTI, ErrToModbusExc(err), resp, resp_max);
  }

  resp[0] = req[0];
  resp[1] = req[1];
  resp[2] = 0x00U;
  resp[3] = 0x00U;
  resp[4] = 0x00U;
  resp[5] = 0x06U; /* UnitID(1) + FC(1) + StartAddr(2) + Qty(2) */
  resp[6] = req[6];
  resp[7] = MB_FC_WRITE_MULTI;
  WriteBe16(&resp[8], start);
  WriteBe16(&resp[10], qty);

  RecordStatOk(MB_FC_WRITE_MULTI);
  return 12U;
}

uint16_t ModbusTcp_HandleFrame(const uint8_t *req, uint16_t req_len,
                               uint8_t *resp, uint16_t resp_max)
{
  uint16_t proto_id;
  uint16_t mbap_len;
  uint8_t fc;

  if ((req == NULL) || (resp == NULL) || (req_len < 8U) || (resp_max < 9U))
  {
    RecordStatDrop();
    return 0U;
  }

  proto_id = ReadBe16(&req[2]);
  mbap_len = ReadBe16(&req[4]);
  if ((proto_id != 0x0000U) || (mbap_len < 2U) || (mbap_len != (uint16_t)(req_len - 6U)))
  {
    /* MBAP 协议标识非 0 或长度域与实际帧不符时静默丢弃 */
    RecordStatDrop();
    return 0U;
  }

  fc = req[7];
  switch (fc)
  {
    case MB_FC_READ_HOLDING:
    case MB_FC_READ_INPUT:
      return HandleReadRegs(req, req_len, fc, resp, resp_max);

    case MB_FC_WRITE_SINGLE:
      return HandleWriteSingle(req, req_len, resp, resp_max);

    case MB_FC_WRITE_MULTI:
      return HandleWriteMulti(req, req_len, resp, resp_max);

    default:
      return BuildException(req, fc, MB_EXC_ILLEGAL_FUNC, resp, resp_max);
  }
}

void ModbusTcp_GetStats(ModbusTcpStats_t *out)
{
  uint32_t primask;

  if (out == NULL)
  {
    return;
  }

  primask = __get_PRIMASK();
  __disable_irq();
  *out = s_stats;
  __set_PRIMASK(primask);
}
