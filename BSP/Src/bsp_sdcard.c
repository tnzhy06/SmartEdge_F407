/**
 * @file    bsp_sdcard.c
 * @brief   板载 SDIO TF 卡检测、RTOS 零竞态 DMA 块驱动、挂载与 CSV 追加写入实现
 * @date    2026-11-29
 * @note    严格遵守 DR-05 防坑约束并彻底消除 CubeMX 裸机 sd_diskio 模板的 RTOS 竞态隐患：
 *          - 自研 Diskio_drvTypeDef (s_sd_rtos_drv) 替代默认裸机 SD_Driver：
 *            * 传输前先清线程标志并置位活动标记，再启动 HAL_SD_*Blocks_DMA()，零抢占丢信号；
 *            * 使用 osThreadFlagsWait(100 ms 分片) 阻塞等待，零忙等不饿死 CliTask，且 100 ms 内感知热拔卡；
 *            * 接管 HAL_SD_ErrorCallback / BSP_SD_AbortCallback / SDIO & DMA ISR 完成通知；
 *            * 4 字节对齐快路径与 s_sd_scratch 非对齐慢路径均严格等待 HAL_SD_CARD_TRANSFER；
 *          - 挂载前通过 FATFS_UnLinkDriver/LinkDriver、SDIO 脉冲硬复位与显式 BSP_SD_Init() 实现可靠热插拔；
 *          - 每次 f_write() 后立即 f_sync()，确保突然断电不丢已记录数据
 */

#include "bsp_sdcard.h"
#include "bsp_driver_sd.h"
#include "cmsis_compiler.h"
#include "cmsis_os.h"
#include "fatfs.h"
#include "ff_gen_drv.h"
#include "main.h"
#include "sdio.h"
#include <stddef.h>
#include <string.h>

/** @brief 扇区大小（固定 512 B）、DMA 传输超时与热拔卡轮询分片（单位：ms） */
#define SD_RTOS_BLOCK_SIZE   512U
#define SD_RTOS_TIMEOUT_MS   2000U
#define SD_RTOS_WAIT_SLICE   100U

/** @brief SDIO DMA 中断唤醒线程标志位定义 */
#define SD_FLAG_XFER_OK      (1UL << 0)
#define SD_FLAG_XFER_ERR     (1UL << 1)
#define SD_FLAG_XFER_ALL     (SD_FLAG_XFER_OK | SD_FLAG_XFER_ERR)

/** @brief 4 字节对齐静态中转缓冲（置于默认 128 KB 主 RAM，仅供非对齐 FatFs 读写慢路径使用） */
static uint8_t s_sd_scratch[SD_RTOS_BLOCK_SIZE] __attribute__((aligned(4)));

/** @brief RTOS SDIO DMA 同步原语（中断写/任务消费） */
static osThreadId_t s_sd_wait_thread = NULL;
static uint8_t s_sd_xfer_active = 0U;

/** @brief 驱动内部挂载与打开文件状态（仅 LogTask 单线程修改） */
static uint8_t s_mounted = 0U;
static uint8_t s_file_open = 0U;
static uint8_t s_logs_dir_ok = 0U;
static char s_open_path[32];

/** @brief 供跨任务只读访问的诊断快照（由微秒级短临界区更新/读取） */
static BspSdDiag_t s_diag_cache;

/** @brief 内部实时维护的工作诊断副本 */
static BspSdDiag_t s_diag_work;

/* ==================== 1. RTOS 零竞态 FatFs 底层块驱动 ==================== */

/**
 * @brief  从中断上下文原子通知等待中的任务 SDIO DMA 传输结束或出错
 * @param[in] flag 要投递的线程标志（SD_FLAG_XFER_OK 或 SD_FLAG_XFER_ERR）
 */
static void NotifyXferDoneFromIsr(uint32_t flag)
{
  uint8_t expected = 1U;

  /* 通过原子 CAS 确保 SDIO/DMA 多个中断仅投递一次完成通知，无并发重复唤醒 */
  if (__atomic_compare_exchange_n(&s_sd_xfer_active, &expected, 0U, 0,
                                  __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
  {
    osThreadId_t tid = __atomic_load_n(&s_sd_wait_thread, __ATOMIC_ACQUIRE);
    if (tid != NULL)
    {
      (void)osThreadFlagsSet(tid, flag);
    }
  }
}

void Bsp_SdNotifyFromIsr(void)
{
  if ((__atomic_load_n(&s_sd_xfer_active, __ATOMIC_ACQUIRE) != 0U) &&
      (hsd.State == HAL_SD_STATE_READY))
  {
    uint32_t flag = (hsd.ErrorCode == HAL_SD_ERROR_NONE) ? SD_FLAG_XFER_OK : SD_FLAG_XFER_ERR;
    NotifyXferDoneFromIsr(flag);
  }
}

/**
 * @brief  覆盖 HAL SD 弱错误回调，捕获 DMA DME/错误等非 READY 异常并立即唤醒任务
 * @param[in] hsd_cb SD 句柄指针
 */
void HAL_SD_ErrorCallback(SD_HandleTypeDef *hsd_cb)
{
  (void)hsd_cb;
  NotifyXferDoneFromIsr(SD_FLAG_XFER_ERR);
}

/**
 * @brief  覆盖 BSP SD 弱中止回调，DMA 中止完成时立即以错误态唤醒等待任务
 */
void BSP_SD_AbortCallback(void)
{
  NotifyXferDoneFromIsr(SD_FLAG_XFER_ERR);
}

/**
 * @brief  非忙等轮询等待 SD 卡进入 HAL_SD_CARD_TRANSFER 传输就绪态
 * @param[in] timeout_ms 最大等待时间（单位：ms）
 * @return uint8_t 1 就绪，0 超时或已拔卡
 * @note   卡忙于内部 Flash 编程期间调用 osDelay(1) 主动让出 CPU，避免饿死低优先级 CliTask
 */
static uint8_t SdWaitCardReady(uint32_t timeout_ms)
{
  uint32_t start = osKernelGetTickCount();

  for (;;)
  {
    if ((Bsp_SdIsInserted() == 0U) || (hsd.State == HAL_SD_STATE_RESET))
    {
      return 0U;
    }
    if (HAL_SD_GetCardState(&hsd) == HAL_SD_CARD_TRANSFER)
    {
      return 1U;
    }
    if ((osKernelGetTickCount() - start) >= timeout_ms)
    {
      return 0U;
    }
    if (osKernelGetState() == osKernelRunning)
    {
      (void)osDelay(1U);
    }
  }
}

/**
 * @brief  执行一次 4 字节对齐的 SDIO DMA 块读或块写并阻塞等待完成与卡就绪
 * @param[in]     is_write 0=读，1=写
 * @param[in,out] buf      4 字节对齐的数据缓冲（主 RAM）
 * @param[in]     sector   起始逻辑扇区号（LBA）
 * @param[in]     count    连续扇区数（>= 1）
 * @return DRESULT RES_OK 成功，RES_ERROR 失败/超时/拔卡
 */
static DRESULT SdExecDmaBlocks(uint8_t is_write, uint8_t *buf, uint32_t sector, uint32_t count)
{
  HAL_StatusTypeDef hal_ret;
  uint32_t waited_ms = 0UL;
  uint32_t flags = 0UL;

  if (SdWaitCardReady(SD_RTOS_TIMEOUT_MS) == 0U)
  {
    return RES_ERROR;
  }

  /* 严格在启动 DMA 前记录当前线程、清空旧标志并置位活动标记，彻底消除高优先级抢占丢信号竞态 */
  __atomic_store_n(&s_sd_wait_thread, osThreadGetId(), __ATOMIC_RELEASE);
  (void)osThreadFlagsClear(SD_FLAG_XFER_ALL);
  __atomic_store_n(&s_sd_xfer_active, 1U, __ATOMIC_RELEASE);

  if (is_write != 0U)
  {
    hal_ret = HAL_SD_WriteBlocks_DMA(&hsd, buf, sector, count);
  }
  else
  {
    hal_ret = HAL_SD_ReadBlocks_DMA(&hsd, buf, sector, count);
  }

  if (hal_ret != HAL_OK)
  {
    __atomic_store_n(&s_sd_xfer_active, 0U, __ATOMIC_RELEASE);
    (void)HAL_SD_Abort(&hsd);
    return RES_ERROR;
  }

  /* 按 100 ms 分片阻塞等待中断通知：既零忙等，又能在写入中途拔卡后 100 ms 内快速中止退出 */
  while (waited_ms < SD_RTOS_TIMEOUT_MS)
  {
    flags = osThreadFlagsWait(SD_FLAG_XFER_ALL, osFlagsWaitAny, SD_RTOS_WAIT_SLICE);
    if ((flags & 0x80000000UL) == 0UL)
    {
      break;
    }
    waited_ms += SD_RTOS_WAIT_SLICE;
    if (Bsp_SdIsInserted() == 0U)
    {
      break;
    }
  }

  __atomic_store_n(&s_sd_xfer_active, 0U, __ATOMIC_RELEASE);

  if (((flags & 0x80000000UL) != 0UL) || ((flags & SD_FLAG_XFER_ERR) != 0UL) ||
      ((flags & SD_FLAG_XFER_OK) == 0UL))
  {
    (void)HAL_SD_Abort(&hsd);
    return RES_ERROR;
  }

  /* 无论读/写或快/慢路径，均等待 SD 卡退出内部编程/传输态回到 HAL_SD_CARD_TRANSFER */
  if (SdWaitCardReady(SD_RTOS_TIMEOUT_MS) == 0U)
  {
    return RES_ERROR;
  }

  return RES_OK;
}

/**
 * @brief  查询 SD 卡底层初始化与就绪状态（供 FatFs disk_initialize / disk_status 复用）
 * @param[in] lun 逻辑单元号（未使用）
 * @return DSTATUS 0 表示就绪，STA_NOINIT 表示未初始化或卡未在位
 */
static DSTATUS SdRtosStatus(BYTE lun)
{
  (void)lun;

  if ((Bsp_SdIsInserted() == 0U) || (hsd.State != HAL_SD_STATE_READY))
  {
    return STA_NOINIT;
  }

  return (HAL_SD_GetCardState(&hsd) == HAL_SD_CARD_TRANSFER) ? 0U : STA_NOINIT;
}

/**
 * @brief  FatFs 底层初始化回调（物理握手由 Bsp_SdMount 显式执行，此处实时复核硬件就绪态）
 * @param[in] lun 逻辑单元号（未使用）
 * @return DSTATUS 0 表示就绪，STA_NOINIT 表示不可用
 */
static DSTATUS SdRtosInitialize(BYTE lun)
{
  return SdRtosStatus(lun);
}

/**
 * @brief  FatFs 扇区读回调（支持 4 字节对齐多块 DMA 快路径与非对齐单块中转慢路径）
 * @param[in]  lun    逻辑单元号（未使用）
 * @param[out] buff   接收数据缓冲区
 * @param[in]  sector 起始扇区号
 * @param[in]  count  扇区数
 * @return DRESULT RES_OK 成功；RES_ERROR 失败
 */
static DRESULT SdRtosRead(BYTE lun, BYTE *buff, DWORD sector, UINT count)
{
  (void)lun;

  if ((buff == NULL) || (count == 0U))
  {
    return RES_PARERR;
  }

  if (((uintptr_t)buff & 3U) == 0U)
  {
    return SdExecDmaBlocks(0U, buff, (uint32_t)sector, (uint32_t)count);
  }

  /* 非 4 字节对齐缓冲经主 RAM 对齐中转缓冲逐扇区读取，每扇区均走完整等待与卡态核验 */
  for (UINT i = 0U; i < count; i++)
  {
    if (SdExecDmaBlocks(0U, s_sd_scratch, (uint32_t)(sector + i), 1UL) != RES_OK)
    {
      return RES_ERROR;
    }
    memcpy(buff + ((size_t)i * SD_RTOS_BLOCK_SIZE), s_sd_scratch, SD_RTOS_BLOCK_SIZE);
  }

  return RES_OK;
}

/**
 * @brief  FatFs 扇区写回调（支持 4 字节对齐多块 DMA 快路径与非对齐单块中转慢路径）
 * @param[in] lun    逻辑单元号（未使用）
 * @param[in] buff   待写入数据缓冲区
 * @param[in] sector 起始扇区号
 * @param[in] count  扇区数
 * @return DRESULT RES_OK 成功；RES_ERROR 失败
 */
static DRESULT SdRtosWrite(BYTE lun, const BYTE *buff, DWORD sector, UINT count)
{
  (void)lun;

  if ((buff == NULL) || (count == 0U))
  {
    return RES_PARERR;
  }

  if (((uintptr_t)buff & 3U) == 0U)
  {
    /* HAL 写接口签名不带 const，但 DMA 仅执行内存到外设只读传输 */
    return SdExecDmaBlocks(1U, (uint8_t *)(uintptr_t)buff, (uint32_t)sector, (uint32_t)count);
  }

  /* 非 4 字节对齐缓冲逐扇区拷入对齐中转缓冲后写入，并保证每扇区写完均等到卡编程完成 */
  for (UINT i = 0U; i < count; i++)
  {
    memcpy(s_sd_scratch, buff + ((size_t)i * SD_RTOS_BLOCK_SIZE), SD_RTOS_BLOCK_SIZE);
    if (SdExecDmaBlocks(1U, s_sd_scratch, (uint32_t)(sector + i), 1UL) != RES_OK)
    {
      return RES_ERROR;
    }
  }

  return RES_OK;
}

/**
 * @brief  FatFs 块设备控制接口（CTRL_SYNC / 容量与扇区几何参数查询）
 * @param[in]     lun  逻辑单元号（未使用）
 * @param[in]     cmd  控制命令码
 * @param[in,out] buff 参数缓冲区
 * @return DRESULT RES_OK / RES_NOTRDY / RES_PARERR / RES_ERROR
 */
static DRESULT SdRtosIoctl(BYTE lun, BYTE cmd, void *buff)
{
  HAL_SD_CardInfoTypeDef card_info = {0};

  if (SdRtosStatus(lun) != 0U)
  {
    return RES_NOTRDY;
  }

  switch (cmd)
  {
    case CTRL_SYNC:
      return (SdWaitCardReady(SD_RTOS_TIMEOUT_MS) != 0U) ? RES_OK : RES_ERROR;

    case GET_SECTOR_COUNT:
      if (buff == NULL)
      {
        return RES_PARERR;
      }
      if (HAL_SD_GetCardInfo(&hsd, &card_info) != HAL_OK)
      {
        return RES_ERROR;
      }
      *(DWORD *)buff = (DWORD)card_info.LogBlockNbr;
      return RES_OK;

    case GET_SECTOR_SIZE:
      if (buff == NULL)
      {
        return RES_PARERR;
      }
      if (HAL_SD_GetCardInfo(&hsd, &card_info) != HAL_OK)
      {
        return RES_ERROR;
      }
      *(WORD *)buff = (WORD)card_info.LogBlockSize;
      return RES_OK;

    case GET_BLOCK_SIZE:
      if (buff == NULL)
      {
        return RES_PARERR;
      }
      if (HAL_SD_GetCardInfo(&hsd, &card_info) != HAL_OK)
      {
        return RES_ERROR;
      }
      *(DWORD *)buff = (DWORD)(card_info.LogBlockSize / SD_RTOS_BLOCK_SIZE);
      return RES_OK;

    default:
      return RES_PARERR;
  }
}

/** @brief 自研零竞态 RTOS SDIO DMA 驱动表（挂接至 FatFs 盘符 0:/ 替代裸机模板） */
static const Diskio_drvTypeDef s_sd_rtos_drv = {
  SdRtosInitialize,
  SdRtosStatus,
  SdRtosRead,
  SdRtosWrite,
  SdRtosIoctl,
};

/* ==================== 2. 板级挂载、卸载与 CSV 写入封装 ==================== */

/**
 * @brief  将工作诊断副本原子同步到对外只读快照缓存
 */
static void PublishDiag(void)
{
  uint32_t primask;

  s_diag_work.inserted = Bsp_SdIsInserted();
  s_diag_work.mounted = s_mounted;
  (void)strncpy(s_diag_work.cur_file, s_open_path, sizeof(s_diag_work.cur_file) - 1U);
  s_diag_work.cur_file[sizeof(s_diag_work.cur_file) - 1U] = '\0';

  primask = __get_PRIMASK();
  __disable_irq();
  s_diag_cache = s_diag_work;
  __set_PRIMASK(primask);
}

/**
 * @brief  关闭当前保持打开的日志文件句柄（若卡仍在位则正常 f_close，卡已拔出则仅清理内存句柄防超时）
 */
static void CloseCurrentFile(void)
{
  if (s_file_open != 0U)
  {
    if (Bsp_SdIsInserted() != 0U)
    {
      (void)f_close(&SDFile);
    }
    else
    {
      memset(&SDFile, 0, sizeof(SDFile));
    }
    s_file_open = 0U;
  }
  s_open_path[0] = '\0';
}

/**
 * @brief  重新绑定自研 RTOS SD 驱动，强制复位 FatFs 内部的 disk.is_initialized[0] 缓存标志
 * @note   CubeMX diskio.c 在首次挂载成功后会锁死 disk.is_initialized[0]=1，f_mount(NULL) 不会清零；
 *         通过官方 FATFS_UnLinkDriver + FATFS_LinkDriver 即可在不改第三方源码的前提下干净复位并挂载 s_sd_rtos_drv
 */
static void ResetFatFsDriverState(void)
{
  if (FATFS_GetAttachedDriversNbr() > 0U)
  {
    (void)FATFS_UnLinkDriver(SDPath);
  }
  (void)FATFS_LinkDriver(&s_sd_rtos_drv, SDPath);
}

uint8_t Bsp_SdIsInserted(void)
{
  /* 天空星板载 TF 卡槽检测脚 PD3 有 47 kΩ 上拉，插入 TF 卡时短接到地呈低电平 */
  return (HAL_GPIO_ReadPin(SD_CARD_DET_GPIO_Port, SD_CARD_DET_Pin) == GPIO_PIN_RESET) ? 1U : 0U;
}

uint8_t Bsp_SdIsMounted(void)
{
  return __atomic_load_n(&s_mounted, __ATOMIC_ACQUIRE);
}

uint8_t Bsp_SdHasLogsDir(void)
{
  return __atomic_load_n(&s_logs_dir_ok, __ATOMIC_ACQUIRE);
}

AppErr_t Bsp_SdMount(void)
{
  FRESULT fr;
  HAL_SD_CardInfoTypeDef card_info = {0};
  FATFS *pfs = NULL;
  DWORD free_clust = 0UL;

  if (Bsp_SdIsInserted() == 0U)
  {
    s_diag_work.last_fresult = (uint8_t)FR_NOT_READY;
    PublishDiag();
    return APP_ERR_NOT_RDY;
  }

  /* 挂载前先彻底清理前次挂载、重置 FatFs 驱动表为 s_sd_rtos_drv 并硬复位 SDIO 外设 */
  CloseCurrentFile();
  (void)f_mount(NULL, SDPath, 0U);
  ResetFatFsDriverState();
  __atomic_store_n(&s_sd_xfer_active, 0U, __ATOMIC_RELEASE);
  if (hsd.State != HAL_SD_STATE_RESET)
  {
    (void)HAL_SD_DeInit(&hsd);
  }
  /* 强制脉冲复位 SDIO 外设寄存器并清空句柄，彻底清除拔卡中断传输后可能残留的 FIFO/状态机异常 */
  __HAL_RCC_SDIO_FORCE_RESET();
  __HAL_RCC_SDIO_RELEASE_RESET();
  memset(&hsd, 0, sizeof(hsd));
  MX_SDIO_SD_Init();

  /* 显式执行底层硬件握手与 4-bit 宽总线切换；若卡刚插入接触未稳则立即失败退出 */
  if (BSP_SD_Init() != MSD_OK)
  {
    if (hsd.State != HAL_SD_STATE_RESET)
    {
      (void)HAL_SD_DeInit(&hsd);
    }
    s_diag_work.last_fresult = (uint8_t)FR_NOT_READY;
    s_diag_work.write_err_cnt++;
    __atomic_store_n(&s_mounted, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&s_logs_dir_ok, 0U, __ATOMIC_RELEASE);
    PublishDiag();
    return APP_ERR_IO;
  }

  /* 硬件就绪后立即挂载 FAT32 分区表（opt=1 强制校验） */
  fr = f_mount(&SDFatFS, SDPath, 1U);
  s_diag_work.last_fresult = (uint8_t)fr;
  if (fr != FR_OK)
  {
    (void)f_mount(NULL, SDPath, 0U);
    if (hsd.State != HAL_SD_STATE_RESET)
    {
      (void)HAL_SD_DeInit(&hsd);
    }
    s_diag_work.write_err_cnt++;
    __atomic_store_n(&s_mounted, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&s_logs_dir_ok, 0U, __ATOMIC_RELEASE);
    PublishDiag();
    return APP_ERR_IO;
  }

  /* 确保 "0:/logs" 目录存在（符合 SRS 4.6 节规范）；若已存在返回 FR_EXIST 属正常 */
  fr = f_mkdir("0:/logs");
  if ((fr == FR_OK) || (fr == FR_EXIST))
  {
    __atomic_store_n(&s_logs_dir_ok, 1U, __ATOMIC_RELEASE);
  }
  else
  {
    __atomic_store_n(&s_logs_dir_ok, 0U, __ATOMIC_RELEASE);
  }

  /* 读取卡硬件容量与文件系统剩余空间用于串口诊断 */
  if (HAL_SD_GetCardInfo(&hsd, &card_info) == HAL_OK)
  {
    uint64_t total_bytes = (uint64_t)card_info.LogBlockNbr * (uint64_t)card_info.LogBlockSize;
    s_diag_work.card_type = (uint8_t)card_info.CardType;
    s_diag_work.capacity_mb = (uint32_t)(total_bytes / (1024ULL * 1024ULL));
  }

  if ((f_getfree(SDPath, &free_clust, &pfs) == FR_OK) && (pfs != NULL))
  {
    uint64_t free_bytes = (uint64_t)free_clust * (uint64_t)pfs->csize * 512ULL;
    s_diag_work.free_mb = (uint32_t)(free_bytes / (1024ULL * 1024ULL));
  }

  s_diag_work.mount_cnt++;
  s_diag_work.last_fresult = (uint8_t)FR_OK;
  __atomic_store_n(&s_mounted, 1U, __ATOMIC_RELEASE);
  PublishDiag();
  return APP_OK;
}

void Bsp_SdUnmount(void)
{
  CloseCurrentFile();
  (void)f_mount(NULL, SDPath, 0U);
  ResetFatFsDriverState();
  __atomic_store_n(&s_sd_xfer_active, 0U, __ATOMIC_RELEASE);
  if (hsd.State != HAL_SD_STATE_RESET)
  {
    (void)HAL_SD_DeInit(&hsd);
  }
  __HAL_RCC_SDIO_FORCE_RESET();
  __HAL_RCC_SDIO_RELEASE_RESET();
  __atomic_store_n(&s_mounted, 0U, __ATOMIC_RELEASE);
  __atomic_store_n(&s_logs_dir_ok, 0U, __ATOMIC_RELEASE);
  s_diag_work.capacity_mb = 0UL;
  s_diag_work.free_mb = 0UL;
  PublishDiag();
}

AppErr_t Bsp_SdAppendLine(const char *path, const char *header, const char *line)
{
  FRESULT fr;
  UINT bw = 0U;
  size_t len;

  if ((path == NULL) || (line == NULL))
  {
    return APP_ERR_PARAM;
  }

  if ((__atomic_load_n(&s_mounted, __ATOMIC_ACQUIRE) == 0U) || (Bsp_SdIsInserted() == 0U))
  {
    s_diag_work.last_fresult = (uint8_t)FR_NOT_READY;
    PublishDiag();
    return APP_ERR_NOT_RDY;
  }

  /* 跨日或首次写入时切换打开目标文件，同日复用已打开句柄降低 FAT 遍历次数 */
  if ((s_file_open == 0U) || (strcmp(s_open_path, path) != 0))
  {
    CloseCurrentFile();
    fr = f_open(&SDFile, path, (BYTE)(FA_OPEN_APPEND | FA_WRITE));
    s_diag_work.last_fresult = (uint8_t)fr;
    if (fr != FR_OK)
    {
      s_diag_work.write_err_cnt++;
      PublishDiag();
      return APP_ERR_IO;
    }
    s_file_open = 1U;
    (void)strncpy(s_open_path, path, sizeof(s_open_path) - 1U);
    s_open_path[sizeof(s_open_path) - 1U] = '\0';

    /* 新创建空文件时优先写入 CSV 首行表头 */
    if ((header != NULL) && (f_size(&SDFile) == 0UL))
    {
      size_t hdr_len = strlen(header);
      fr = f_write(&SDFile, header, (UINT)hdr_len, &bw);
      s_diag_work.last_fresult = (uint8_t)fr;
      if ((fr != FR_OK) || (bw != (UINT)hdr_len))
      {
        CloseCurrentFile();
        s_diag_work.write_err_cnt++;
        PublishDiag();
        return APP_ERR_IO;
      }
    }
  }

  len = strlen(line);
  fr = f_write(&SDFile, line, (UINT)len, &bw);
  s_diag_work.last_fresult = (uint8_t)fr;
  if ((fr != FR_OK) || (bw != (UINT)len))
  {
    CloseCurrentFile();
    s_diag_work.write_err_cnt++;
    PublishDiag();
    return APP_ERR_IO;
  }

  /* 每次写入后强制立即同步目录项与缓存扇区，彻底防止异常断电丢失日志 */
  fr = f_sync(&SDFile);
  s_diag_work.last_fresult = (uint8_t)fr;
  if (fr != FR_OK)
  {
    CloseCurrentFile();
    s_diag_work.write_err_cnt++;
    PublishDiag();
    return APP_ERR_IO;
  }

  s_diag_work.write_ok_cnt++;
  PublishDiag();
  return APP_OK;
}

void Bsp_SdGetDiag(BspSdDiag_t *out)
{
  uint32_t primask;

  if (out == NULL)
  {
    return;
  }

  primask = __get_PRIMASK();
  __disable_irq();
  *out = s_diag_cache;
  __set_PRIMASK(primask);

  /* 实时刷新 PD3 物理在位引脚电平，即使尚未轮询到 LogTask 也能立即看到真实插拔状态 */
  out->inserted = Bsp_SdIsInserted();
}
