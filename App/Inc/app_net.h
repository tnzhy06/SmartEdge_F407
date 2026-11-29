/**
 * @file    app_net.h
 * @brief   网络服务任务（NetTask）接口定义：PHY 热插拔、静态 IP/DHCP、SNTP 校时与 Modbus TCP
 * @date    2026-11-28
 * @note    严格遵守 SAD 第 5.4 节与 SDD 第 6.6 节：单任务 BSD Socket select(200 ms) 支撑最多 3 个
 *          并发 Modbus TCP 客户端（端口 502，60 s 空闲回收），所有 LwIP 核心状态变更受 LOCK_TCPIP_CORE 保护
 */

#ifndef APP_NET_H
#define APP_NET_H

#include <stdint.h>
#include "app_err.h"
#include "bsp_eth.h"

/** @brief Modbus TCP 监听端口（标准 502 端口） */
#define APP_NET_MODBUS_PORT 502U

/** @brief Modbus TCP 最大并发客户端连接数（对齐 SDD 6.6 节） */
#define APP_NET_MAX_CLIENTS 3U

/** @brief 客户端无报文空闲回收超时（单位：ms，60 s 防僵尸连接） */
#define APP_NET_CLIENT_IDLE_MS 60000U

/** @brief 网络服务运行态诊断快照（供 CLI status / net 命令无锁竞争读取） */
typedef struct
{
  uint8_t link_up;           /**< 物理链路连通标志（1=UP，0=DOWN） */
  uint8_t link_mode;         /**< 协商速率与双工模式（BspEthLinkMode_t） */
  uint8_t use_dhcp;          /**< 当前配置寻址模式（1=DHCP，0=STATIC） */
  uint8_t sntp_running;      /**< SNTP 客户端是否已启动（1=运行中） */
  uint8_t sntp_synced;       /**< 是否已至少完成一次 SNTP 成功校时 */
  uint8_t active_clients;    /**< 当前活跃 Modbus TCP 客户端数量（0..3） */
  uint8_t listen_ready;      /**< 端口 502 监听 Socket 是否就绪（1=监听中） */
  uint32_t ipv4_addr;        /**< 当前生效 IPv4（网络字节序） */
  uint32_t netmask;          /**< 当前生效子网掩码（网络字节序） */
  uint32_t gateway;          /**< 当前生效默认网关（网络字节序） */
  uint32_t dns0;             /**< 当前生效主 DNS（网络字节序） */
  uint32_t dns1;             /**< 当前生效备 DNS（网络字节序） */
  uint32_t cfg_ntp_ip;       /**< 配置的自定义局域网 NTP IP（0 表示公网域名池） */
  uint32_t sntp_sync_cnt;    /**< 累计 SNTP 校时成功次数 */
  uint32_t sntp_last_unix;   /**< 最近一次校时写入的本地 UTC+8 Unix 时间戳 */
  uint32_t client_peers[APP_NET_MAX_CLIENTS]; /**< 已连接客户端 IPv4（未占用为 0） */
} AppNetStatus_t;

/**
 * @brief  网络服务任务主循环（由 Core/Src/freertos.c 的 StartNetTask 直接调用）
 * @note   本函数永不返回；无网线或未接 ETH 模块时安全运行于 LINK_DOWN 态，绝不拖垮其他任务
 */
void App_NetTask(void);

/**
 * @brief  LwIP SNTP 校时成功回调入口（由 lwipopts.h 中 SNTP_SET_SYSTEM_TIME 宏调用）
 * @param[in] utc_sec NTP 服务器返回的 UTC Unix 秒级时间戳
 * @note   运行于 LwIP tcpip_thread 上下文；仅做边界检验与原子投递，由 NetTask 异步写 RTC 防阻塞
 */
void AppNet_OnSntpTime(uint32_t utc_sec);

/**
 * @brief  请求 NetTask 立即触发一次 SNTP 网络校时（供 CLI sntp sync 调用）
 */
void AppNet_RequestSntpSync(void);

/**
 * @brief  请求 NetTask 重新加载 Sector 11 网络配置并立即生效（供 CLI net / cfg reset 调用）
 */
void AppNet_RequestReconfig(void);

/**
 * @brief  线程安全地获取当前网络服务诊断快照
 * @param[out] out 输出状态结构体指针（非空）
 */
void AppNet_GetStatus(AppNetStatus_t *out);

/**
 * @brief  请求 NetTask 安全关闭客户端/SNTP、同步 Link Down 并停机 ETH MAC（供低功耗挂起调用）
 * @param[in] timeout_ms 等待 NetTask 进入挂起态的超时时间（单位：ms）
 * @return AppErr_t APP_OK 已安全挂起；APP_ERR_TIMEOUT 超时（自动回滚挂起请求）
 * @note   保证所有 LwIP / ETH MAC 启停均在 NetTask + LOCK_TCPIP_CORE() 内单线程完成
 */
AppErr_t AppNet_Suspend(uint32_t timeout_ms);

/**
 * @brief  解除 NetTask 低功耗挂起态，恢复链路轮询与自动重连
 */
void AppNet_Resume(void);

#endif /* APP_NET_H */
