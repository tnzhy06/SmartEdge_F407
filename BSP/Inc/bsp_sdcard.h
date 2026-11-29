/**
 * @file    bsp_sdcard.h
 * @brief   板载 SDIO TF 卡检测、挂载与 CSV 文件追加写入板级驱动接口
 * @date    2026-11-29
 * @note    依赖 CubeMX 生成的 sdio.h、fatfs.h、PD3 (SD_CARD_DET) 与 DMA2 Stream3/6；
 *          所有 FatFs 对象（SDFatFS/SDFile）位于默认 128 KB 主 RAM，严禁放入 CCMRAM；
 *          本驱动非线程安全，写入接口仅限 LogTask 单线程调用，Bsp_SdGetDiag() 线程安全
 */

#ifndef BSP_SDCARD_H
#define BSP_SDCARD_H

#include <stdint.h>
#include "app_err.h"

/** @brief TF 卡驱动运行诊断快照结构体（供 CliTask 跨任务安全查询） */
typedef struct
{
  uint8_t inserted;      /**< PD3 物理插卡状态（1=已插卡，0=未插卡） */
  uint8_t mounted;       /**< FatFs 挂载状态（1=已挂载就绪，0=未挂载） */
  uint8_t card_type;     /**< SD 卡类型（HAL CardType：0=SDSC，1=SDHC/SDXC） */
  uint8_t last_fresult;  /**< 最近一次 FatFs 操作返回码（FRESULT） */
  uint32_t capacity_mb;  /**< 卡总容量（单位：MB） */
  uint32_t free_mb;      /**< 文件系统剩余可用空间（单位：MB） */
  uint32_t mount_cnt;    /**< 累计成功挂载次数 */
  uint32_t write_ok_cnt; /**< 累计成功写入并 f_sync 的记录条数 */
  uint32_t write_err_cnt;/**< 累计挂载/写入失败次数 */
  char cur_file[32];     /**< 当前打开的 CSV 文件路径（如 "0:/logs/20261129.csv"） */
} BspSdDiag_t;

/**
 * @brief  读取板载 TF 卡槽物理插拔检测引脚 PD3（低电平表示已插入）
 * @return uint8_t 1 表示已插入 TF 卡，0 表示未插卡
 */
uint8_t Bsp_SdIsInserted(void);

/**
 * @brief  查询 TF 卡 FatFs 是否处于已挂载就绪态
 * @return uint8_t 1 表示已挂载，0 表示未挂载
 */
uint8_t Bsp_SdIsMounted(void);

/**
 * @brief  复位 SDIO 外设并立即挂载板载 TF 卡 FatFs 文件系统
 * @return AppErr_t APP_OK 挂载成功；APP_ERR_NOT_RDY 未插卡；APP_ERR_IO 硬件或文件系统错误
 * @note   挂载成功后自动确保 "0:/logs" 目录存在，并刷新容量与剩余空间诊断快照
 * @warning 仅限 LogTask 或低功耗恢复单线程调用，禁止在中断或持 sysMutex 时调用
 */
AppErr_t Bsp_SdMount(void);

/**
 * @brief  关闭当前打开的日志文件、卸载 FatFs 并释放 SDIO 外设
 * @note   用于热拔卡清理、写入异常恢复以及低功耗/OTA 停机前安全刷盘卸载
 */
void Bsp_SdUnmount(void);

/**
 * @brief  向指定路径的 CSV 文件追加一行记录并立即 f_sync() 落盘
 * @param[in] path   目标文件路径（如 "0:/logs/20261129.csv"，非空）
 * @param[in] header 若文件为空（新建）时先写入的首行表头字符串（可为 NULL）
 * @param[in] line   待追加的 CSV 数据行字符串（非空，需自带 "\r\n"）
 * @return AppErr_t  APP_OK 写入并同步成功；APP_ERR_NOT_RDY 未挂载/卡已拔出；APP_ERR_IO 写入错误
 * @note   同路径保持长打开句柄以减少目录扇区反复查找，跨日切换路径时自动关闭旧文件打开新文件
 * @warning 仅限 LogTask 单线程调用
 */
AppErr_t Bsp_SdAppendLine(const char *path, const char *header, const char *line);

/**
 * @brief  查询 "0:/logs" 目录是否可用（决定日志存放在 0:/logs/ 还是根目录 0:/）
 * @return uint8_t 1 表示 "0:/logs" 目录可用，0 表示回退根目录
 */
uint8_t Bsp_SdHasLogsDir(void);

/**
 * @brief  线程安全地获取 TF 卡驱动诊断快照（短临界区拷贝，不访问 SDIO 硬件）
 * @param[out] out 输出诊断结构体指针（非空）
 */
void Bsp_SdGetDiag(BspSdDiag_t *out);

/**
 * @brief  SDIO / DMA2 Stream3 / DMA2 Stream6 中断服务完成后置通知钩子
 * @note   仅在 Core/Src/stm32f4xx_it.c 的 USER CODE 块中调用；当 hsd 回到 READY 时通过线程标志唤醒等待任务
 */
void Bsp_SdNotifyFromIsr(void);

#endif /* BSP_SDCARD_H */
