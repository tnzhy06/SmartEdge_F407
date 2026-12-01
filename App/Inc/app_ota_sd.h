/**
 * @file    app_ota_sd.h
 * @brief   TF 卡离线 OTA 升级模块接口（运行于 LogTask 单线程，读取 0:/ota/app.bin 写入 Slot B）
 * @date    2026-11-30
 * @note    1. 受 FatFs _USE_LFN==0（8.3 短文件名）约束，升级源固定 0:/ota/app.bin，应用后改名为 0:/ota/app.bak；
 *          2. 所有 FatFs 读写严格在 LogTask 单线程执行，缓冲与 FIL 句柄均位于默认 128 KB 主 RAM（禁入 CCMRAM）；
 *          3. 提交 PENDING_INSTALL 后通过 AppOta_ScheduleReboot(0U) 交由 defaultTask 执行停机与卸载，
 *             彻底避免 LogTask 同步等待自身挂起产生自死锁
 */

#ifndef APP_OTA_SD_H
#define APP_OTA_SD_H

#include <stdint.h>
#include "app_err.h"

/** @brief TF 卡离线升级包路径（8.3 短文件名，兼容 FatFs _USE_LFN == 0） */
#define OTA_SD_FILE_PATH    "0:/ota/app.bin"

/** @brief 离线升级包写入 Slot B 并校验通过后的归档文件名（防下次启动循环刷机） */
#define OTA_SD_APPLIED_PATH "0:/ota/app.bak"

/**
 * @brief  向 LogTask 异步请求执行一次 TF 卡离线升级扫描（供 CLI 'ota sd [force]' 跨任务调用）
 * @param[in] force 0 常规模式（若与 Slot A SHA-256 相同则跳过）；1 强制重刷同版本包
 * @return AppErr_t APP_OK 请求已投递；APP_ERR_NOT_RDY 非 OTA 构建或 TF 卡未挂载；
 *                  APP_ERR_BUSY 已有升级会话或重启排期在途
 * @note   本函数不直接访问 FatFs，可安全在 CliTask 中调用
 */
AppErr_t AppOtaSd_RequestCheck(uint8_t force);

/**
 * @brief  消费挂起的手动 TF 卡离线升级请求（仅限 LogTask 调用）
 * @return uint8_t 0 无请求；1 常规检查；2 强制检查
 */
uint8_t AppOtaSd_ConsumeRequest(void);

/**
 * @brief  清除挂起的手动升级请求（用于拔卡或挂起时清理陈旧触发标志）
 */
void AppOtaSd_ClearRequest(void);

/**
 * @brief  在 LogTask 上下文中检测、全量校验 0:/ota/app.bin 并写入 Slot B 排期重启安装
 * @param[in] verbose 0 自动挂载静默模式（无文件不打扰日志）；1 手动触发详细输出模式
 * @param[in] force   0 与 Slot A SHA-256 一致时跳过；1 强制刷写
 * @return AppErr_t   APP_OK 跳过或成功提交排期重启；APP_ERR_NOT_RDY 无升级文件/非 OTA/未挂载；
 *                    APP_ERR_BUSY 另一通道正在升级；APP_ERR_IO 校验、读取、写入或改名失败
 * @warning 仅限 LogTask 单线程调用（FatFs _FS_REENTRANT == 0），严禁在其他任务或中断中调用
 */
AppErr_t AppOtaSd_CheckAndApply(uint8_t verbose, uint8_t force);

#endif /* APP_OTA_SD_H */
