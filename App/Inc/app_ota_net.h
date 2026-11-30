/**
 * @file    app_ota_net.h
 * @brief   App 内以太网 TCP 远程 OTA 服务端接口（独立端口 5020，挂载于 NetTask select 循环）
 * @date    2026-11-30
 * @note    1. 零新增 FreeRTOS 任务，仅占用 1 监听 + 1 客户端 Socket（在 MEMP_NUM_NETCONN=8 裕量内）；
 *          2. 帧格式统一为小端 16 B 帧头 + 0..1024 B 载荷 + 4 B IEEE CRC32，最大单帧 1044 B；
 *          3. 单工程直烧模式（SMARTEDGE_OTA_APP==0）同样允许响应 CMD_QUERY 以便上位机识别模式，
 *             但 CMD_BEGIN / CMD_REBOOT 会明确返回 OTA_NET_ST_NOT_OTA
 */

#ifndef APP_OTA_NET_H
#define APP_OTA_NET_H

#include <stdint.h>
#include "lwip/sockets.h"

/** @brief 以太网远程 OTA TCP 监听端口（与 Modbus TCP 502 彻底解耦） */
#define APP_OTA_NET_PORT (5020U)

/** @brief 帧协议魔数（小端字节序内存布局为 ASCII "OTAP"） */
#define OTA_NET_MAGIC (0x5041544FUL)

/** @brief 协议版本号 */
#define OTA_NET_PROTO_VER (1U)

/** @brief 帧头长度、帧尾 CRC32 长度、最大载荷长度与整帧最大长度（单位：字节） */
#define OTA_NET_HDR_SIZE    (16U)
#define OTA_NET_CRC_SIZE    (4U)
#define OTA_NET_MAX_PAYLOAD (1024U)
#define OTA_NET_FRAME_MAX   (OTA_NET_HDR_SIZE + OTA_NET_MAX_PAYLOAD + OTA_NET_CRC_SIZE)

/** @brief OTA 客户端无报文空闲回收超时（单位：ms，30 s 防断连僵死占锁） */
#define OTA_NET_CLIENT_IDLE_MS (30000UL)

/** @brief 响应命令字最高位掩码（RespCmd = ReqCmd | 0x80） */
#define OTA_NET_RESP_BIT (0x80U)

/** @brief CMD_REBOOT 标志位：bit0=1 写 RTC_BKP_DR2 进 YMODEM 菜单，0 为正常重启安装 Slot B */
#define OTA_NET_REBOOT_FLAG_YMODEM (0x01U)

/** @brief 以太网 OTA 协议命令枚举 */
typedef enum
{
  OTA_NET_CMD_QUERY = 0x01U,  /**< 查询设备芯片、固件版本、OTA 元数据与会话状态 */
  OTA_NET_CMD_BEGIN = 0x02U,  /**< 提交 512 B 镜像头预检并开启 Slot B 写入会话 */
  OTA_NET_CMD_DATA = 0x03U,   /**< 分片下发 .ota 数据流（<= 1024 B，支持幂等重传与偏移对齐） */
  OTA_NET_CMD_FINISH = 0x04U, /**< 触发 Slot B 全量 SHA-256 校验并提交 PENDING_INSTALL */
  OTA_NET_CMD_REBOOT = 0x05U, /**< 先回复 ACK，再排期 200 ms 后安全停机复位 */
  OTA_NET_CMD_ABORT = 0x06U   /**< 主动中止当前上传会话并释放 OTA_OWNER_NET 锁 */
} OtaNetCmd_t;

/** @brief 以太网 OTA 协议响应状态码枚举 */
typedef enum
{
  OTA_NET_ST_OK = 0x00U,          /**< 操作成功 */
  OTA_NET_ST_BAD_CMD = 0x01U,     /**< 不支持的命令字 */
  OTA_NET_ST_BAD_PARAM = 0x02U,   /**< 载荷长度或参数非法 */
  OTA_NET_ST_BAD_CRC = 0x03U,     /**< 帧尾 IEEE CRC32 校验失败 */
  OTA_NET_ST_BAD_STATE = 0x04U,   /**< 当前会话状态不允许该操作 */
  OTA_NET_ST_BAD_HDR = 0x05U,     /**< 512 B 镜像头不合法或与 total_size/芯片不匹配 */
  OTA_NET_ST_BAD_OFFSET = 0x06U,  /**< 写入偏移不连续（arg0 返回设备期望的 next_offset） */
  OTA_NET_ST_BUSY = 0x07U,        /**< 另一通道正在升级或系统正在重启 */
  OTA_NET_ST_NOT_OTA = 0x08U,     /**< 当前为单工程直烧固件，未启用双槽 OTA 模式 */
  OTA_NET_ST_FLASH_ERR = 0x09U,   /**< 片内 Flash 擦除或编程校验失败 */
  OTA_NET_ST_VERIFY_FAIL = 0x0AU  /**< Slot B 整包 CRC32 / SHA-256 校验失败 */
} OtaNetStatus_t;

/** @brief 16 字节固定协议帧头（小端序，跨主机/MCU 零填充字节） */
typedef struct __attribute__((packed, aligned(4)))
{
  uint32_t magic;       /**< [0..3]   固定 OTA_NET_MAGIC (0x5041544F) */
  uint8_t ver;          /**< [4]      固定 OTA_NET_PROTO_VER (1) */
  uint8_t cmd;          /**< [5]      命令字（响应帧置位 bit7） */
  uint8_t status;       /**< [6]      请求填 0；响应填 OtaNetStatus_t */
  uint8_t flags;        /**< [7]      命令扩展标志位（CMD_REBOOT bit0） */
  uint16_t seq;         /**< [8..9]   请求序号（响应原样回显） */
  uint16_t payload_len; /**< [10..11] 紧随帧头的载荷长度（0..1024） */
  uint32_t arg0;        /**< [12..15] 命令专用 32 位参数（total_size / offset / next_offset 等） */
} OtaNetFrameHdr_t;

_Static_assert(sizeof(OtaNetFrameHdr_t) == OTA_NET_HDR_SIZE, "OtaNetFrameHdr_t must be 16 bytes");

/** @brief CMD_QUERY 响应载荷（固定 48 字节小端序） */
typedef struct __attribute__((packed, aligned(4)))
{
  uint32_t hw_id;          /**< [0..3]   目标硬件 ID（OTA_HW_ID_F407） */
  uint8_t fw_major;        /**< [4]      当前运行主版本号 */
  uint8_t fw_minor;        /**< [5]      当前运行次版本号 */
  uint8_t fw_patch;        /**< [6]      当前运行修订号 */
  uint8_t is_ota_build;    /**< [7]      1=OTA Slot A 模式，0=单工程直烧模式 */
  uint8_t meta_state;      /**< [8]      最新元数据状态 OtaMetaState_t */
  uint8_t boot_attempts;   /**< [9]      当前 TRIAL_BOOT 尝试计数（0..3） */
  uint8_t active_owner;    /**< [10]     当前 Slot B 占用者 OtaOwner_t */
  uint8_t last_source;     /**< [11]     最近一次升级来源 OtaSource_t */
  uint32_t meta_seq;       /**< [12..15] 最新元数据序号 */
  uint32_t slot_max_size;  /**< [16..19] Slot B 总容量（393216 B） */
  uint16_t chunk_size;     /**< [20..21] 推荐单帧数据载荷大小（1024 B） */
  uint16_t modbus_status;  /**< [22..23] 当前 0x01F0 状态字（0..4） */
  uint32_t uptime_sec;     /**< [24..27] 系统累计运行秒数 */
  uint32_t session_offset; /**< [28..31] 活跃以太网下载会话已写字节偏移（无会话为 0） */
  char git_rev[16];        /**< [32..47] Slot A 镜像头短 Git 提交号（以 '\0' 结尾） */
} OtaNetQueryResp_t;

_Static_assert(sizeof(OtaNetQueryResp_t) == 48U, "OtaNetQueryResp_t must be 48 bytes");

/** @brief 以太网 OTA 服务端运行诊断统计（供 CLI net 命令线程安全读取） */
typedef struct
{
  uint8_t listen_ready;     /**< 端口 5020 监听 Socket 是否就绪 */
  uint8_t client_connected; /**< 当前是否已有 OTA 客户端连接 */
  uint8_t session_active;   /**< 是否存在进行中的 Slot B 下载会话 */
  uint32_t peer_ip;         /**< 已连接客户端 IPv4（网络字节序） */
  uint32_t bytes_written;   /**< 当前会话已写入字节数 */
  uint32_t total_size;      /**< 当前会话声明总字节数 */
  uint32_t rx_frames;       /**< 累计收到合法请求帧数 */
  uint32_t err_frames;      /**< 累计异常/拒绝帧数 */
} OtaNetStats_t;

/**
 * @brief  初始化以太网 OTA 服务端内部状态（在 NetTask 启动时调用一次）
 */
void AppOtaNet_Init(void);

/**
 * @brief  创建并绑定 TCP 端口 5020 监听 Socket（幂等，若已监听直接返回 1）
 * @return uint8_t 1 监听就绪；0 创建或绑定失败
 */
uint8_t AppOtaNet_EnsureListen(void);

/**
 * @brief  查询端口 5020 监听 Socket 是否已处于监听态
 * @return uint8_t 1 监听中；0 未监听
 */
uint8_t AppOtaNet_IsListening(void);

/**
 * @brief  关闭当前 OTA 客户端连接并安全中止任何在途 OTA_OWNER_NET 会话
 * @note   用于网络配置切换（IP 变更）或客户端断开/超时清理
 */
void AppOtaNet_CloseClient(void);

/**
 * @brief  关闭端口 5020 监听 Socket 与活跃客户端，同时释放 OTA_OWNER_NET 会话
 * @note   用于物理链路 DOWN（拔网线）或低功耗挂起
 */
void AppOtaNet_CloseServer(void);

/**
 * @brief  将 OTA 监听与客户端描述符加入 NetTask 的 select() 读集合
 * @param[in,out] readfds select 读集合指针
 * @param[in,out] max_fd  当前最大描述符（必要时更新）
 */
void AppOtaNet_FillFdSet(fd_set *readfds, int *max_fd);

/**
 * @brief  处理 select() 返回的 OTA 监听与客户端可读事件
 * @param[in] readfds select 返回的就绪读集合
 * @param[in] now     当前系统毫秒节拍（osKernelGetTickCount）
 */
void AppOtaNet_ProcessFdSet(const fd_set *readfds, uint32_t now);

/**
 * @brief  巡检 OTA 客户端 30 s 无报文空闲超时并自动回收连接与释放下载锁
 * @param[in] now 当前系统毫秒节拍
 */
void AppOtaNet_PollTimeout(uint32_t now);

/**
 * @brief  线程安全地获取以太网 OTA 服务端诊断统计快照
 * @param[out] out 输出统计结构体指针（非空）
 */
void AppOtaNet_GetStats(OtaNetStats_t *out);

#endif /* APP_OTA_NET_H */
