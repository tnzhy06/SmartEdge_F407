/**
 * @file    app_net.c
 * @brief   网络服务任务（NetTask）：以太网热插拔、IP/DHCP、SNTP、Modbus TCP 与 OTA TCP 服务端
 * @date    2026-11-30
 * @note    1. 统一在 NetTask 内经 LOCK_TCPIP_CORE() 管理 netif/DHCP/DNS/SNTP，避免多线程竞态；
 *          2. 单任务 select(200 ms) 同时承载 Modbus TCP (:502, 最多 3 路) 与远程 OTA TCP (:5020, 1 路)；
 *          3. 公网 NTP 域名解析由本模块以带代际号（s_dns_gen）的 dns_gethostbyname() 托管，
 *             向 LwIP sntp.c 仅传入解析后的 IP 且双槽写入，彻底规避 sntp_current_server 残留与在途 DNS 悬空定时器问题
 */

#include "app_net.h"
#include "app_cfg.h"
#include "app_data.h"
#include "app_logger.h"
#include "app_modbus_tcp.h"
#include "app_monitor.h"
#include "app_ota_net.h"
#include "bsp_eth.h"
#include "bsp_sys.h"
#include "bsp_uart_cli.h"
#include "cmsis_os.h"
#include "lwip.h"
#include "lwip/apps/sntp.h"
#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"
#include <stddef.h>
#include <string.h>

/** @brief CubeMX 在 LWIP/App/lwip.c 中定义的全局默认网卡对象 */
extern struct netif gnetif;

/** @brief 公网默认 SNTP 服务器域名（主备两台，中国大陆低延迟高可用） */
#define NET_NTP_HOST_PRIMARY   "ntp.aliyun.com"
#define NET_NTP_HOST_SECONDARY "ntp.tencent.com"

/** @brief 静态 IP 模式下备用公网 DNS（阿里公共 DNS 223.5.5.5，网络字节序） */
#define NET_FALLBACK_DNS_IPV4 APP_CFG_IPV4(223U, 5U, 5U, 5U)

/** @brief 北京时间时区偏移（UTC+8 = 28800 秒） */
#define NET_TZ_OFFSET_SEC (8UL * 3600UL)

/** @brief SNTP UTC 时间戳合法下限（2024-01-01 00:00:00 UTC）与上限（2098-12-31 00:00:00 UTC） */
#define NET_SNTP_MIN_UTC 1704067200UL
#define NET_SNTP_MAX_UTC 4070822400UL

/** @brief 定时轮询与超时常量（单位：ms） */
#define NET_SELECT_TMO_MS        200U
#define NET_SOCK_IO_TMO_MS       300U   /**< 缩至 300 ms，确保 3 客户端极端阻塞总时长 < 1 s 兼顾 M5 IWDG */
#define NET_DIAG_REFRESH_MS      1000U
#define NET_EVICT_IDLE_MS        5000U
#define NET_DNS_WAIT_TMO_MS      15000U
#define NET_SNTP_RETRY_DELAY_MS  5000U
#define NET_SNTP_FAILOVER_TMO_MS 35000U

/** @brief 单个 Modbus TCP 客户端连接槽（静态分配避免占用 NetTask 栈帧） */
typedef struct
{
  int fd;                             /**< Socket 描述符，-1 表示空闲 */
  uint32_t last_active_tick;          /**< 最近一次收到数据的系统毫秒节拍 */
  uint32_t peer_ip;                   /**< 对端客户端 IPv4（网络字节序） */
  uint16_t rx_len;                    /**< 当前已接收但未消费的粘包/半包字节数 */
  uint8_t rx_buf[MODBUS_TCP_ADU_MAX]; /**< 帧拼接缓冲区 */
} TcpClient_t;

/** @brief SNTP 域名解析与运行态状态机枚举 */
typedef enum
{
  SNTP_ST_IDLE = 0U,   /**< 空闲待启动 */
  SNTP_ST_DNS_WAIT,    /**< 等待异步 DNS 解析完成 */
  SNTP_ST_RUNNING,     /**< 已向 sntp.c 填入目标 IP 并运行周期轮询 */
  SNTP_ST_RETRY_WAIT   /**< DNS 解析失败退避等待切换备用域名 */
} SntpState_t;

/** @brief Modbus TCP 服务端状态与收发缓冲区（全部位于主 RAM 静态区） */
static int s_listen_fd = -1;
static TcpClient_t s_clients[APP_NET_MAX_CLIENTS];
static uint8_t s_tx_buf[MODBUS_TCP_ADU_MAX];

/** @brief 跨任务原子通知变量（由 tcpip_thread 或 CliTask 写入，NetTask 消费） */
static volatile uint8_t s_sntp_pending_flag = 0U;
static volatile uint32_t s_sntp_pending_utc = 0UL;
static volatile uint8_t s_sntp_sync_req = 0U;
static volatile uint8_t s_reconfig_req = 0U;
static volatile uint8_t s_pm_suspend_req = 0U;
static volatile uint8_t s_pm_suspended = 0U;

/** @brief 代际号保护的异步 DNS 解析结果（彻底隔离断网/重配后的在途过时 DNS 回调） */
static volatile uint32_t s_dns_gen = 1UL;
static volatile uint8_t s_dns_result = 0U; /**< 0=无结果，1=解析成功，2=解析失败 */
static volatile uint32_t s_dns_resolved_ip = 0UL;

/** @brief NetTask 运行期内部状态 */
static AppConfig_t s_net_cfg;
static uint8_t s_link_up = 0U;
static BspEthLinkMode_t s_link_mode = BSP_ETH_LINK_DOWN;
static SntpState_t s_sntp_state = SNTP_ST_IDLE;
static uint32_t s_sntp_state_tick = 0UL;
static uint8_t s_sntp_host_idx = 0U; /**< 0=ntp.aliyun.com，1=ntp.tencent.com */
static uint8_t s_sntp_synced = 0U;
static uint32_t s_sntp_sync_cnt = 0UL;
static uint32_t s_sntp_last_unix = 0UL;
static uint32_t s_last_logged_ip = 0UL;

/** @brief 线程安全缓存的网络诊断快照（仅 NetTask 写，CliTask 读） */
static AppNetStatus_t s_status_cache;

/**
 * @brief  递增异步 DNS 代际号（跳过 0），使所有在途旧 DNS 回调自动失效
 * @return uint32_t 最新有效代际号
 */
static uint32_t NextDnsGen(void)
{
  uint32_t next = __atomic_load_n(&s_dns_gen, __ATOMIC_RELAXED) + 1UL;
  if (next == 0UL)
  {
    next = 1UL;
  }
  __atomic_store_n(&s_dns_gen, next, __ATOMIC_RELEASE);
  return next;
}

/**
 * @brief  LwIP 异步 DNS 解析回调（运行于 tcpip_thread，仅校验代际号并原子投递结果）
 * @param[in] name   解析的主机名
 * @param[in] ipaddr 解析结果 IPv4（NULL 表示解析失败或超时）
 * @param[in] arg    发起请求时传入的代际号
 */
static void AppNet_DnsFoundCb(const char *name, const ip_addr_t *ipaddr, void *arg)
{
  uint32_t req_gen = (uint32_t)(uintptr_t)arg;

  (void)name;
  /* 若期间已发生断网、重配或新一次手动校时，直接静默忽略过时回调，杜绝悬空操作 */
  if (req_gen != __atomic_load_n(&s_dns_gen, __ATOMIC_ACQUIRE))
  {
    return;
  }

  if ((ipaddr != NULL) && !ip_addr_isany(ipaddr))
  {
    __atomic_store_n(&s_dns_resolved_ip, ip_2_ip4(ipaddr)->addr, __ATOMIC_RELEASE);
    __atomic_store_n(&s_dns_result, 1U, __ATOMIC_RELEASE);
  }
  else
  {
    __atomic_store_n(&s_dns_result, 2U, __ATOMIC_RELEASE);
  }
}

/**
 * @brief  关闭单个 Modbus TCP 客户端连接并重置槽位
 * @param[in,out] c 客户端槽指针
 */
static void CloseClient(TcpClient_t *c)
{
  if ((c != NULL) && (c->fd >= 0))
  {
    (void)lwip_close(c->fd);
    c->fd = -1;
    c->rx_len = 0U;
    c->peer_ip = 0UL;
    c->last_active_tick = 0UL;
  }
}

/**
 * @brief  关闭全部已连接的 Modbus TCP 客户端
 */
static void CloseAllClients(void)
{
  for (uint8_t i = 0U; i < APP_NET_MAX_CLIENTS; i++)
  {
    CloseClient(&s_clients[i]);
  }
}

/**
 * @brief  关闭 Modbus TCP 监听 Socket 与全部客户端
 */
static void CloseModbusServer(void)
{
  CloseAllClients();
  if (s_listen_fd >= 0)
  {
    (void)lwip_close(s_listen_fd);
    s_listen_fd = -1;
  }
}

/**
 * @brief  创建并绑定端口 502 的 Modbus TCP 监听 Socket（启用 SO_REUSEADDR 与短 accept 超时）
 * @return uint8_t 1 成功或已就绪，0 失败
 */
static uint8_t EnsureListenSocket(void)
{
  struct sockaddr_in addr;
  struct timeval accept_tv;
  int fd;
  int reuse = 1;

  if (s_listen_fd >= 0)
  {
    return 1U;
  }

  fd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd < 0)
  {
    return 0U;
  }

  /* 允许端口复用，避免网线闪断重连时因 TIME_WAIT 残留导致 bind(:502) 报错 */
  (void)lwip_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

  /* 为监听 Socket 亦设置短接收超时，避免 accept() 在异常竞态下长时间阻塞 NetTask */
  accept_tv.tv_sec = 0;
  accept_tv.tv_usec = (long)(NET_SOCK_IO_TMO_MS * 1000UL);
  (void)lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &accept_tv, sizeof(accept_tv));

  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(APP_NET_MODBUS_PORT);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);

  if (lwip_bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
  {
    (void)lwip_close(fd);
    return 0U;
  }

  if (lwip_listen(fd, 4) < 0)
  {
    (void)lwip_close(fd);
    return 0U;
  }

  s_listen_fd = fd;
  return 1U;
}

/**
 * @brief  完整发送指定字节数至 TCP Socket（处理可能的分片短写）
 * @param[in] fd  目标已连接 Socket
 * @param[in] buf 待发送缓冲区
 * @param[in] len 发送字节数
 * @return uint8_t 1 全部发送成功，0 发送出错或超时
 */
static uint8_t SendAll(int fd, const uint8_t *buf, uint16_t len)
{
  uint16_t sent = 0U;

  while (sent < len)
  {
    int n = lwip_send(fd, buf + sent, (size_t)(len - sent), 0);
    if (n <= 0)
    {
      return 0U;
    }
    sent = (uint16_t)(sent + (uint16_t)n);
  }
  return 1U;
}

/**
 * @brief  按 Sector 11 配置对 gnetif 应用静态 IP（含默认 DNS）或启动 DHCP
 * @note   内部统一加 LOCK_TCPIP_CORE()，严禁在持 sysMutex 时调用
 */
static void ApplyIpConfig(void)
{
  uint8_t use_dhcp = ((s_net_cfg.flags & APP_CFG_FLAG_DHCP) != 0U) ? 1U : 0U;

  LOCK_TCPIP_CORE();
  if (use_dhcp != 0U)
  {
    ip4_addr_t zero_ip;
    ip4_addr_set_zero(&zero_ip);
    dhcp_stop(&gnetif);
    netif_set_addr(&gnetif, &zero_ip, &zero_ip, &zero_ip);
    if (s_link_up != 0U)
    {
      (void)dhcp_start(&gnetif);
    }
  }
  else
  {
    ip4_addr_t ip;
    ip4_addr_t mask;
    ip4_addr_t gw;
    ip_addr_t dns0;
    ip_addr_t dns1;

    ip.addr = s_net_cfg.static_ip;
    mask.addr = s_net_cfg.static_mask;
    gw.addr = s_net_cfg.static_gw;

    dhcp_stop(&gnetif);
    netif_set_addr(&gnetif, &ip, &mask, &gw);

    /* 静态 IP 模式下路由器不会下发 DHCP Option 6，必须主动配置 DNS 以便解析公网 NTP 域名 */
    if (gw.addr != 0UL)
    {
      ip_addr_copy_from_ip4(dns0, gw);
    }
    else
    {
      ip_addr_set_ip4_u32_val(dns0, NET_FALLBACK_DNS_IPV4);
    }
    ip_addr_set_ip4_u32_val(dns1, NET_FALLBACK_DNS_IPV4);
    dns_setserver(0U, &dns0);
    dns_setserver(1U, &dns1);
  }
  UNLOCK_TCPIP_CORE();
}

/**
 * @brief  使用已确定的 IPv4 地址启动 LwIP SNTP（双槽均写同一目标 IP，免疫 sntp_current_server 残留）
 * @param[in] server_ip 目标 NTP 服务器 IPv4（网络字节序）
 * @param[in] now       当前系统毫秒节拍
 */
static void StartSntpWithIp(uint32_t server_ip, uint32_t now)
{
  ip_addr_t target;

  ip_addr_set_ip4_u32_val(target, server_ip);

  LOCK_TCPIP_CORE();
  sntp_stop();
  sntp_setoperatingmode(SNTP_OPMODE_POLL);
  /* 槽位 0 与槽位 1 统一写入目标 IP，无论 LwIP 内部 sntp_current_server 为 0 或 1 均立即命中 */
  sntp_setserver(0U, &target);
  sntp_setserver(1U, &target);
  sntp_init();
  UNLOCK_TCPIP_CORE();

  s_sntp_state = SNTP_ST_RUNNING;
  s_sntp_state_tick = now;
}

/**
 * @brief  停止 LwIP SNTP 客户端并使在途异步 DNS 回调失效
 */
static void StopSntp(void)
{
  (void)NextDnsGen();
  __atomic_store_n(&s_dns_result, 0U, __ATOMIC_RELEASE);

  LOCK_TCPIP_CORE();
  sntp_stop();
  sntp_setserver(0U, NULL);
  sntp_setserver(1U, NULL);
  UNLOCK_TCPIP_CORE();

  s_sntp_state = SNTP_ST_IDLE;
  s_sntp_state_tick = 0UL;
}

/**
 * @brief  推进 SNTP 异步解析与校时状态机（仅在链路 UP 且已获取有效 IP 时调用）
 * @param[in] now 当前系统毫秒节拍
 */
static void StepSntpStateMachine(uint32_t now)
{
  /* 响应手动 sntp sync 请求：立即复位状态机并从主服务器重新发起一次校时 */
  if (__atomic_exchange_n(&s_sntp_sync_req, 0U, __ATOMIC_ACQ_REL) != 0U)
  {
    if (s_sntp_state != SNTP_ST_IDLE)
    {
      StopSntp();
    }
    s_sntp_host_idx = 0U;
    Bsp_CliPrintf("[NET] Manual SNTP sync triggered.\r\n");
  }

  switch (s_sntp_state)
  {
    case SNTP_ST_IDLE:
      if (s_net_cfg.ntp_ip != 0UL)
      {
        StartSntpWithIp(s_net_cfg.ntp_ip, now);
      }
      else
      {
        const char *host = (s_sntp_host_idx == 0U) ? NET_NTP_HOST_PRIMARY : NET_NTP_HOST_SECONDARY;
        ip_addr_t resolved;
        err_t err;
        uint32_t gen = NextDnsGen();

        __atomic_store_n(&s_dns_result, 0U, __ATOMIC_RELEASE);
        ip_addr_set_zero(&resolved);

        LOCK_TCPIP_CORE();
        err = dns_gethostbyname(host, &resolved, AppNet_DnsFoundCb, (void *)(uintptr_t)gen);
        UNLOCK_TCPIP_CORE();

        if ((err == ERR_OK) && !ip_addr_isany(&resolved))
        {
          StartSntpWithIp(ip_2_ip4(&resolved)->addr, now);
        }
        else if (err == ERR_INPROGRESS)
        {
          s_sntp_state = SNTP_ST_DNS_WAIT;
          s_sntp_state_tick = now;
        }
        else
        {
          s_sntp_host_idx ^= 1U;
          s_sntp_state = SNTP_ST_RETRY_WAIT;
          s_sntp_state_tick = now;
        }
      }
      break;

    case SNTP_ST_DNS_WAIT:
    {
      uint8_t res = __atomic_exchange_n(&s_dns_result, 0U, __ATOMIC_ACQ_REL);
      if (res == 1U)
      {
        uint32_t ip = __atomic_load_n(&s_dns_resolved_ip, __ATOMIC_ACQUIRE);
        StartSntpWithIp(ip, now);
      }
      else if ((res == 2U) || ((now - s_sntp_state_tick) >= NET_DNS_WAIT_TMO_MS))
      {
        (void)NextDnsGen();
        s_sntp_host_idx ^= 1U;
        s_sntp_state = SNTP_ST_RETRY_WAIT;
        s_sntp_state_tick = now;
      }
      break;
    }

    case SNTP_ST_RETRY_WAIT:
      if ((now - s_sntp_state_tick) >= NET_SNTP_RETRY_DELAY_MS)
      {
        s_sntp_state = SNTP_ST_IDLE;
      }
      break;

    case SNTP_ST_RUNNING:
      /* 公网域名池首次校时超过 35 s（约 2 轮 UDP 超时）仍无应答时自动切换备用域名 */
      if ((s_net_cfg.ntp_ip == 0UL) && (s_sntp_synced == 0U) &&
          ((now - s_sntp_state_tick) >= NET_SNTP_FAILOVER_TMO_MS))
      {
        StopSntp();
        s_sntp_host_idx ^= 1U;
      }
      break;

    default:
      s_sntp_state = SNTP_ST_IDLE;
      break;
  }
}

/**
 * @brief  消费 tcpip_thread 投递的 SNTP UTC 时间戳并写入本地 UTC+8 硬件 RTC
 */
static void ProcessPendingSntp(void)
{
  uint32_t utc_sec;
  uint32_t local_unix;
  BspDateTime_t dt = {0};

  if (__atomic_exchange_n(&s_sntp_pending_flag, 0U, __ATOMIC_ACQ_REL) == 0U)
  {
    return;
  }

  utc_sec = __atomic_load_n(&s_sntp_pending_utc, __ATOMIC_ACQUIRE);
  if ((utc_sec < NET_SNTP_MIN_UTC) || (utc_sec > NET_SNTP_MAX_UTC))
  {
    return;
  }

  local_unix = utc_sec + NET_TZ_OFFSET_SEC;
  if (Bsp_RtcSetUnixTime(local_unix) == APP_OK)
  {
    AppData_UpdateRtcTime(Bsp_RtcGetUnixTime());
    s_sntp_synced = 1U;
    s_sntp_sync_cnt++;
    s_sntp_last_unix = local_unix;

    if (Bsp_RtcGetDateTime(&dt) == APP_OK)
    {
      Bsp_CliPrintf("[NET] SNTP synced: %04u-%02u-%02u %02u:%02u:%02u (UTC+8, cnt=%lu)\r\n",
                    (unsigned int)dt.year, (unsigned int)dt.month, (unsigned int)dt.day,
                    (unsigned int)dt.hour, (unsigned int)dt.min, (unsigned int)dt.sec,
                    (unsigned long)s_sntp_sync_cnt);
    }
    AppLog_PostEvent(LOG_EVT_SNTP, "SNTP_SYNC");
  }
  else
  {
    Bsp_CliPrintf("[NET] ERR: Failed to write SNTP time to RTC.\r\n");
  }
}

/**
 * @brief  采集当前 LwIP 网卡/DNS/客户端状态并同步至全局状态中心 g_sys 与诊断缓存
 */
static void SyncNetStatusCache(void)
{
  AppNetStatus_t st;
  uint32_t primask;
  const ip_addr_t *d0;
  const ip_addr_t *d1;
  uint8_t active_cnt = 0U;
  uint32_t display_ip;

  memset(&st, 0, sizeof(st));
  st.link_up = s_link_up;
  st.link_mode = (uint8_t)s_link_mode;
  st.use_dhcp = ((s_net_cfg.flags & APP_CFG_FLAG_DHCP) != 0U) ? 1U : 0U;
  st.sntp_running = (s_sntp_state == SNTP_ST_RUNNING) ? 1U : 0U;
  st.sntp_synced = s_sntp_synced;
  st.listen_ready = (s_listen_fd >= 0) ? 1U : 0U;
  st.cfg_ntp_ip = s_net_cfg.ntp_ip;
  st.sntp_sync_cnt = s_sntp_sync_cnt;
  st.sntp_last_unix = s_sntp_last_unix;

  LOCK_TCPIP_CORE();
  st.ipv4_addr = netif_ip4_addr(&gnetif)->addr;
  st.netmask = netif_ip4_netmask(&gnetif)->addr;
  st.gateway = netif_ip4_gw(&gnetif)->addr;
  d0 = dns_getserver(0U);
  d1 = dns_getserver(1U);
  st.dns0 = (d0 != NULL) ? ip_2_ip4(d0)->addr : 0UL;
  st.dns1 = (d1 != NULL) ? ip_2_ip4(d1)->addr : 0UL;
  UNLOCK_TCPIP_CORE();

  for (uint8_t i = 0U; i < APP_NET_MAX_CLIENTS; i++)
  {
    if (s_clients[i].fd >= 0)
    {
      active_cnt++;
      st.client_peers[i] = s_clients[i].peer_ip;
    }
  }
  st.active_clients = active_cnt;

  /* 静态模式下即使暂未插网线也向 UI 展示预设静态 IP；DHCP 模式下无 IP 时显示 0.0.0.0 */
  display_ip = (st.ipv4_addr != 0UL) ? st.ipv4_addr
                                     : ((st.use_dhcp != 0U) ? 0UL : s_net_cfg.static_ip);
  AppData_UpdateNet(st.link_up, display_ip, st.sntp_synced);

  primask = __get_PRIMASK();
  __disable_irq();
  s_status_cache = st;
  __set_PRIMASK(primask);
}

/**
 * @brief  处理新接入的 Modbus TCP 客户端连接（配置 300 ms 超时、TCP_NODELAY 并分配连接槽）
 * @param[in] now 当前系统毫秒节拍
 */
static void AcceptNewClient(uint32_t now)
{
  struct sockaddr_in peer;
  socklen_t peer_len = (socklen_t)sizeof(peer);
  int cfd;
  int slot = -1;
  struct timeval io_tv;
  int nodelay = 1;

  cfd = lwip_accept(s_listen_fd, (struct sockaddr *)&peer, &peer_len);
  if (cfd < 0)
  {
    return;
  }

  /* 优先寻找空闲槽位 */
  for (uint8_t i = 0U; i < APP_NET_MAX_CLIENTS; i++)
  {
    if (s_clients[i].fd < 0)
    {
      slot = (int)i;
      break;
    }
  }

  /* 槽位已满时淘汰空闲最长（>= 5 s）的陈旧客户端，防止上位机异常掉线后无法重连 */
  if (slot < 0)
  {
    uint32_t max_idle = 0UL;
    int victim = -1;
    for (uint8_t i = 0U; i < APP_NET_MAX_CLIENTS; i++)
    {
      uint32_t idle = now - s_clients[i].last_active_tick;
      if ((idle >= NET_EVICT_IDLE_MS) && (idle > max_idle))
      {
        max_idle = idle;
        victim = (int)i;
      }
    }
    if (victim >= 0)
    {
      CloseClient(&s_clients[victim]);
      slot = victim;
    }
    else
    {
      (void)lwip_close(cfd);
      return;
    }
  }

  /* 设置 300 ms 收发超时并关闭 Nagle 算法，既消除短帧延迟又将最坏 3 路卡死阻塞压在 1 s 以内 */
  io_tv.tv_sec = 0;
  io_tv.tv_usec = (long)(NET_SOCK_IO_TMO_MS * 1000UL);
  (void)lwip_setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &io_tv, sizeof(io_tv));
  (void)lwip_setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &io_tv, sizeof(io_tv));
  (void)lwip_setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

  s_clients[slot].fd = cfd;
  s_clients[slot].last_active_tick = now;
  s_clients[slot].peer_ip = peer.sin_addr.s_addr;
  s_clients[slot].rx_len = 0U;
}

/**
 * @brief  从可读客户端 Socket 接收字节流并执行完整的 Modbus TCP 半包/粘包拆帧与应答
 * @param[in,out] c   活跃客户端槽指针
 * @param[in]     now 当前系统毫秒节拍
 */
static void HandleClientReadable(TcpClient_t *c, uint32_t now)
{
  uint16_t space;
  int n;

  if (c->rx_len >= MODBUS_TCP_ADU_MAX)
  {
    CloseClient(c);
    return;
  }

  space = (uint16_t)(MODBUS_TCP_ADU_MAX - c->rx_len);
  n = lwip_recv(c->fd, &c->rx_buf[c->rx_len], (size_t)space, 0);
  if (n <= 0)
  {
    CloseClient(c);
    return;
  }

  c->rx_len = (uint16_t)(c->rx_len + (uint16_t)n);
  c->last_active_tick = now;

  /* 循环拆解缓冲区内可能粘连的多帧完整 Modbus TCP ADU */
  while (c->rx_len >= 7U)
  {
    uint16_t mbap_len = (uint16_t)(((uint16_t)c->rx_buf[4] << 8) | (uint16_t)c->rx_buf[5]);
    uint16_t frame_len;
    uint16_t resp_len;

    /* 合法 Modbus TCP MBAP Length 范围为 2..254（对应整帧 8..260 字节） */
    if ((mbap_len < 2U) || (mbap_len > 254U))
    {
      CloseClient(c);
      return;
    }

    frame_len = (uint16_t)(6U + mbap_len);
    if (c->rx_len < frame_len)
    {
      /* 半包：等待下一次 recv 补齐剩余字节 */
      break;
    }

    resp_len = ModbusTcp_HandleFrame(c->rx_buf, frame_len, s_tx_buf, (uint16_t)sizeof(s_tx_buf));
    if (resp_len > 0U)
    {
      if (SendAll(c->fd, s_tx_buf, resp_len) == 0U)
      {
        CloseClient(c);
        return;
      }
    }

    /* 移除已消费的 frame_len 字节，前移剩余粘包数据继续处理 */
    if (c->rx_len > frame_len)
    {
      memmove(c->rx_buf, &c->rx_buf[frame_len], (size_t)(c->rx_len - frame_len));
    }
    c->rx_len = (uint16_t)(c->rx_len - frame_len);
  }
}

/**
 * @brief  执行一次 200 ms 超时的 BSD Socket select() 轮询（统一复用 Modbus :502 与 OTA :5020）
 */
static void PollTcpServers(void)
{
  fd_set readfds;
  struct timeval tv;
  int max_fd = -1;
  int ready;
  uint32_t now;

  FD_ZERO(&readfds);
  if (s_listen_fd >= 0)
  {
    FD_SET(s_listen_fd, &readfds);
    max_fd = s_listen_fd;
  }

  for (uint8_t i = 0U; i < APP_NET_MAX_CLIENTS; i++)
  {
    if (s_clients[i].fd >= 0)
    {
      FD_SET(s_clients[i].fd, &readfds);
      if (s_clients[i].fd > max_fd)
      {
        max_fd = s_clients[i].fd;
      }
    }
  }

  /* 将端口 5020 OTA 监听与客户端描述符并入同一 select 集合，零新增任务 */
  AppOtaNet_FillFdSet(&readfds, &max_fd);

  if (max_fd < 0)
  {
    (void)osDelay(NET_SELECT_TMO_MS);
    return;
  }

  tv.tv_sec = 0;
  tv.tv_usec = (long)(NET_SELECT_TMO_MS * 1000UL);

  ready = lwip_select(max_fd + 1, &readfds, NULL, NULL, &tv);
  now = osKernelGetTickCount();

  if (ready > 0)
  {
    for (uint8_t i = 0U; i < APP_NET_MAX_CLIENTS; i++)
    {
      if ((s_clients[i].fd >= 0) && FD_ISSET(s_clients[i].fd, &readfds))
      {
        HandleClientReadable(&s_clients[i], now);
      }
    }

    if ((s_listen_fd >= 0) && FD_ISSET(s_listen_fd, &readfds))
    {
      AcceptNewClient(now);
    }

    AppOtaNet_ProcessFdSet(&readfds, now);
  }
  else if (ready < 0)
  {
    /* 兜底退避：避免 lwip_select 偶发失败时高优先级 NetTask 空转压制低优先级任务 */
    (void)osDelay(20U);
  }

  /* 每次收发与可能的擦除结束后重新读取当前节拍，再执行 Modbus (60 s) 与 OTA (30 s) 超时回收 */
  now = osKernelGetTickCount();
  for (uint8_t i = 0U; i < APP_NET_MAX_CLIENTS; i++)
  {
    if ((s_clients[i].fd >= 0) &&
        ((int32_t)(now - s_clients[i].last_active_tick) >= (int32_t)APP_NET_CLIENT_IDLE_MS))
    {
      CloseClient(&s_clients[i]);
    }
  }
  AppOtaNet_PollTimeout(now);
}

/**
 * @brief  处理物理链路从 DOWN 跃迁至 UP 的完整建链动作
 * @param[in] mode 协商得到的速率与双工模式
 */
static void HandleLinkUp(BspEthLinkMode_t mode)
{
  AppErr_t err = Bsp_EthStartMac(mode);
  if (err != APP_OK)
  {
    Bsp_CliPrintf("[NET] ERR: Bsp_EthStartMac(%s) failed (%d)\r\n",
                  Bsp_EthLinkModeStr(mode), (int)err);
    return;
  }

  s_link_up = 1U;
  s_link_mode = mode;
  s_last_logged_ip = 0UL;
  s_sntp_host_idx = 0U;

  LOCK_TCPIP_CORE();
  netif_set_up(&gnetif);
  netif_set_link_up(&gnetif);
  UNLOCK_TCPIP_CORE();

  ApplyIpConfig();
  (void)EnsureListenSocket();
  (void)AppOtaNet_EnsureListen();
  Bsp_EthRefreshDiag(mode);

  Bsp_CliPrintf("[NET] Link UP (%s, mode=%s)\r\n",
                Bsp_EthLinkModeStr(mode),
                ((s_net_cfg.flags & APP_CFG_FLAG_DHCP) != 0U) ? "DHCP" : "STATIC");
}

/**
 * @brief  处理物理链路从 UP 跃迁至 DOWN 的资源释放动作
 */
static void HandleLinkDown(void)
{
  CloseModbusServer();
  AppOtaNet_CloseServer();
  StopSntp();

  LOCK_TCPIP_CORE();
  dhcp_stop(&gnetif);
  netif_set_link_down(&gnetif);
  netif_set_down(&gnetif);
  UNLOCK_TCPIP_CORE();

  (void)Bsp_EthStopMac();

  s_link_up = 0U;
  s_link_mode = BSP_ETH_LINK_DOWN;
  s_last_logged_ip = 0UL;
  Bsp_EthRefreshDiag(BSP_ETH_LINK_DOWN);

  Bsp_CliPrintf("[NET] Link DOWN (clients closed, SNTP paused)\r\n");
}

void AppNet_OnSntpTime(uint32_t utc_sec)
{
  if ((utc_sec < NET_SNTP_MIN_UTC) || (utc_sec > NET_SNTP_MAX_UTC))
  {
    return;
  }

  /* 仅做原子投递，严禁在 LwIP tcpip_thread 内直接操作硬件 RTC 或打印串口日志 */
  __atomic_store_n(&s_sntp_pending_utc, utc_sec, __ATOMIC_RELEASE);
  __atomic_store_n(&s_sntp_pending_flag, 1U, __ATOMIC_RELEASE);
}

void AppNet_RequestSntpSync(void)
{
  __atomic_store_n(&s_sntp_sync_req, 1U, __ATOMIC_RELEASE);
}

void AppNet_RequestReconfig(void)
{
  __atomic_store_n(&s_reconfig_req, 1U, __ATOMIC_RELEASE);
}

void AppNet_GetStatus(AppNetStatus_t *out)
{
  uint32_t primask;

  if (out == NULL)
  {
    return;
  }

  primask = __get_PRIMASK();
  __disable_irq();
  *out = s_status_cache;
  __set_PRIMASK(primask);
}

AppErr_t AppNet_Suspend(uint32_t timeout_ms)
{
  uint32_t start = osKernelGetTickCount();

  __atomic_store_n(&s_pm_suspend_req, 1U, __ATOMIC_RELEASE);

  while (__atomic_load_n(&s_pm_suspended, __ATOMIC_ACQUIRE) == 0U)
  {
    if ((osKernelGetTickCount() - start) >= timeout_ms)
    {
      /* 超时回滚挂起请求，防止 NetTask 稍后醒来永久停机 */
      __atomic_store_n(&s_pm_suspend_req, 0U, __ATOMIC_RELEASE);
      return APP_ERR_TIMEOUT;
    }
    (void)osDelay(20U);
  }

  return APP_OK;
}

void AppNet_Resume(void)
{
  __atomic_store_n(&s_pm_suspend_req, 0U, __ATOMIC_RELEASE);
}

void App_NetTask(void)
{
  uint32_t last_diag_tick = 0UL;

  for (uint8_t i = 0U; i < APP_NET_MAX_CLIENTS; i++)
  {
    s_clients[i].fd = -1;
    s_clients[i].rx_len = 0U;
    s_clients[i].peer_ip = 0UL;
    s_clients[i].last_active_tick = 0UL;
  }
  s_listen_fd = -1;
  AppOtaNet_Init();

  /* 等待 StartDefaultTask 完成 MX_LWIP_Init() 后再接管网卡与 Socket 服务 */
  while (Bsp_EthIsLwipReady() == 0U)
  {
    AppMonitor_FeedBit(HB_BIT_NET);
    (void)osDelay(20U);
  }

  AppCfg_GetCurrent(&s_net_cfg);
  ApplyIpConfig();
  Bsp_EthRefreshDiag(BSP_ETH_LINK_DOWN);
  SyncNetStatusCache();

  for (;;)
  {
    uint32_t now = osKernelGetTickCount();
    BspEthLinkMode_t cur_mode;

    /* 上报 IWDG 任务心跳并检查 CLI 卡死注入测试（每轮 <= 200~500 ms） */
    AppMonitor_CheckHang(HB_BIT_NET);
    AppMonitor_FeedBit(HB_BIT_NET);

    /* 0. 响应低功耗外设挂起请求：由本任务安全降链并停 MAC，恢复时自动重新建链拉起 */
    if (__atomic_load_n(&s_pm_suspend_req, __ATOMIC_ACQUIRE) != 0U)
    {
      if (s_link_up != 0U)
      {
        HandleLinkDown();
      }
      else
      {
        (void)Bsp_EthStopMac();
      }
      SyncNetStatusCache();
      __atomic_store_n(&s_pm_suspended, 1U, __ATOMIC_RELEASE);

      while (__atomic_load_n(&s_pm_suspend_req, __ATOMIC_ACQUIRE) != 0U)
      {
        AppMonitor_CheckHang(HB_BIT_NET);
        AppMonitor_FeedBit(HB_BIT_NET);
        (void)osDelay(50U);
      }

      __atomic_store_n(&s_pm_suspended, 0U, __ATOMIC_RELEASE);
      continue;
    }

    /* 1. 响应 CLI 动态修改网络参数（静态/DHCP/IP/NTP）或恢复出厂设置 */
    if (__atomic_exchange_n(&s_reconfig_req, 0U, __ATOMIC_ACQ_REL) != 0U)
    {
      AppConfig_t prev_cfg = s_net_cfg;
      uint8_t ip_changed;
      uint8_t ntp_changed;

      AppCfg_GetCurrent(&s_net_cfg);
      ip_changed = (uint8_t)(((prev_cfg.flags & APP_CFG_FLAG_DHCP) !=
                              (s_net_cfg.flags & APP_CFG_FLAG_DHCP)) ||
                             (prev_cfg.static_ip != s_net_cfg.static_ip) ||
                             (prev_cfg.static_mask != s_net_cfg.static_mask) ||
                             (prev_cfg.static_gw != s_net_cfg.static_gw));
      ntp_changed = (prev_cfg.ntp_ip != s_net_cfg.ntp_ip) ? 1U : 0U;

      if (ip_changed != 0U)
      {
        CloseAllClients();
        AppOtaNet_CloseClient();
        StopSntp();
        s_last_logged_ip = 0UL;
        ApplyIpConfig();
      }
      else if (ntp_changed != 0U)
      {
        StopSntp();
        s_sntp_host_idx = 0U;
      }

      Bsp_CliPrintf("[NET] Network config reloaded (mode=%s).\r\n",
                    ((s_net_cfg.flags & APP_CFG_FLAG_DHCP) != 0U) ? "DHCP" : "STATIC");
    }

    /* 2. 消费来自 tcpip_thread 的 SNTP 校时结果并更新硬件 RTC */
    ProcessPendingSntp();

    /* 3. 周期性物理链路热插拔与跨速率切换检测（与 select 200 ms 节拍自然对齐） */
    cur_mode = Bsp_EthGetLinkMode();
    if ((s_link_up == 0U) && (cur_mode != BSP_ETH_LINK_DOWN))
    {
      HandleLinkUp(cur_mode);
      last_diag_tick = now;
    }
    else if ((s_link_up != 0U) && (cur_mode == BSP_ETH_LINK_DOWN))
    {
      HandleLinkDown();
      last_diag_tick = now;
    }
    else if ((s_link_up != 0U) && (cur_mode != s_link_mode))
    {
      /* 处理 < 200 ms 快速换口导致的速率/双工变化（如 100M-FD <-> 10M-HD） */
      if (Bsp_EthStartMac(cur_mode) == APP_OK)
      {
        s_link_mode = cur_mode;
        Bsp_CliPrintf("[NET] Link speed changed: %s\r\n", Bsp_EthLinkModeStr(cur_mode));
      }
      Bsp_EthRefreshDiag(s_link_mode);
      last_diag_tick = now;
    }
    else if ((now - last_diag_tick) >= NET_DIAG_REFRESH_MS)
    {
      Bsp_EthRefreshDiag(cur_mode);
      last_diag_tick = now;
    }

    /* 4. 链路连通后管理 IP 就绪、SNTP 自动/手动校时与 Modbus TCP 服务 */
    if (s_link_up != 0U)
    {
      uint32_t cur_ip;
      uint32_t cur_mask;
      uint32_t cur_gw;

      LOCK_TCPIP_CORE();
      cur_ip = netif_ip4_addr(&gnetif)->addr;
      cur_mask = netif_ip4_netmask(&gnetif)->addr;
      cur_gw = netif_ip4_gw(&gnetif)->addr;
      UNLOCK_TCPIP_CORE();

      if (cur_ip != 0UL)
      {
        if (cur_ip != s_last_logged_ip)
        {
          s_last_logged_ip = cur_ip;
          Bsp_CliPrintf("[NET] IP Ready: %u.%u.%u.%u / %u.%u.%u.%u GW %u.%u.%u.%u "
                        "(Modbus %u, OTA %u)\r\n",
                        (unsigned int)(cur_ip & 0xFFU), (unsigned int)((cur_ip >> 8) & 0xFFU),
                        (unsigned int)((cur_ip >> 16) & 0xFFU), (unsigned int)((cur_ip >> 24) & 0xFFU),
                        (unsigned int)(cur_mask & 0xFFU), (unsigned int)((cur_mask >> 8) & 0xFFU),
                        (unsigned int)((cur_mask >> 16) & 0xFFU), (unsigned int)((cur_mask >> 24) & 0xFFU),
                        (unsigned int)(cur_gw & 0xFFU), (unsigned int)((cur_gw >> 8) & 0xFFU),
                        (unsigned int)((cur_gw >> 16) & 0xFFU), (unsigned int)((cur_gw >> 24) & 0xFFU),
                        (unsigned int)APP_NET_MODBUS_PORT, (unsigned int)APP_OTA_NET_PORT);
        }

        if (s_listen_fd < 0)
        {
          (void)EnsureListenSocket();
        }
        if (AppOtaNet_IsListening() == 0U)
        {
          (void)AppOtaNet_EnsureListen();
        }

        StepSntpStateMachine(now);
      }
      else if (__atomic_exchange_n(&s_sntp_sync_req, 0U, __ATOMIC_ACQ_REL) != 0U)
      {
        Bsp_CliPrintf("[NET] SNTP sync pending: waiting for DHCP IP...\r\n");
      }

      SyncNetStatusCache();
      PollTcpServers();
    }
    else
    {
      if (__atomic_exchange_n(&s_sntp_sync_req, 0U, __ATOMIC_ACQ_REL) != 0U)
      {
        Bsp_CliPrintf("[NET] SNTP sync ignored: Ethernet link is DOWN.\r\n");
      }
      SyncNetStatusCache();
      (void)osDelay(NET_SELECT_TMO_MS);
    }
  }
}
