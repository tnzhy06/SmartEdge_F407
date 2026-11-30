/**
 * @file    app_ota.h
 * @brief   App 侧 IAP / OTA 双槽状态管理、试运行自确认、Slot B 写入事务与安全切入 Bootloader 接口
 * @date    2026-11-30
 * @note    1. 分区基址、512 B 镜像头与 64 B 元数据记录统一引用 Common/Inc/ota_format.h 与 ota_meta.h；
 *          2. 兼容两种构建模式：
 *             - SMARTEDGE_OTA_APP == 0（默认单工程 0x0800_0000 直烧）：保留原 v1.0.0 行为；
 *             - SMARTEDGE_OTA_APP == 1（OTA Slot A 0x0802_0200）：启用试运行自确认、Slot B 写入事务、
 *               Modbus 0x01F0 异步进 Bootloader 及以太网/TF 卡升级底层支撑
 */

#ifndef APP_OTA_H
#define APP_OTA_H

#include <stdint.h>
#include "app_err.h"
#include "ota_format.h"
#include "ota_meta.h"

/** @brief 兼容既有宏别名，统一映射至 Common/Inc/ota_format.h 单一真源 */
#define OTA_FLASH_APP_ADDR   OTA_FLASH_SLOT_A_ADDR
#define OTA_FLASH_SLOTB_ADDR OTA_FLASH_SLOT_B_ADDR
#define OTA_VTOR_OFFSET      (OTA_FLASH_SLOT_A_VTOR - OTA_FLASH_BOOT_ADDR)

/** @brief 单次 AppOta_SessionWrite 允许写入的最大分片长度（4 KB，确保单次至多触发 1 个新扇区擦除） */
#define APP_OTA_WRITE_CHUNK_MAX (4096UL)

/** @brief Modbus 0x01F0 读取返回状态编码 */
#define OTA_MODBUS_ST_SINGLE      (0U) /**< 非 OTA 单工程直烧模式 */
#define OTA_MODBUS_ST_TRIAL       (1U) /**< OTA 模式：TRIAL_BOOT 试运行待确认 */
#define OTA_MODBUS_ST_CONFIRMED   (2U) /**< OTA 模式：已确认稳定运行 */
#define OTA_MODBUS_ST_DOWNLOADING (3U) /**< OTA 模式：正在向 Slot B 写入新固件 */
#define OTA_MODBUS_ST_REBOOTING   (4U) /**< OTA 模式：已排期或正在执行安全停机重启 */

/** @brief 占用 Slot B 写入事务的互斥持有者标识（防止以太网 OTA 与 TF 卡升级并发撞车） */
typedef enum
{
  OTA_OWNER_NONE = 0U, /**< 空闲无活跃下载会话 */
  OTA_OWNER_NET = 1U,  /**< 由 NetTask 以太网 TCP OTA 会话持有 */
  OTA_OWNER_SD = 2U    /**< 由 LogTask TF 卡离线升级持有 */
} OtaOwner_t;

/**
 * @brief  查询当前固件是否以 OTA Slot A 模式（0x0802_0200）编译运行
 * @return uint8_t 1 为 OTA 双槽模式，0 为单工程直烧模式
 */
uint8_t AppOta_IsOtaBuild(void);

/**
 * @brief  获取当前运行固件的三段语义版本号（优先取 Slot A 有效镜像头，兜底取编译宏）
 * @param[out] maj 主版本号输出指针（允许为 NULL）
 * @param[out] min 次版本号输出指针（允许为 NULL）
 * @param[out] pat 修订版本号输出指针（允许为 NULL）
 */
void AppOta_GetRunningVersion(uint8_t *maj, uint8_t *min, uint8_t *pat);

/**
 * @brief  从 Sector 3（主区）及 Sector 4（回卷备份区）读取最新有效 OTA 元数据记录
 * @param[out] out_rec 输出最新元数据记录（单工程模式或空片时填充默认 IDLE 记录且 seq = 0）
 * @return uint8_t     1 找到有效持久化记录；0 尚无记录或单工程模式
 */
uint8_t AppOta_ReadMeta(OtaMetaRecord_t *out_rec);

/**
 * @brief  完整校验 Slot A 或 Slot B 镜像（512 B 镜像头 + 向量表 + CRC32 + SHA-256）
 * @param[in]  slot_addr 槽位基址（OTA_FLASH_SLOT_A_ADDR 或 OTA_FLASH_SLOT_B_ADDR）
 * @param[out] out_hdr   可选输出镜像头副本（允许为 NULL）
 * @return uint8_t       1 合法完整；0 无效或损坏
 */
uint8_t AppOta_VerifySlot(uint32_t slot_addr, OtaImageHeader_t *out_hdr);

/**
 * @brief  查询当前是否处于 TRIAL_BOOT 试运行待确认态
 * @return uint8_t 1 处于试运行待确认态；0 非试运行态或非 OTA 模式
 */
uint8_t AppOta_IsTrialPending(void);

/**
 * @brief  确认当前运行于 Slot A 的试运行固件已稳定运行，将元数据原子推进至 CONFIRMED
 * @return AppErr_t APP_OK 确认成功或已处于 IDLE/CONFIRMED；APP_ERR_NOT_RDY 非 OTA 模式；
 *                  APP_ERR_BUSY 下载/停机或元数据写锁正忙；APP_ERR_PERM 当前为待安装/恢复态；
 *                  APP_ERR_IO Slot A 校验或写盘失败
 * @note   由 defaultTask 在 5 核心任务连续健康运行满 15 s 后自动调用，也可经 CLI 'ota confirm' 手动调用
 */
AppErr_t AppOta_ConfirmRunningImage(void);

/**
 * @brief  获取供 Modbus TCP 寄存器 0x01F0 读请求返回的实时 OTA 状态字
 * @return uint16_t OTA_MODBUS_ST_* 枚举值
 */
uint16_t AppOta_GetModbusStatusWord(void);

/**
 * @brief  在系统开机早期检查并清除 RTC_BKP_DR2 中的 OTA 交接请求标志
 * @return uint8_t 1 表示本次开机检测到 OTA_REQ_MAGIC（已清除），0 表示无标志
 */
uint8_t AppOta_ConsumeBootFlag(void);

/**
 * @brief  查询当前是否已进入 OTA 安全停机复位序列（供 defaultTask 跳过配置/元数据刷盘防争用）
 * @return uint8_t 1 正在停机重启；0 正常运行
 */
uint8_t AppOta_IsShuttingDown(void);

/**
 * @brief  异步排期延迟 ~200 ms 后安全停机重启进入 Bootloader（供 Modbus 0x01F0 或 TCP OTA 先回 ACK）
 * @param[in] set_dr2_magic 非 0 时写入 RTC_BKP_DR2=OTA_REQ_MAGIC 进串口 YMODEM 菜单；
 *                          0 时仅软复位由 Bootloader 自动安装 PENDING_INSTALL
 * @return AppErr_t         APP_OK 排期成功；APP_ERR_NOT_RDY 非 OTA 模式；APP_ERR_BUSY 升级或重启在途
 */
AppErr_t AppOta_ScheduleReboot(uint8_t set_dr2_magic);

/**
 * @brief  在 defaultTask 周期轮询中检查是否到达异步重启时刻并原子切入安全停机复位
 * @note   仅响应 AppOta_ScheduleReboot() 排期；若其他任务已进入停机则立即返回，绝不阻塞监控任务
 */
void AppOta_PollDeferredReboot(void);

/**
 * @brief  原子尝试立即进入安全停机并重启（若当前有下载会话、延迟重启排期或停机在途则拒绝）
 * @param[in] set_dr2_magic 非 0 写 RTC_BKP_DR2 = OTA_REQ_MAGIC；0 不写（供 PENDING_INSTALL 自动搬运）
 * @return AppErr_t         若抢占成功则直接执行停机并软复位不会返回；若正忙返回 APP_ERR_BUSY
 */
AppErr_t AppOta_TryShutdownAndReboot(uint8_t set_dr2_magic);

/**
 * @brief  执行 OTA 升级前安全停机与标志交接流程（兼容既有 M5 接口，内部经原子入口防打断下载/ACK）
 */
void App_OtaRequestUpgrade(void);

/**
 * @brief  查询当前占用 Slot B 写入事务的模块（以太网 / TF 卡 / 空闲）
 * @return OtaOwner_t 当前持有者
 */
OtaOwner_t AppOta_GetActiveOwner(void);

/**
 * @brief  将 Slot B 会话持有者枚举转换为简短可读英文字符串
 * @param[in] owner 持有者枚举
 * @return const char* "NONE" / "NET" / "SD" / "UNKNOWN"
 */
const char *AppOta_OwnerStr(OtaOwner_t owner);

/**
 * @brief  开启一次向 Slot B 写入新固件的互斥事务会话
 * @param[in] owner      请求持有者（OTA_OWNER_NET 或 OTA_OWNER_SD）
 * @param[in] total_size 待写入 .ota 总字节数（含 512 B 头，范围 1024..393216）
 * @return AppErr_t      APP_OK 会话创建成功；APP_ERR_NOT_RDY 非 OTA 模式；
 *                       APP_ERR_BUSY 另一通道正在升级或重启已排期；APP_ERR_PARAM 参数非法
 */
AppErr_t AppOta_SessionBegin(OtaOwner_t owner, uint32_t total_size);

/**
 * @brief  顺序向 Slot B 写入一段固件分片（按需单扇区擦除，内部按 1 KB 切片编程保调度与看门狗安全）
 * @param[in] owner  会话持有者（必须与 SessionBegin 一致）
 * @param[in] offset 相对 Slot B 基址的写入偏移（必须等于当前已写字节数且 4 字节对齐）
 * @param[in] data   待写入数据缓冲区（非空）
 * @param[in] len    写入字节数（1..APP_OTA_WRITE_CHUNK_MAX，非末片必须为 4 的倍数）
 * @return AppErr_t  APP_OK 写入成功；APP_ERR_PERM/PARAM/IO 失败（头校验失败会自动中止会话）
 */
AppErr_t AppOta_SessionWrite(OtaOwner_t owner, uint32_t offset, const uint8_t *data, uint32_t len);

/**
 * @brief  结束 Slot B 写入事务：执行全量 SHA-256 校验并原子写入 PENDING_INSTALL 元数据
 * @param[in] owner 会话持有者
 * @param[in] src   升级来源（仅允许 OTA_SRC_ETH 或 OTA_SRC_SD）
 * @return AppErr_t APP_OK 校验通过且元数据落盘成功；否则返回错误码并释放会话
 */
AppErr_t AppOta_SessionCommit(OtaOwner_t owner, OtaSource_t src);

/**
 * @brief  主动中止当前 Slot B 写入会话并释放占用锁
 * @param[in] owner 会话持有者
 */
void AppOta_SessionAbort(OtaOwner_t owner);

#endif /* APP_OTA_H */
