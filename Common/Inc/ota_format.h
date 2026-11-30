/**
 * @file    ota_format.h
 * @brief   SmartEdge_F407 IAP/OTA 共享 Flash 分区定义与 512 B 固件镜像头结构
 * @date    2026-11-30
 * @note    本文件由独立 Bootloader 与主工程 App 共同引用（唯一真源），严禁依赖 HAL 或 FreeRTOS；
 *          镜像头按 Cortex-M4 SCB->VTOR 硬件要求严格填充至 512 B（0x200），保证 App 向量表
 *          位于 0x0802_0200（0x200 整数倍），杜绝硬件截断 VTOR 低 9 位引发 HardFault
 */

#ifndef OTA_FORMAT_H
#define OTA_FORMAT_H

#include <stddef.h>
#include <stdint.h>

/** @brief STM32F407VGT6 片内 1024 KB Flash 分区起始地址与容量定义（严格对齐 HW 2.2 节） */
#define OTA_FLASH_BOOT_ADDR     (0x08000000UL) /**< Bootloader 分区基址（Sector 0..2） */
#define OTA_FLASH_BOOT_SIZE     (48UL * 1024UL) /**< Bootloader 分区容量：48 KB */
#define OTA_FLASH_META_PRI_ADDR (0x0800C000UL) /**< OTA 元数据主区基址（Sector 3，16 KB） */
#define OTA_FLASH_META_PRI_SIZE (16UL * 1024UL) /**< OTA 元数据主区容量：16 KB */
#define OTA_FLASH_META_BAK_ADDR (0x08010000UL) /**< OTA 元数据备份区基址（Sector 4，64 KB） */
#define OTA_FLASH_META_BAK_SIZE (64UL * 1024UL) /**< OTA 元数据备份区容量：64 KB */
#define OTA_FLASH_SLOT_A_ADDR   (0x08020000UL) /**< Slot A App 运行槽基址（Sector 5..7） */
#define OTA_FLASH_SLOT_B_ADDR   (0x08080000UL) /**< Slot B OTA 下载槽基址（Sector 8..10） */
#define OTA_FLASH_SLOT_SIZE     (384UL * 1024UL) /**< Slot A/B 单槽容量：384 KB */
#define OTA_FLASH_CFG_ADDR      (0x080E0000UL) /**< Sector 11 掉电配置区基址（128 KB） */

/** @brief 固件镜像头魔数、版本号、硬件目标 ID 与尺寸约束 */
#define OTA_IMG_MAGIC        (0x53454F54UL) /**< ASCII "SEOT" */
#define OTA_IMG_HEADER_VER   (0x0001U)      /**< 镜像头结构版本号 */
#define OTA_IMG_HEADER_SIZE  (512UL)        /**< 固定 512 B（0x200）以满足 VTOR 对齐 */
#define OTA_HW_ID_F407       (0x46343037UL) /**< ASCII "F407"（STM32F407VGT6） */
#define OTA_FLASH_SLOT_A_VTOR (OTA_FLASH_SLOT_A_ADDR + OTA_IMG_HEADER_SIZE) /**< 0x0802_0200 */
#define OTA_PAYLOAD_MIN_SIZE (512UL)        /**< 最小合法 App 载荷字节数（至少含向量表） */
#define OTA_PAYLOAD_MAX_SIZE (OTA_FLASH_SLOT_SIZE - OTA_IMG_HEADER_SIZE) /**< 最大 392,704 B */

/** @brief 跨重启交接与试运行策略常量 */
#define OTA_REQ_MAGIC         (0x4F544131UL) /**< 写入 RTC_BKP_DR2 的升级请求魔数 "OTA1" */
#define OTA_MAX_BOOT_ATTEMPTS (3U)           /**< TRIAL_BOOT 连续未自确认最大允许次数 */

/** @brief STM32F407 主 SRAM 合法地址范围（用于跳转前核查 App 初始栈顶 MSP） */
#define OTA_SRAM_BASE_ADDR (0x20000000UL) /**< 128 KB 主 SRAM 起始地址 */
#define OTA_SRAM_END_ADDR  (0x20020000UL) /**< 128 KB 主 SRAM 结束地址（栈顶允许指向此值） */

/** @brief 将主/次/修订三段版本号打包为 32 位整数便于比较与持久化 */
#define OTA_MAKE_VERSION(maj, min, pat)                                                \
  ((((uint32_t)(maj) & 0xFFUL) << 16) | (((uint32_t)(min) & 0xFFUL) << 8) |            \
   ((uint32_t)(pat) & 0xFFUL))

/** @brief 固件镜像头部结构（总长严格 512 字节，置于 Slot A/B 起始 0x000..0x1FF） */
typedef struct __attribute__((aligned(4)))
{
  uint32_t magic;              /**< [0..3]     固定魔数 OTA_IMG_MAGIC (0x53454F54) */
  uint16_t header_ver;         /**< [4..5]     头结构版本 OTA_IMG_HEADER_VER (1) */
  uint16_t header_size;        /**< [6..7]     固定 512（0x200） */
  uint32_t hw_id;              /**< [8..11]    目标硬件标识 OTA_HW_ID_F407 (0x46343037) */
  uint8_t fw_major;            /**< [12]       固件主版本号 */
  uint8_t fw_minor;            /**< [13]       固件次版本号 */
  uint8_t fw_patch;            /**< [14]       固件修订版本号 */
  uint8_t flags;               /**< [15]       预留标志位（当前填 0） */
  uint32_t build_timestamp;    /**< [16..19]   构建 UTC Unix 时间戳（秒） */
  uint32_t image_size;         /**< [20..23]   紧随头部后的纯 App 载荷字节数 */
  uint32_t load_addr;          /**< [24..27]   镜像槽起始加载地址（固定 0x08020000） */
  uint32_t vtor_addr;          /**< [28..31]   App 向量表地址（固定 0x08020200） */
  uint32_t image_crc32;        /**< [32..35]   App 载荷 IEEE CRC32 校验和 */
  uint8_t image_sha256[32];    /**< [36..67]   App 载荷 SHA-256 摘要 */
  char git_rev[16];            /**< [68..83]   短 Git 提交号（以 '\0' 结尾） */
  uint8_t reserved_info[168];  /**< [84..251]  前 256 字节保留扩展区（填 0） */
  uint32_t header_crc32;       /**< [252..255] 前 252 字节 IEEE CRC32 校验和 */
  uint8_t vtor_pad[256];       /**< [256..511] 零填充区，将头部对齐至 512 B (0x200) */
} OtaImageHeader_t;

_Static_assert(sizeof(OtaImageHeader_t) == OTA_IMG_HEADER_SIZE,
               "OtaImageHeader_t must be 512 bytes for Cortex-M4 VTOR 0x200 alignment");
_Static_assert(offsetof(OtaImageHeader_t, header_crc32) == 252U,
               "header_crc32 must reside at byte offset 252");

/**
 * @brief  校验 512 字节固件镜像头字段合法性与 header_crc32
 * @param[in] hdr 待校验的镜像头指针（非空）
 * @return uint8_t 1 合法；0 非法（魔数/芯片 ID/长度/地址/CRC32 任一不匹配）
 */
uint8_t OtaFormat_ValidateHeader(const OtaImageHeader_t *hdr);

/**
 * @brief  校验 App 向量表首两字（初始栈顶 MSP 与 Reset_Handler 入口地址）是否合法
 * @param[in] msp           App 向量表第 0 字（初始主栈指针）
 * @param[in] reset_handler App 向量表第 1 字（复位向量，Thumb 模式 bit0 须为 1）
 * @return uint8_t          1 合法；0 非法（禁止跳转，防止硬错误变砖）
 */
uint8_t OtaFormat_ValidateVectorTable(uint32_t msp, uint32_t reset_handler);

#endif /* OTA_FORMAT_H */
