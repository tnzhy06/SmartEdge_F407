/**
 * @file    app_ota.h
 * @brief   IAP / OTA 固件升级分区规划宏与安全切换入口桩接口定义
 * @date    2026-11-29
 * @note    严格遵循 SRS EXT-OTA-001/002、HW 2.2 节与 SDD 6.8 节分区规划：
 *          - 本阶段单工程直烧 0x0800_0000；后续引入 Bootloader 时仅需修改链接脚本
 *            FLASH 起始地址为 OTA_FLASH_APP_ADDR 并启用 SCB->VTOR = OTA_VTOR_OFFSET
 */

#ifndef APP_OTA_H
#define APP_OTA_H

#include <stdint.h>

/** @brief 预留 Flash 四分区基址与尺寸宏（总容量 1024 KB，STM32F407VGT6） */
#define OTA_FLASH_BOOT_ADDR  (0x08000000UL) /**< Bootloader 区（48 KB，Sector 0..2） */
#define OTA_FLASH_APP_ADDR   (0x08020000UL) /**< App 运行槽（384 KB，Sector 5..7） */
#define OTA_FLASH_SLOTB_ADDR (0x08080000UL) /**< OTA 下载槽（384 KB，Sector 8..10） */
#define OTA_FLASH_CFG_ADDR   (0x080E0000UL) /**< 参数配置区（128 KB，Sector 11） */

/** @brief 后续迁移至 Bootloader 架构时的中断向量表重定位偏移 */
#define OTA_VTOR_OFFSET (OTA_FLASH_APP_ADDR - OTA_FLASH_BOOT_ADDR)

/** @brief 写入 RTC_BKP_DR2 的升级请求魔数（ASCII "OTA1"） */
#define OTA_REQ_MAGIC (0x4F544131UL)

/**
 * @brief  在系统开机早期检查并清除 RTC_BKP_DR2 中的 OTA 交接请求标志
 * @return uint8_t 1 表示本次开机检测到 OTA_REQ_MAGIC（已清除），0 表示无标志
 */
uint8_t AppOta_ConsumeBootFlag(void);

/**
 * @brief  执行 OTA 升级前安全停机与标志交接流程（供 CLI "ota enter" 调用）
 * @note   流程：切换手动停风扇（等 300 ms 确保 CAN 停机帧发完）-> 刷盘脏配置（AppCfg_FlushIfDirty）->
 *         投递 OTA 日志并等待排空卸载 TF 卡（2000 ms）-> 写 RTC_BKP_DR2 = OTA_REQ_MAGIC -> 触发软复位
 * @warning 本函数最终会调用 NVIC_SystemReset() 不会返回
 */
void App_OtaRequestUpgrade(void);

#endif /* APP_OTA_H */
