/**
 * @file    app_logger.h
 * @brief   TF 卡 CSV 日志异步记录任务（LogTask）与非阻塞事件投递接口
 * @date    2026-11-29
 * @note    依赖 CubeMX 生成的 logQueueHandle（16 项 × 48 B）与 bsp_sdcard；
 *          FatFs 访问严格收敛于 LogTask 单线程，不纳入 IWDG 监督，拔卡/坏卡绝不阻塞业务或触发复位
 */

#ifndef APP_LOGGER_H
#define APP_LOGGER_H

#include <stdint.h>
#include "app_err.h"
#include "bsp_sdcard.h"

/** @brief 日志事件分类枚举 */
typedef enum
{
  LOG_EVT_PERIODIC = 0U, /**< 10 s 周期常规快照 */
  LOG_EVT_BOOT     = 1U, /**< 系统启动与复位原因记录 */
  LOG_EVT_MODE     = 2U, /**< 控制模式切换（AUTO/MANUAL） */
  LOG_EVT_FAULT    = 3U, /**< 传感器/CAN 故障置位或恢复事件 */
  LOG_EVT_CONFIG   = 4U, /**< 配置保存或手动测试事件 */
  LOG_EVT_SNTP     = 5U, /**< SNTP 校时成功事件 */
  LOG_EVT_OTA      = 6U  /**< OTA 升级请求事件 */
} LogEvent_t;

/** @brief 日志任务状态机状态枚举 */
typedef enum
{
  LOG_SD_NO_CARD  = 0U, /**< 未插卡或等待插卡去抖 */
  LOG_SD_READY    = 1U, /**< TF 卡已挂载并正常写盘 */
  LOG_SD_ERR_WAIT = 2U, /**< 挂载/写盘出错，5 s 退避重试中 */
  LOG_SD_SUSPEND  = 3U  /**< 已响应 OTA/低功耗请求安全卸载挂起 */
} LogSdState_t;

/** @brief 投递至 logQueue 的定长日志消息结构体（严格等于 CubeMX 队列项大小 48 B） */
typedef struct
{
  uint32_t rtc_unix;    /**< 记录时刻的本地 UTC+8 RTC Unix 时间戳（秒） */
  int16_t temp_x10;     /**< 当前温度（0.1 °C，有符号） */
  uint16_t humi_x10;    /**< 当前湿度（0.1 %RH） */
  uint16_t target_rpm;  /**< 当前生效目标转速（RPM） */
  uint16_t actual_rpm;  /**< CAN2 反馈实测转速（RPM） */
  uint16_t fault_mask;  /**< 综合故障位掩码 */
  uint8_t sensor_valid; /**< 传感器数据有效标志（1/0） */
  uint8_t ctrl_mode;    /**< 控制模式（CtrlMode_t） */
  uint8_t fan_state;    /**< 风扇运行状态（FanState_t） */
  uint8_t reset_reason; /**< 系统复位原因（ResetReason_t） */
  uint8_t event_type;   /**< 事件分类（LogEvent_t） */
  uint8_t reserved;     /**< 保留对齐字节 */
  char tag[28];         /**< 以 '\0' 结尾的事件短标签（如 "BOOT"、"FAULT_STALL_SET"） */
} LogMsg_t;

_Static_assert(sizeof(LogMsg_t) == 48U, "LogMsg_t size must match CubeMX logQueue item size 48");

/** @brief 日志服务运行统计快照（供 CLI log / status 命令展示） */
typedef struct
{
  uint8_t sd_state;     /**< 当前状态机状态（LogSdState_t） */
  uint32_t posted_cnt;  /**< 累计入队成功条数 */
  uint32_t written_cnt; /**< 累计成功落盘条数 */
  uint32_t drop_cnt;    /**< 队列满丢弃条数 */
  uint32_t queued_now;  /**< 当前队列待写条数 */
  BspSdDiag_t sd_diag;  /**< 底层 TF 卡硬件与 FatFs 诊断快照 */
} AppLogStats_t;

/**
 * @brief  向 logQueue 非阻塞投递一条带完整系统快照的 CSV 日志记录
 * @param[in] evt 事件分类
 * @param[in] tag 事件标签字符串（可为 NULL，NULL 时按 evt 自动填默认标签）
 * @note   timeout = 0 绝不阻塞调用方；队列满时静默计数丢弃
 * @warning 禁止在中断上下文调用，禁止在持有 sysMutex 时调用
 */
void AppLog_PostEvent(LogEvent_t evt, const char *tag);

/**
 * @brief  请求 LogTask 排空队列并安全卸载 TF 卡，有界等待完成（供 OTA / 低功耗挂起使用）
 * @param[in] timeout_ms 最长等待毫秒数
 * @return AppErr_t      APP_OK 已安全刷盘卸载；APP_ERR_TIMEOUT 超时未完成（自动回滚挂起请求）
 * @note   由 LogTask 单线程执行 FatFs 卸载，彻底避免跨任务并发访问非重入 FatFs
 */
AppErr_t AppLog_SuspendAndFlush(uint32_t timeout_ms);

/**
 * @brief  解除挂起状态，允许 LogTask 恢复自动检测与挂载 TF 卡（供低功耗恢复调用）
 */
void AppLog_Resume(void);

/**
 * @brief  获取日志任务与底层 TF 卡的线程安全运行统计快照
 * @param[out] out 输出统计结构体指针（非空）
 */
void AppLog_GetStats(AppLogStats_t *out);

/**
 * @brief  将日志状态机枚举转为英文短字符串
 * @param[in] state LogSdState_t 枚举值
 * @return const char* 英文描述（"NO_CARD" / "READY" / "ERR_WAIT" / "SUSPEND"）
 */
const char *AppLog_StateStr(LogSdState_t state);

/**
 * @brief  TF 卡日志任务主循环（由 Core/Src/freertos.c 的 StartLogTask 直接调用）
 * @note   本函数永不返回；刻意不纳入 IWDG 监督以实现存储异常完全隔离
 */
void App_LogTask(void);

#endif /* APP_LOGGER_H */
