/**
 * @file    app_monitor.h
 * @brief   系统监控与 5 核心任务 IWDG 心跳监督接口定义（defaultTask）
 * @date    2026-11-29
 * @note    M5 阶段负责：
 *          1. 打印开机横幅、检测 OTA 标志并投递首条 BOOT 复位原因日志；
 *          2. 待核心任务就绪后启动约 4.0 s IWDG，并以 5 位心跳位图（HB_MASK_ALL=0x1F）监督
 *             Control / FanSim / Sensor / Net / HMI 五大核心任务（刻意排除 LogTask）；
 *          3. 响应 CLI "wdt hang <task>" 注入受控卡死，记录卡死位图至 RTC_BKP_DR3 后停喂触发复位；
 *          4. 维持 LED2 1 Hz 心跳、1 s Uptime/RTC 更新、2 s 配置防抖保存与 10 s 趋势/CSV 快照
 */

#ifndef APP_MONITOR_H
#define APP_MONITOR_H

#include <stdint.h>
#include "app_err.h"

/**
 * @brief  系统监控任务主循环（由 freertos.c 的 StartDefaultTask 在 MX_LWIP_Init 之后调用）
 * @note   本函数永不返回
 */
void App_MonitorTask(void);

/**
 * @brief  受监核心任务上报一次存活心跳（原子置位，线程安全、无锁）
 * @param[in] hb_bit 任务心跳位（HB_BIT_CONTROL / FANSIM / SENSOR / NET / HMI）
 */
void AppMonitor_FeedBit(uint32_t hb_bit);

/**
 * @brief  检查当前任务是否被 CLI 注入了卡死测试；若已注入则进入永久阻塞等待硬件 IWDG 复位
 * @param[in] hb_bit 当前任务对应的心跳位（含 HB_BIT_MONITOR）
 * @note   正常运行时仅执行一次原子读与按位与，零额外开销
 */
void AppMonitor_CheckHang(uint32_t hb_bit);

/**
 * @brief  由 CLI 命令 "wdt hang <task>" 注入指定任务的受控卡死标志
 * @param[in] hb_bit 目标任务位（HB_BIT_CONTROL..HB_BIT_MONITOR）
 * @return AppErr_t  APP_OK 注入成功；APP_ERR_PARAM 位参数非法
 */
AppErr_t AppMonitor_InjectHang(uint32_t hb_bit);

/**
 * @brief  通知监控任务刚刚完成了 Sector 11 擦写，授予下 1 个监督周期宽限以防 1~2 s 取指阻塞误报卡死
 */
void AppMonitor_NotifyFlashErase(void);

/**
 * @brief  读取最近一次 1 s 周期采样到的 5 任务心跳位图（供 CLI 诊断查看）
 * @return uint32_t 5 位心跳快照（正常为 0x1F）
 */
uint32_t AppMonitor_GetLastHbMask(void);

/**
 * @brief  将卡死任务位图格式化为英文可读短名称（如 "CTRL"、"NET"、"MON"、"CTRL+HMI"）
 * @param[in]  mask    任务位图（HB_BIT_* 组合）
 * @param[out] buf     输出字符串缓冲（非空）
 * @param[in]  buf_len 缓冲总长度（建议 >= 32）
 * @return const char* 指向 buf 的指针（出错时返回 "NONE"）
 */
const char *AppMonitor_HungMaskStr(uint16_t mask, char *buf, uint16_t buf_len);

#endif /* APP_MONITOR_H */
