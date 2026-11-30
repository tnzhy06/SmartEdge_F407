/**
 * @file    app_ota_net.c
 * @brief   App 内以太网 TCP 远程 OTA 服务端实现（端口 5020，单连接状态机 + CRC32 帧校验）
 * @date    2026-11-30
 * @note    1. 严格在 NetTask 单线程内通过 select(200 ms) 调度，零新增任务；
 *          2. 全部收发缓冲静态位于主 RAM（总计 ~1.2 KB），杜绝占用 NetTask 栈或 CCMRAM；
 *          3. 链路断开、客户端异常掉线或 30 s 空闲超时均自动调用 AppOta_SessionAbort(OTA_OWNER_NET)，
 *             确保 Slot B 写入锁绝不泄露，且绝不干扰 Modbus TCP (:502) 与温控主业务
 */

#include "app_ota_net.h"
#include "app_data.h"
#include "app_monitor.h"
#include "app_ota.h"
#include "bsp_uart_cli.h"
#include "cmsis_compiler.h"
#include "cmsis_os.h"
#include "ota_crc.h"
#include "ota_format.h"
#include "ota_meta.h"
#include <stddef.h>
#include <string.h>

/** @brief OTA Socket 单次收发阻塞超时（300 ms，与 Modbus TCP 一致防阻塞 NetTask 心跳） */
#define OTA_NET_SOCK_IO_TMO_MS (300UL)

/** @brief 非上传态（仅查询后未关闭）空闲连接可被新客户端抢占的宽限时长（单位：ms） */
#define OTA_NET_IDLE_EVICT_MS (3000UL)

/** @brief 发送缓冲区容量（最大响应为 CMD_QUERY：16 B 头 + 48 B 载荷 + 4 B CRC = 68 B） */
#define OTA_NET_TX_BUF_SIZE (80U)

/** @brief 服务端 Socket 描述符与单连接会话上下文（静态位于主 RAM，4 字节对齐便于帧头访问） */
static int s_listen_fd = -1;
static int s_client_fd = -1;
static uint32_t s_client_peer_ip = 0UL;
static uint32_t s_client_last_tick = 0UL;

/** @brief 流式半包/粘包拼接接收缓冲区与短响应发送缓冲区 */
static uint8_t s_rx_buf[OTA_NET_FRAME_MAX] __attribute__((aligned(4)));
static uint16_t s_rx_len = 0U;
static uint8_t s_tx_buf[OTA_NET_TX_BUF_SIZE] __attribute__((aligned(4)));

/** @brief 当前以太网上传会话跟踪状态（支持幂等重传与头一致性核对） */
static uint8_t s_session_active = 0U;
static uint8_t s_hdr_matched = 0U;
static uint32_t s_total_size = 0UL;
static uint32_t s_written = 0UL;
static uint32_t s_last_offset = 0UL;
static uint16_t s_last_len = 0U;
static uint32_t s_expect_hdr_crc = 0UL;
static uint32_t s_expect_img_crc = 0UL;

/** @brief 协议帧统计与线程安全诊断缓存（写端与读端对称由微秒级 PRIMASK 临界区保护） */
static uint32_t s_rx_frames = 0UL;
static uint32_t s_err_frames = 0UL;
static OtaNetStats_t s_stats_cache;

/**
 * @brief  在微秒级临界区内原子刷新诊断统计缓存（与 AppOtaNet_GetStats 对称保护防快照撕裂）
 */
static void SyncStatsCache(void)
{
  OtaNetStats_t st;
  uint32_t primask;

  st.listen_ready = (s_listen_fd >= 0) ? 1U : 0U;
  st.client_connected = (s_client_fd >= 0) ? 1U : 0U;
  st.session_active = s_session_active;
  st.peer_ip = s_client_peer_ip;
  st.bytes_written = s_written;
  st.total_size = s_total_size;
  st.rx_frames = s_rx_frames;
  st.err_frames = s_err_frames;

  primask = __get_PRIMASK();
  __disable_irq();
  s_stats_cache = st;
  __set_PRIMASK(primask);
}

/**
 * @brief  从字节流按小端序读取 16 位无符号整数
 * @param[in] p 源字节指针
 * @return uint16_t 主机序 16 位值
 */
static uint16_t ReadLe16(const uint8_t *p)
{
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/**
 * @brief  从字节流按小端序读取 32 位无符号整数
 * @param[in] p 源字节指针
 * @return uint32_t 主机序 32 位值
 */
static uint32_t ReadLe32(const uint8_t *p)
{
  return (uint32_t)p[0] |
         ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

/**
 * @brief  向字节流按小端序写入 32 位无符号整数
 * @param[out] p   目标字节指针
 * @param[in]  val 待写入 32 位值
 */
static void WriteLe32(uint8_t *p, uint32_t val)
{
  p[0] = (uint8_t)(val & 0xFFUL);
  p[1] = (uint8_t)((val >> 8) & 0xFFUL);
  p[2] = (uint8_t)((val >> 16) & 0xFFUL);
  p[3] = (uint8_t)((val >> 24) & 0xFFUL);
}

/**
 * @brief  重置本地上传会话跟踪变量（不主动操作 Socket，可选同步释放 AppOta 会话锁）
 * @param[in] release_owner 1 调用 AppOta_SessionAbort(OTA_OWNER_NET)；0 仅清本地跟踪字段
 */
static void ResetSessionState(uint8_t release_owner)
{
  if ((release_owner != 0U) && (s_session_active != 0U))
  {
    AppOta_SessionAbort(OTA_OWNER_NET);
  }
  s_session_active = 0U;
  s_hdr_matched = 0U;
  s_total_size = 0UL;
  s_written = 0UL;
  s_last_offset = 0UL;
  s_last_len = 0U;
  s_expect_hdr_crc = 0UL;
  s_expect_img_crc = 0UL;
}

/**
 * @brief  完整发送指定字节数至 OTA TCP 客户端（处理短写）
 * @param[in] fd  目标 Socket 描述符
 * @param[in] buf 待发送数据指针
 * @param[in] len 发送字节数
 * @return uint8_t 1 全部发送完成；0 发送失败或超时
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
 * @brief  打包并发送一条以太网 OTA 响应帧（自动附加 4 B IEEE CRC32）
 * @param[in] req_cmd     原请求命令字（自动置位 bit7 作为响应命令字）
 * @param[in] status      响应状态码 OtaNetStatus_t
 * @param[in] flags       响应标志位
 * @param[in] seq         回显的请求序号
 * @param[in] arg0        命令专用 32 位返回参数
 * @param[in] payload     可选载荷指针（payload_len == 0 时可为 NULL）
 * @param[in] payload_len 载荷字节数（<= 48）
 * @return uint8_t        1 发送成功；0 发送失败或参数超限
 */
static uint8_t SendResponse(uint8_t req_cmd, OtaNetStatus_t status, uint8_t flags,
                            uint16_t seq, uint32_t arg0,
                            const void *payload, uint16_t payload_len)
{
  OtaNetFrameHdr_t hdr;
  uint16_t total_len;
  uint32_t crc;

  if (s_client_fd < 0)
  {
    return 0U;
  }
  if ((uint32_t)OTA_NET_HDR_SIZE + (uint32_t)payload_len + (uint32_t)OTA_NET_CRC_SIZE >
      (uint32_t)sizeof(s_tx_buf))
  {
    return 0U;
  }

  hdr.magic = OTA_NET_MAGIC;
  hdr.ver = OTA_NET_PROTO_VER;
  hdr.cmd = (uint8_t)(req_cmd | OTA_NET_RESP_BIT);
  hdr.status = (uint8_t)status;
  hdr.flags = flags;
  hdr.seq = seq;
  hdr.payload_len = payload_len;
  hdr.arg0 = arg0;

  memcpy(s_tx_buf, &hdr, sizeof(hdr));
  if ((payload != NULL) && (payload_len > 0U))
  {
    memcpy(&s_tx_buf[OTA_NET_HDR_SIZE], payload, payload_len);
  }

  crc = OtaCrc32_Calc(s_tx_buf, (size_t)(OTA_NET_HDR_SIZE + payload_len));
  WriteLe32(&s_tx_buf[OTA_NET_HDR_SIZE + payload_len], crc);
  total_len = (uint16_t)(OTA_NET_HDR_SIZE + payload_len + OTA_NET_CRC_SIZE);

  if (status != OTA_NET_ST_OK)
  {
    s_err_frames++;
  }
  return SendAll(s_client_fd, s_tx_buf, total_len);
}

/**
 * @brief  处理 CMD_QUERY 请求：返回设备硬件、运行版本、元数据与当前会话状态
 * @param[in] seq         请求序号
 * @param[in] payload_len 载荷长度（必须为 0）
 * @return uint8_t        1 响应发送成功；0 失败
 */
static uint8_t HandleCmdQuery(uint16_t seq, uint16_t payload_len)
{
  OtaNetQueryResp_t resp;
  OtaMetaRecord_t meta;
  AppState_t snap;
  uint8_t maj = 0U;
  uint8_t min = 0U;
  uint8_t pat = 0U;

  if (payload_len != 0U)
  {
    return SendResponse((uint8_t)OTA_NET_CMD_QUERY, OTA_NET_ST_BAD_PARAM, 0U, seq, 0UL, NULL, 0U);
  }

  memset(&resp, 0, sizeof(resp));
  AppOta_GetRunningVersion(&maj, &min, &pat);
  (void)AppOta_ReadMeta(&meta);
  AppData_GetSnapshot(&snap);

  resp.hw_id = OTA_HW_ID_F407;
  resp.fw_major = maj;
  resp.fw_minor = min;
  resp.fw_patch = pat;
  resp.is_ota_build = AppOta_IsOtaBuild();
  resp.meta_state = meta.state;
  resp.boot_attempts = meta.boot_attempts;
  resp.active_owner = (uint8_t)AppOta_GetActiveOwner();
  resp.last_source = meta.last_source;
  resp.meta_seq = meta.seq;
  resp.slot_max_size = OTA_FLASH_SLOT_SIZE;
  resp.chunk_size = OTA_NET_MAX_PAYLOAD;
  resp.modbus_status = AppOta_GetModbusStatusWord();
  resp.uptime_sec = snap.uptime_sec;
  resp.session_offset = (s_session_active != 0U) ? s_written : 0UL;

  if (resp.is_ota_build != 0U)
  {
    const OtaImageHeader_t *hdr_a = (const OtaImageHeader_t *)OTA_FLASH_SLOT_A_ADDR;
    if (OtaFormat_ValidateHeader(hdr_a) != 0U)
    {
      memcpy(resp.git_rev, hdr_a->git_rev, sizeof(resp.git_rev) - 1U);
      resp.git_rev[sizeof(resp.git_rev) - 1U] = '\0';
    }
  }

  return SendResponse((uint8_t)OTA_NET_CMD_QUERY, OTA_NET_ST_OK, 0U, seq, 0UL,
                      &resp, (uint16_t)sizeof(resp));
}

/**
 * @brief  处理 CMD_BEGIN 请求：零擦除预检 512 B 镜像头并开启 OTA_OWNER_NET 会话
 * @param[in] seq         请求序号
 * @param[in] total_size  客户端声明的 .ota 总字节数（512 + image_size）
 * @param[in] payload     512 B 镜像头缓冲区（4 字节对齐）
 * @param[in] payload_len 载荷字节数（须严格等于 512）
 * @return uint8_t        1 响应发送成功；0 发送失败
 */
static uint8_t HandleCmdBegin(uint16_t seq, uint32_t total_size,
                              const uint8_t *payload, uint16_t payload_len)
{
  const OtaImageHeader_t *hdr;
  AppErr_t err;

  if (AppOta_IsOtaBuild() == 0U)
  {
    return SendResponse((uint8_t)OTA_NET_CMD_BEGIN, OTA_NET_ST_NOT_OTA, 0U, seq, 0UL, NULL, 0U);
  }
  if (payload_len != OTA_IMG_HEADER_SIZE)
  {
    return SendResponse((uint8_t)OTA_NET_CMD_BEGIN, OTA_NET_ST_BAD_PARAM, 0U, seq, 0UL, NULL, 0U);
  }

  /* 零擦除预检 512 B 镜像头（魔数/F407/长度/VTOR/头部 CRC32），非法包绝不磨损 Slot B */
  hdr = (const OtaImageHeader_t *)payload;
  if ((OtaFormat_ValidateHeader(hdr) == 0U) ||
      ((OTA_IMG_HEADER_SIZE + hdr->image_size) != total_size))
  {
    return SendResponse((uint8_t)OTA_NET_CMD_BEGIN, OTA_NET_ST_BAD_HDR, 0U, seq, 0UL, NULL, 0U);
  }

  /* 若同一客户端已有未完成的旧会话，先优雅释放再开启新会话，便于一键重传恢复 */
  if (s_session_active != 0U)
  {
    ResetSessionState(1U);
  }

  err = AppOta_SessionBegin(OTA_OWNER_NET, total_size);
  if (err != APP_OK)
  {
    OtaNetStatus_t st = (err == APP_ERR_NOT_RDY) ? OTA_NET_ST_NOT_OTA
                        : ((err == APP_ERR_BUSY) ? OTA_NET_ST_BUSY : OTA_NET_ST_BAD_PARAM);
    return SendResponse((uint8_t)OTA_NET_CMD_BEGIN, st, 0U, seq, 0UL, NULL, 0U);
  }

  s_session_active = 1U;
  s_hdr_matched = 0U;
  s_total_size = total_size;
  s_written = 0UL;
  s_last_offset = 0UL;
  s_last_len = 0U;
  s_expect_hdr_crc = hdr->header_crc32;
  s_expect_img_crc = hdr->image_crc32;

  Bsp_CliPrintf("[OTA-NET] Session begin: v%u.%u.%u, total=%lu B (payload=%lu B)\r\n",
                (unsigned int)hdr->fw_major, (unsigned int)hdr->fw_minor,
                (unsigned int)hdr->fw_patch, (unsigned long)total_size,
                (unsigned long)hdr->image_size);

  return SendResponse((uint8_t)OTA_NET_CMD_BEGIN, OTA_NET_ST_OK, 0U, seq,
                      OTA_NET_MAX_PAYLOAD, NULL, 0U);
}

/**
 * @brief  处理 CMD_DATA 请求：按序写入 Slot B（支持末包幂等重传与失步偏移通知）
 * @param[in] seq         请求序号
 * @param[in] offset      写入相对 Slot B 基址的偏移量
 * @param[in] payload     待写入固件分片数据
 * @param[in] payload_len 分片字节数（1..1024）
 * @return uint8_t        1 响应发送成功；0 发送失败
 */
static uint8_t HandleCmdData(uint16_t seq, uint32_t offset,
                             const uint8_t *payload, uint16_t payload_len)
{
  AppErr_t err;

  if (s_session_active == 0U)
  {
    return SendResponse((uint8_t)OTA_NET_CMD_DATA, OTA_NET_ST_BAD_STATE, 0U, seq, 0UL, NULL, 0U);
  }
  if ((payload_len == 0U) || (payload_len > OTA_NET_MAX_PAYLOAD))
  {
    return SendResponse((uint8_t)OTA_NET_CMD_DATA, OTA_NET_ST_BAD_PARAM, 0U, seq,
                        s_written, NULL, 0U);
  }

  /* 幂等重传识别：若客户端因 ACK 丢失重发上一片且内容完全一致，直接回 ACK 不重复写 Flash */
  if ((s_last_len > 0U) && (offset == s_last_offset) && (payload_len == s_last_len))
  {
    if (memcmp((const void *)(OTA_FLASH_SLOT_B_ADDR + offset), payload, payload_len) == 0)
    {
      return SendResponse((uint8_t)OTA_NET_CMD_DATA, OTA_NET_ST_OK, 0U, seq,
                          s_written, NULL, 0U);
    }
    return SendResponse((uint8_t)OTA_NET_CMD_DATA, OTA_NET_ST_BAD_OFFSET, 0U, seq,
                        s_written, NULL, 0U);
  }

  /* 偏移不连续时在 arg0 中返回期望的 s_written，便于上位机断点续传或立即重同步 */
  if (offset != s_written)
  {
    return SendResponse((uint8_t)OTA_NET_CMD_DATA, OTA_NET_ST_BAD_OFFSET, 0U, seq,
                        s_written, NULL, 0U);
  }

  AppMonitor_FeedBit(HB_BIT_NET);
  err = AppOta_SessionWrite(OTA_OWNER_NET, offset, payload, (uint32_t)payload_len);
  AppMonitor_FeedBit(HB_BIT_NET);

  if (err != APP_OK)
  {
    OtaNetStatus_t st = (err == APP_ERR_PARAM) ? OTA_NET_ST_BAD_PARAM : OTA_NET_ST_FLASH_ERR;
    if (AppOta_GetActiveOwner() != OTA_OWNER_NET)
    {
      /* 若底层因头校验或擦写失败已自动释放会话，同步清空本地跟踪状态防不同步 */
      ResetSessionState(0U);
    }
    return SendResponse((uint8_t)OTA_NET_CMD_DATA, st, 0U, seq, s_written, NULL, 0U);
  }

  s_last_offset = offset;
  s_last_len = payload_len;
  s_written += (uint32_t)payload_len;

  /* 写入跨过 512 B 后二次核对 Slot B 头部与 CMD_BEGIN 声明完全一致，防掉包/偷梁换柱 */
  if ((s_hdr_matched == 0U) && (s_written >= OTA_IMG_HEADER_SIZE))
  {
    const OtaImageHeader_t *slot_hdr = (const OtaImageHeader_t *)OTA_FLASH_SLOT_B_ADDR;
    if ((slot_hdr->header_crc32 != s_expect_hdr_crc) ||
        (slot_hdr->image_crc32 != s_expect_img_crc))
    {
      ResetSessionState(1U);
      Bsp_CliPrintf("[OTA-NET] ERR: Slot B header mismatch against CMD_BEGIN!\r\n");
      return SendResponse((uint8_t)OTA_NET_CMD_DATA, OTA_NET_ST_BAD_HDR, 0U, seq, 0UL, NULL, 0U);
    }
    s_hdr_matched = 1U;
  }

  return SendResponse((uint8_t)OTA_NET_CMD_DATA, OTA_NET_ST_OK, 0U, seq, s_written, NULL, 0U);
}

/**
 * @brief  处理 CMD_FINISH 请求：触发 Slot B 全量 SHA-256 校验并提交 PENDING_INSTALL 元数据
 * @param[in] seq         请求序号
 * @param[in] payload_len 载荷长度（必须为 0）
 * @return uint8_t        1 响应发送成功；0 发送失败
 */
static uint8_t HandleCmdFinish(uint16_t seq, uint16_t payload_len)
{
  AppErr_t err;
  OtaMetaRecord_t meta;

  if (payload_len != 0U)
  {
    return SendResponse((uint8_t)OTA_NET_CMD_FINISH, OTA_NET_ST_BAD_PARAM, 0U, seq, 0UL, NULL, 0U);
  }
  if ((s_session_active == 0U) || (s_written != s_total_size))
  {
    return SendResponse((uint8_t)OTA_NET_CMD_FINISH, OTA_NET_ST_BAD_STATE, 0U, seq,
                        s_written, NULL, 0U);
  }

  AppMonitor_FeedBit(HB_BIT_NET);
  err = AppOta_SessionCommit(OTA_OWNER_NET, OTA_SRC_ETH);
  AppMonitor_FeedBit(HB_BIT_NET);

  /* AppOta_SessionCommit 无论成功或失败均已释放 OTA_OWNER_NET，本地状态同步清零 */
  ResetSessionState(0U);

  if (err != APP_OK)
  {
    OtaNetStatus_t st = (err == APP_ERR_BUSY) ? OTA_NET_ST_BUSY : OTA_NET_ST_VERIFY_FAIL;
    return SendResponse((uint8_t)OTA_NET_CMD_FINISH, st, 0U, seq, 0UL, NULL, 0U);
  }

  (void)AppOta_ReadMeta(&meta);
  return SendResponse((uint8_t)OTA_NET_CMD_FINISH, OTA_NET_ST_OK, 0U, seq, meta.seq, NULL, 0U);
}

/**
 * @brief  处理 CMD_REBOOT 请求：先发送 ACK 再排期 200 ms 后安全停机复位
 * @param[in] seq         请求序号
 * @param[in] flags       bit0=1 写入 DR2 进 Bootloader YMODEM 菜单；0 为正常安装 PENDING_INSTALL
 * @param[in] payload_len 载荷长度（必须为 0）
 * @return uint8_t        1 响应发送成功；0 发送失败
 */
static uint8_t HandleCmdReboot(uint16_t seq, uint8_t flags, uint16_t payload_len)
{
  uint8_t enter_ymodem;
  AppErr_t err;

  if (AppOta_IsOtaBuild() == 0U)
  {
    return SendResponse((uint8_t)OTA_NET_CMD_REBOOT, OTA_NET_ST_NOT_OTA, 0U, seq, 0UL, NULL, 0U);
  }
  /* 显式拒绝未知 flags 保留位，保障后续协议演进兼容性 */
  if ((payload_len != 0U) || ((flags & (uint8_t)(~OTA_NET_REBOOT_FLAG_YMODEM)) != 0U))
  {
    return SendResponse((uint8_t)OTA_NET_CMD_REBOOT, OTA_NET_ST_BAD_PARAM, 0U, seq, 0UL, NULL, 0U);
  }
  enter_ymodem = ((flags & OTA_NET_REBOOT_FLAG_YMODEM) != 0U) ? 1U : 0U;
  if (s_session_active != 0U)
  {
    /* 仍有未提交的半成品下载会话时拒绝重启，要求先 CMD_FINISH 或 CMD_ABORT */
    return SendResponse((uint8_t)OTA_NET_CMD_REBOOT, OTA_NET_ST_BAD_STATE, 0U, seq, 0UL, NULL, 0U);
  }

  /* 常规安装重启前核实元数据已处于 PENDING_INSTALL，避免空片或误触发无意义重启 */
  if (enter_ymodem == 0U)
  {
    OtaMetaRecord_t meta;
    if ((AppOta_ReadMeta(&meta) == 0U) ||
        (meta.state != (uint8_t)OTA_STATE_PENDING_INSTALL))
    {
      return SendResponse((uint8_t)OTA_NET_CMD_REBOOT, OTA_NET_ST_BAD_STATE, 0U, seq,
                          0UL, NULL, 0U);
    }
  }

  err = AppOta_ScheduleReboot(enter_ymodem);
  if (err != APP_OK)
  {
    OtaNetStatus_t st = (err == APP_ERR_NOT_RDY) ? OTA_NET_ST_NOT_OTA : OTA_NET_ST_BUSY;
    return SendResponse((uint8_t)OTA_NET_CMD_REBOOT, st, 0U, seq, 0UL, NULL, 0U);
  }

  Bsp_CliPrintf("[OTA-NET] Reboot scheduled in 200 ms (mode=%s).\r\n",
                (enter_ymodem != 0U) ? "YMODEM" : "INSTALL_SLOT_B");
  return SendResponse((uint8_t)OTA_NET_CMD_REBOOT, OTA_NET_ST_OK, flags, seq, 200UL, NULL, 0U);
}

/**
 * @brief  处理 CMD_ABORT 请求：主动中止当前以太网下载会话并释放占用锁
 * @param[in] seq         请求序号
 * @param[in] payload_len 载荷长度（必须为 0）
 * @return uint8_t        1 响应发送成功；0 发送失败
 */
static uint8_t HandleCmdAbort(uint16_t seq, uint16_t payload_len)
{
  if (payload_len != 0U)
  {
    return SendResponse((uint8_t)OTA_NET_CMD_ABORT, OTA_NET_ST_BAD_PARAM, 0U, seq, 0UL, NULL, 0U);
  }
  if (s_session_active != 0U)
  {
    ResetSessionState(1U);
    Bsp_CliPrintf("[OTA-NET] Session aborted by peer.\r\n");
  }
  return SendResponse((uint8_t)OTA_NET_CMD_ABORT, OTA_NET_ST_OK, 0U, seq, 0UL, NULL, 0U);
}

/**
 * @brief  处理接收缓冲区中已完整对齐的一帧以太网 OTA 请求
 * @return uint8_t 1 处理完成且连接保持；0 发送失败需关闭连接
 */
static uint8_t DispatchFrame(void)
{
  uint8_t cmd = s_rx_buf[5];
  uint8_t flags = s_rx_buf[7];
  uint16_t seq = ReadLe16(&s_rx_buf[8]);
  uint16_t payload_len = ReadLe16(&s_rx_buf[10]);
  uint32_t arg0 = ReadLe32(&s_rx_buf[12]);
  uint32_t rx_crc = ReadLe32(&s_rx_buf[OTA_NET_HDR_SIZE + payload_len]);
  uint32_t calc_crc = OtaCrc32_Calc(s_rx_buf, (size_t)(OTA_NET_HDR_SIZE + payload_len));

  if (rx_crc != calc_crc)
  {
    return SendResponse(cmd, OTA_NET_ST_BAD_CRC, 0U, seq, s_written, NULL, 0U);
  }

  /* 仅在整帧 CRC32 校验通过后计入合法请求帧，与 OtaNetStats_t.rx_frames 口径严格一致 */
  s_rx_frames++;

  switch ((OtaNetCmd_t)cmd)
  {
    case OTA_NET_CMD_QUERY:
      return HandleCmdQuery(seq, payload_len);

    case OTA_NET_CMD_BEGIN:
      return HandleCmdBegin(seq, arg0, &s_rx_buf[OTA_NET_HDR_SIZE], payload_len);

    case OTA_NET_CMD_DATA:
      return HandleCmdData(seq, arg0, &s_rx_buf[OTA_NET_HDR_SIZE], payload_len);

    case OTA_NET_CMD_FINISH:
      return HandleCmdFinish(seq, payload_len);

    case OTA_NET_CMD_REBOOT:
      return HandleCmdReboot(seq, flags, payload_len);

    case OTA_NET_CMD_ABORT:
      return HandleCmdAbort(seq, payload_len);

    default:
      return SendResponse(cmd, OTA_NET_ST_BAD_CMD, 0U, seq, 0UL, NULL, 0U);
  }
}

/**
 * @brief  接收新的端口 5020 客户端连接（活跃上传期禁止抢占，空闲纯查询连接 3 s 后可替换）
 */
static void AcceptOtaClient(void)
{
  struct sockaddr_in peer;
  socklen_t peer_len = (socklen_t)sizeof(peer);
  struct timeval io_tv;
  uint32_t cur_now;
  int nodelay = 1;
  int cfd;

  cfd = lwip_accept(s_listen_fd, (struct sockaddr *)&peer, &peer_len);
  if (cfd < 0)
  {
    return;
  }

  /* 实时采样当前节拍并使用有符号差值比较，彻底规避紧接 HandleOtaReadable 后旧 now 下溢误踢 */
  cur_now = osKernelGetTickCount();
  if (s_client_fd >= 0)
  {
    /* 若现有连接正处于 Slot B 上传会话中或刚活跃不足 3 s，绝不允许并发探测连接挤掉正常客户端 */
    if ((s_session_active != 0U) ||
        ((int32_t)(cur_now - s_client_last_tick) < (int32_t)OTA_NET_IDLE_EVICT_MS))
    {
      (void)lwip_close(cfd);
      return;
    }
    AppOtaNet_CloseClient();
  }

  io_tv.tv_sec = 0;
  io_tv.tv_usec = (long)(OTA_NET_SOCK_IO_TMO_MS * 1000UL);
  (void)lwip_setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &io_tv, sizeof(io_tv));
  (void)lwip_setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &io_tv, sizeof(io_tv));
  (void)lwip_setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

  s_client_fd = cfd;
  s_client_peer_ip = peer.sin_addr.s_addr;
  s_client_last_tick = cur_now;
  s_rx_len = 0U;
  SyncStatsCache();
}

/**
 * @brief  读取 OTA 客户端字节流并执行完整的半包/粘包帧拆解与命令分发
 * @param[in] now 当前系统毫秒节拍
 */
static void HandleOtaReadable(uint32_t now)
{
  uint16_t space;
  int n;

  if (s_client_fd < 0)
  {
    return;
  }
  if (s_rx_len >= OTA_NET_FRAME_MAX)
  {
    AppOtaNet_CloseClient();
    return;
  }

  space = (uint16_t)(OTA_NET_FRAME_MAX - s_rx_len);
  n = lwip_recv(s_client_fd, &s_rx_buf[s_rx_len], (size_t)space, 0);
  if (n <= 0)
  {
    AppOtaNet_CloseClient();
    return;
  }

  s_rx_len = (uint16_t)(s_rx_len + (uint16_t)n);
  s_client_last_tick = now;

  while (s_rx_len >= OTA_NET_HDR_SIZE)
  {
    uint32_t magic = ReadLe32(&s_rx_buf[0]);
    uint8_t ver = s_rx_buf[4];
    uint16_t payload_len = ReadLe16(&s_rx_buf[10]);
    uint16_t frame_len;

    /* 帧头魔数、版本号或长度非法意味着字节流失步，直接断开连接并安全释放会话锁 */
    if ((magic != OTA_NET_MAGIC) || (ver != OTA_NET_PROTO_VER) ||
        (payload_len > OTA_NET_MAX_PAYLOAD))
    {
      s_err_frames++;
      AppOtaNet_CloseClient();
      return;
    }

    frame_len = (uint16_t)(OTA_NET_HDR_SIZE + payload_len + OTA_NET_CRC_SIZE);
    if (s_rx_len < frame_len)
    {
      /* 半包：等待下一次 recv 补齐 */
      break;
    }

    if (DispatchFrame() == 0U)
    {
      AppOtaNet_CloseClient();
      return;
    }

    /* 擦除或全包 SHA-256 校验耗时后刷新活跃时刻与诊断快照，避免耗时指令被误计入空闲超时 */
    s_client_last_tick = osKernelGetTickCount();
    SyncStatsCache();

    /* 若后续还有粘包数据，前移至缓冲区起始位置继续拆解 */
    if (s_rx_len > frame_len)
    {
      memmove(s_rx_buf, &s_rx_buf[frame_len], (size_t)(s_rx_len - frame_len));
    }
    s_rx_len = (uint16_t)(s_rx_len - frame_len);
  }
}

void AppOtaNet_Init(void)
{
  s_listen_fd = -1;
  s_client_fd = -1;
  s_client_peer_ip = 0UL;
  s_client_last_tick = 0UL;
  s_rx_len = 0U;
  s_rx_frames = 0UL;
  s_err_frames = 0UL;
  ResetSessionState(0U);
  SyncStatsCache();
}

uint8_t AppOtaNet_EnsureListen(void)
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

  (void)lwip_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  accept_tv.tv_sec = 0;
  accept_tv.tv_usec = (long)(OTA_NET_SOCK_IO_TMO_MS * 1000UL);
  (void)lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &accept_tv, sizeof(accept_tv));

  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(APP_OTA_NET_PORT);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);

  if (lwip_bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
  {
    (void)lwip_close(fd);
    return 0U;
  }

  if (lwip_listen(fd, 2) < 0)
  {
    (void)lwip_close(fd);
    return 0U;
  }

  s_listen_fd = fd;
  SyncStatsCache();
  return 1U;
}

uint8_t AppOtaNet_IsListening(void)
{
  return (s_listen_fd >= 0) ? 1U : 0U;
}

void AppOtaNet_CloseClient(void)
{
  uint8_t had_session = s_session_active;

  ResetSessionState(1U);
  if (s_client_fd >= 0)
  {
    (void)lwip_close(s_client_fd);
    s_client_fd = -1;
    s_client_peer_ip = 0UL;
    s_client_last_tick = 0UL;
    s_rx_len = 0U;
  }
  SyncStatsCache();

  if (had_session != 0U)
  {
    Bsp_CliPrintf("[OTA-NET] Client closed mid-transfer, OTA_OWNER_NET lock released.\r\n");
  }
}

void AppOtaNet_CloseServer(void)
{
  AppOtaNet_CloseClient();
  if (s_listen_fd >= 0)
  {
    (void)lwip_close(s_listen_fd);
    s_listen_fd = -1;
  }
  SyncStatsCache();
}

void AppOtaNet_FillFdSet(fd_set *readfds, int *max_fd)
{
  if ((readfds == NULL) || (max_fd == NULL))
  {
    return;
  }

  if (s_listen_fd >= 0)
  {
    FD_SET(s_listen_fd, readfds);
    if (s_listen_fd > *max_fd)
    {
      *max_fd = s_listen_fd;
    }
  }
  if (s_client_fd >= 0)
  {
    FD_SET(s_client_fd, readfds);
    if (s_client_fd > *max_fd)
    {
      *max_fd = s_client_fd;
    }
  }
}

void AppOtaNet_ProcessFdSet(const fd_set *readfds, uint32_t now)
{
  if (readfds == NULL)
  {
    return;
  }

  /* 必须先处理既有客户端可读事件再 accept 新连接，防止复用旧 fd 时误触发陈旧 readfds 位 */
  if ((s_client_fd >= 0) && FD_ISSET(s_client_fd, readfds))
  {
    HandleOtaReadable(now);
  }
  if ((s_listen_fd >= 0) && FD_ISSET(s_listen_fd, readfds))
  {
    AcceptOtaClient();
  }
}

void AppOtaNet_PollTimeout(uint32_t now)
{
  /* 使用有符号差值比较，彻底免疫擦除后刷新 s_client_last_tick 导致的无符号回绕误超时 */
  if ((s_client_fd >= 0) &&
      ((int32_t)(now - s_client_last_tick) >= (int32_t)OTA_NET_CLIENT_IDLE_MS))
  {
    Bsp_CliPrintf("[OTA-NET] Client idle timeout (30 s), closing connection.\r\n");
    AppOtaNet_CloseClient();
  }
}

void AppOtaNet_GetStats(OtaNetStats_t *out)
{
  uint32_t primask;

  if (out == NULL)
  {
    return;
  }

  primask = __get_PRIMASK();
  __disable_irq();
  *out = s_stats_cache;
  __set_PRIMASK(primask);
}
