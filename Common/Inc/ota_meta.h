/**
 * @file    ota_meta.h
 * @brief   OTA 元数据状态机与 64 B Append-Only 持久化记录结构定义
 * @date    2026-11-30
 * @note    Sector 3（16 KB，0x0800_C000）按 64 B 切分为 256 个顺序追加槽：
 *          - 常规状态迁移直接向下一个全 0xFF 空槽写入 64 B，耗时 < 1 ms 且零擦除；
 *          - 旧槽在 CRC32 写完前始终完整保留，天然具备掉电原子性；
 *          - 仅当 256 槽写满时先备份最新记录到 Sector 4（0x0801_0000）再擦除 Sector 3 回卷
 */

#ifndef OTA_META_H
#define OTA_META_H

#include <stddef.h>
#include <stdint.h>
#include "ota_format.h"

/** @brief 元数据魔数、记录尺寸与 Sector 3 槽位总数 */
#define OTA_META_MAGIC         (0x53454D54UL) /**< ASCII "SEMT" */
#define OTA_META_RECORD_SIZE   (64UL)         /**< 单条元数据记录固定 64 字节 */
#define OTA_META_SLOTS_PRI     (OTA_FLASH_META_PRI_SIZE / OTA_META_RECORD_SIZE) /**< 256 槽 */
#define OTA_META_SLOTS_BAK     (OTA_FLASH_META_BAK_SIZE / OTA_META_RECORD_SIZE) /**< 1024 槽 */

/** @brief OTA 双槽生命周期状态枚举 */
typedef enum
{
  OTA_STATE_IDLE = 0U,            /**< 初始/工厂态：直接校验并启动 Slot A */
  OTA_STATE_PENDING_INSTALL = 1U, /**< Slot B 已校验就绪，待 Bootloader 搬运至 Slot A */
  OTA_STATE_TRIAL_BOOT = 2U,      /**< 已搬运至 Slot A，待新 App 稳定运行后自确认 */
  OTA_STATE_CONFIRMED = 3U,       /**< 新 App 已自确认稳定运行 */
  OTA_STATE_RECOVERY = 4U         /**< 连续 3 次启动未自确认或槽无效，停留 Bootloader 救砖 */
} OtaMetaState_t;

/** @brief 触发本次固件写入的传输来源枚举 */
typedef enum
{
  OTA_SRC_NONE = 0U,   /**< 无 / 出厂烧录 */
  OTA_SRC_ETH = 1U,    /**< 以太网 TCP 远程 OTA（端口 5020） */
  OTA_SRC_SD = 2U,     /**< 板载 TF 卡离线升级（0:/ota/app.bin） */
  OTA_SRC_YMODEM = 3U  /**< Bootloader 串口 USART1 YMODEM 本地刷机 */
} OtaSource_t;

/** @brief Bootloader 搬运与启动校验错误码（记录于 last_err 便于多端溯源） */
typedef enum
{
  OTA_BERR_NONE = 0U,           /**< 无错误 */
  OTA_BERR_BAD_HDR = 1U,        /**< 镜像头字段或 header_crc32 非法 */
  OTA_BERR_BAD_SHA = 2U,        /**< 镜像载荷 SHA-256 或 CRC32 校验失败 */
  OTA_BERR_ERASE_FAIL = 3U,     /**< Flash 扇区擦除失败 */
  OTA_BERR_PROG_FAIL = 4U,      /**< Flash 编程写入失败 */
  OTA_BERR_VERIFY_FAIL = 5U,    /**< 搬运后 Slot A 回读校验失败 */
  OTA_BERR_TRIAL_EXCEEDED = 6U, /**< 试运行连续 3 次未确认触发防变砖拦截 */
  OTA_BERR_BAD_SLOT_A = 7U      /**< Slot A 镜像缺失或损坏 */
} OtaBootErr_t;

/** @brief 单条 OTA 元数据持久化记录（严格 64 字节，按 4 字节对齐） */
typedef struct __attribute__((aligned(4)))
{
  uint32_t magic;            /**< [0..3]   固定魔数 OTA_META_MAGIC (0x53454D54) */
  uint32_t seq;              /**< [4..7]   单调递增序号（>= 1，读取时取最大合法 seq） */
  uint8_t state;             /**< [8]      当前状态（OtaMetaState_t） */
  uint8_t boot_attempts;     /**< [9]      TRIAL_BOOT 累计启动尝试次数（0..3） */
  uint8_t last_source;       /**< [10]     最近一次升级来源（OtaSource_t） */
  uint8_t last_err;          /**< [11]     最近一次 Bootloader 错误码（OtaBootErr_t） */
  uint32_t target_size;      /**< [12..15] 目标固件纯载荷字节数 */
  uint8_t target_sha256[32]; /**< [16..47] 目标/当前确认固件的 SHA-256 摘要 */
  uint32_t fw_version_u32;   /**< [48..51] 打包版本号 (major<<16)|(minor<<8)|patch */
  uint8_t reserved[8];       /**< [52..59] 保留扩展字节（填 0） */
  uint32_t crc32;            /**< [60..63] 前 60 字节 IEEE CRC32 校验和 */
} OtaMetaRecord_t;

_Static_assert(sizeof(OtaMetaRecord_t) == OTA_META_RECORD_SIZE,
               "OtaMetaRecord_t must be 64 bytes");
_Static_assert(offsetof(OtaMetaRecord_t, crc32) == 60U,
               "OtaMetaRecord_t.crc32 must reside at byte offset 60");

/**
 * @brief  计算并填充 OtaMetaRecord_t 的魔数与尾部 IEEE CRC32
 * @param[in,out] rec 待签名的元数据记录指针（非空）
 */
void OtaMeta_FinalizeRecord(OtaMetaRecord_t *rec);

/**
 * @brief  校验单条元数据记录的魔数、序号、状态范围与 IEEE CRC32
 * @param[in] rec 待校验的元数据记录指针（非空）
 * @return uint8_t 1 有效；0 无效（含空槽全 0xFF 或写入中断半条记录）
 */
uint8_t OtaMeta_ValidateRecord(const OtaMetaRecord_t *rec);

/**
 * @brief  获取 OTA 元数据状态的可读英文字符串
 * @param[in] state 状态枚举值（OtaMetaState_t）
 * @return const char* 静态字符串常量
 */
const char *OtaMeta_StateStr(uint8_t state);

/**
 * @brief  获取升级来源的可读英文字符串
 * @param[in] src 来源枚举值（OtaSource_t）
 * @return const char* 静态字符串常量
 */
const char *OtaMeta_SourceStr(uint8_t src);

/**
 * @brief  获取 Bootloader 错误码的可读英文字符串
 * @param[in] err 错误码枚举值（OtaBootErr_t）
 * @return const char* 静态字符串常量
 */
const char *OtaMeta_ErrStr(uint8_t err);

#endif /* OTA_META_H */
