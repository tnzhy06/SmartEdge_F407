/**
 * @file    boot_ymodem.c
 * @brief   Bootloader 串口标准 YMODEM-1K 固件接收器实现（边收边写 Slot B）
 * @date    2026-11-30
 * @note    1. 支持 128 B (SOH) 与 1024 B (STX) 混合分帧、CRC16-XMODEM 校验、重复帧幂等 ACK 与 CAN 取消；
 *          2. 在收到前 512 B 写入 Slot B 后立即解析 OtaImageHeader_t 锁定精确总长度，
 *             即使串口发送工具未在 Packet 0 携带文件大小或尾部带 0x1A 填充也能精确截断
 */

#include "boot_ymodem.h"
#include "boot_flash.h"
#include "boot_uart.h"
#include "ota_crc.h"
#include "ota_format.h"
#include <stddef.h>
#include <string.h>

/** @brief YMODEM 协议控制字节常量 */
#define YMODEM_SOH (0x01U) /**< 128 字节数据帧起始符 */
#define YMODEM_STX (0x02U) /**< 1024 字节数据帧起始符 */
#define YMODEM_EOT (0x04U) /**< 文件发送结束通知 */
#define YMODEM_ACK (0x06U) /**< 正确接收应答 */
#define YMODEM_NAK (0x15U) /**< 校验错误请求重传 */
#define YMODEM_CAN (0x18U) /**< 取消传输 */
#define YMODEM_CRC (0x43U) /**< 'C'：请求 CRC-16 模式启动 */

/** @brief 协议超时与重试上限配置 */
#define YMODEM_HANDSHAKE_INTERVAL_MS (1500UL)
#define YMODEM_HANDSHAKE_MAX_TRIES   (40U)  /**< 最多等待 60 s 启动发送 */
#define YMODEM_BYTE_TIMEOUT_MS       (1000UL)
#define YMODEM_FRAME_TIMEOUT_MS      (3000UL)
#define YMODEM_MAX_ERRORS            (10U)

/** @brief 单帧载荷接收静态缓存（置于 RAM 静态区，避免占用 4 KB Bootloader 主栈） */
static uint8_t s_ym_buf[1024U + 4U];

/** @brief 向对端连续发送 3 个 CAN 取消本次传输 */
static void SendCancel(void)
{
  BootUart_SendByte(YMODEM_CAN);
  BootUart_SendByte(YMODEM_CAN);
  BootUart_SendByte(YMODEM_CAN);
}

/**
 * @brief  从 Packet 0 载荷中解析文件名与可选十进制文件大小
 * @param[in]  payload      Packet 0 载荷数据
 * @param[in]  payload_len  Packet 0 长度（128 或 1024）
 * @param[out] out_name     可选输出文件名缓冲（允许为 NULL）
 * @param[in]  name_max     out_name 缓冲区总容量（含结尾 '\0'）
 * @param[out] out_filesize 输出解析出的文件字节数（未携带或格式异常则为 0）
 */
static void ParsePacket0Info(const uint8_t *payload, uint32_t payload_len,
                             char *out_name, size_t name_max, uint32_t *out_filesize)
{
  uint32_t pos = 0UL;
  uint32_t size_val = 0UL;
  size_t max_chars = (name_max > 0U) ? (name_max - 1U) : 0U;

  while ((pos < payload_len) && (payload[pos] != 0U))
  {
    if ((out_name != NULL) && ((size_t)pos < max_chars))
    {
      out_name[pos] = (char)payload[pos];
    }
    pos++;
  }
  if ((out_name != NULL) && (name_max > 0U))
  {
    size_t term_idx = ((size_t)pos < max_chars) ? (size_t)pos : max_chars;
    out_name[term_idx] = '\0';
  }

  /* 跳过文件名结尾 '\0' 后尝试解析十进制文件大小（遇空格或 '\0' 结束） */
  if (pos < payload_len)
  {
    pos++;
  }
  while ((pos < payload_len) && (payload[pos] >= (uint8_t)'0') && (payload[pos] <= (uint8_t)'9'))
  {
    uint32_t digit = (uint32_t)(payload[pos] - (uint8_t)'0');
    if (size_val <= ((0xFFFFFFFFUL - digit) / 10UL))
    {
      size_val = (size_val * 10UL) + digit;
    }
    pos++;
  }

  if (out_filesize != NULL)
  {
    *out_filesize = size_val;
  }
}

/**
 * @brief  接收 SOH/STX 之后的完整帧体（seq, ~seq, data[pkt_size], crc16）并执行完整性校验
 * @param[in]  pkt_size 期望数据载荷长度（128 或 1024）
 * @param[out] out_seq  输出帧序号
 * @return BootErr_t    BOOT_OK 帧完整且 CRC16 匹配；BOOT_ERR_TIMEOUT/IO 失败
 */
static BootErr_t RecvFrameBody(uint32_t pkt_size, uint8_t *out_seq)
{
  uint8_t seq;
  uint8_t seq_inv;
  uint16_t rx_crc;
  uint16_t calc_crc;

  if (BootUart_RecvBytes(s_ym_buf, pkt_size + 4UL, YMODEM_BYTE_TIMEOUT_MS) != BOOT_OK)
  {
    return BOOT_ERR_TIMEOUT;
  }

  seq = s_ym_buf[0];
  seq_inv = s_ym_buf[1];
  if ((uint8_t)(seq + seq_inv) != 0xFFU)
  {
    return BOOT_ERR_IO;
  }

  rx_crc = (uint16_t)(((uint16_t)s_ym_buf[2UL + pkt_size] << 8) |
                      (uint16_t)s_ym_buf[3UL + pkt_size]);
  calc_crc = OtaCrc16_Xmodem(&s_ym_buf[2], (size_t)pkt_size);
  if (rx_crc != calc_crc)
  {
    return BOOT_ERR_IO;
  }

  *out_seq = seq;
  return BOOT_OK;
}

BootErr_t BootYmodem_ReceiveToSlotB(uint32_t *out_bytes_written,
                                    char *out_filename,
                                    size_t filename_max)
{
  uint8_t erased_mask = 0U;
  uint8_t got_pkt0 = 0U;
  uint8_t hdr_checked = 0U;
  uint8_t expected_seq = 1U;
  uint8_t err_cnt = 0U;
  uint8_t eot_cnt = 0U;
  uint32_t expected_size = 0UL;
  uint32_t written = 0UL;
  uint32_t handshake_tries = 0U;

  if (out_bytes_written != NULL)
  {
    *out_bytes_written = 0UL;
  }
  if ((out_filename != NULL) && (filename_max > 0U))
  {
    out_filename[0] = '\0';
  }

  BootUart_FlushRx();

  for (;;)
  {
    uint8_t ch = 0U;
    uint32_t wait_ms = (got_pkt0 == 0U) ? YMODEM_HANDSHAKE_INTERVAL_MS : YMODEM_FRAME_TIMEOUT_MS;
    BootErr_t rx_err;

    if (got_pkt0 == 0U)
    {
      if (handshake_tries >= YMODEM_HANDSHAKE_MAX_TRIES)
      {
        return BOOT_ERR_TIMEOUT;
      }
      BootUart_SendByte(YMODEM_CRC);
      handshake_tries++;
    }

    rx_err = BootUart_RecvByte(&ch, wait_ms);
    if (rx_err != BOOT_OK)
    {
      if (got_pkt0 == 0U)
      {
        continue;
      }
      err_cnt++;
      if (err_cnt >= YMODEM_MAX_ERRORS)
      {
        SendCancel();
        return BOOT_ERR_TIMEOUT;
      }
      BootUart_SendByte((written == 0UL) ? YMODEM_CRC : YMODEM_NAK);
      continue;
    }

    /* 握手等待期间允许终端按 Ctrl+C (0x03) 或 ESC (0x1B) 立即退出返回菜单 */
    if ((got_pkt0 == 0U) && ((ch == 0x03U) || (ch == 0x1BU)))
    {
      return BOOT_ERR_ABORT;
    }

    /* 处理对端主动发送 CAN 取消 */
    if (ch == YMODEM_CAN)
    {
      uint8_t second = 0U;
      if ((BootUart_RecvByte(&second, 200UL) == BOOT_OK) && (second == YMODEM_CAN))
      {
        return BOOT_ERR_ABORT;
      }
      continue;
    }

    /* 处理文件结束标志 EOT（标准 YMODEM：首次 EOT 回 NAK，二次 EOT 回 ACK + 'C' 收空包结束） */
    if (ch == YMODEM_EOT)
    {
      if (got_pkt0 == 0U)
      {
        continue;
      }
      eot_cnt++;
      if (eot_cnt == 1U)
      {
        BootUart_SendByte(YMODEM_NAK);
        continue;
      }

      BootUart_SendByte(YMODEM_ACK);
      BootUart_SendByte(YMODEM_CRC);

      /* 接收最终批次结束空包（Packet 0, filename[0] == 0），若发送端提前断开则宽容收尾 */
      if (BootUart_RecvByte(&ch, 2000UL) == BOOT_OK)
      {
        if ((ch == YMODEM_SOH) || (ch == YMODEM_STX))
        {
          uint32_t end_sz = (ch == YMODEM_STX) ? 1024UL : 128UL;
          uint8_t end_seq = 0U;
          if (RecvFrameBody(end_sz, &end_seq) == BOOT_OK)
          {
            BootUart_SendByte(YMODEM_ACK);
          }
        }
      }

      if (out_bytes_written != NULL)
      {
        *out_bytes_written = written;
      }
      /* 严格核对前 512 B 头已通过预检且实际写入长度精确等于头内声明总长，及时拦截提前截断包 */
      if ((hdr_checked == 0U) || (written != expected_size) ||
          (written < (OTA_IMG_HEADER_SIZE + OTA_PAYLOAD_MIN_SIZE)))
      {
        return BOOT_ERR_IO;
      }
      return BOOT_OK;
    }

    if ((ch != YMODEM_SOH) && (ch != YMODEM_STX))
    {
      if (got_pkt0 != 0U)
      {
        /* 数据阶段帧首字节失步：等待链路静默 50 ms 清空整帧残渣后发 NAK，防载荷内字节误触 CAN/EOT */
        uint8_t drain = 0U;
        while (BootUart_RecvByte(&drain, 50UL) == BOOT_OK)
        {
        }
        err_cnt++;
        if (err_cnt >= YMODEM_MAX_ERRORS)
        {
          SendCancel();
          return BOOT_ERR_IO;
        }
        BootUart_SendByte(YMODEM_NAK);
      }
      continue;
    }

    {
      uint32_t pkt_size = (ch == YMODEM_STX) ? 1024UL : 128UL;
      uint8_t seq = 0U;

      if (RecvFrameBody(pkt_size, &seq) != BOOT_OK)
      {
        BootUart_FlushRx();
        err_cnt++;
        if (err_cnt >= YMODEM_MAX_ERRORS)
        {
          SendCancel();
          return BOOT_ERR_IO;
        }
        BootUart_SendByte(YMODEM_NAK);
        continue;
      }

      /* 阶段 A：接收文件信息帧 Packet 0（seq == 0） */
      if (got_pkt0 == 0U)
      {
        if (seq != 0U)
        {
          BootUart_FlushRx();
          BootUart_SendByte(YMODEM_NAK);
          continue;
        }

        /* 空文件名表示对端结束会话 */
        if (s_ym_buf[2] == 0U)
        {
          BootUart_SendByte(YMODEM_ACK);
          return BOOT_ERR_ABORT;
        }

        ParsePacket0Info(&s_ym_buf[2], pkt_size, out_filename, filename_max, &expected_size);
        if ((expected_size > OTA_FLASH_SLOT_SIZE) ||
            ((expected_size > 0UL) &&
             (expected_size < (OTA_IMG_HEADER_SIZE + OTA_PAYLOAD_MIN_SIZE))))
        {
          SendCancel();
          return BOOT_ERR_PARAM;
        }

        got_pkt0 = 1U;
        expected_seq = 1U;
        err_cnt = 0U;
        BootUart_SendByte(YMODEM_ACK);
        BootUart_SendByte(YMODEM_CRC);
        continue;
      }

      /* 阶段 B：接收数据帧（seq = 1, 2, ... 模 256 回绕） */
      if ((written == 0UL) && (seq == 0U))
      {
        /* 对端未收到 Packet 0 的 ACK+'C' 而重发 Packet 0，幂等重回 ACK+'C' */
        BootUart_SendByte(YMODEM_ACK);
        BootUart_SendByte(YMODEM_CRC);
        continue;
      }

      if ((written > 0UL) && (seq == (uint8_t)(expected_seq - 1U)))
      {
        /* 重复收到上一帧（对端未收到我方 ACK 而重发），幂等回复 ACK 且不重复写 Flash */
        BootUart_SendByte(YMODEM_ACK);
        continue;
      }

      if (seq != expected_seq)
      {
        BootUart_FlushRx();
        err_cnt++;
        if (err_cnt >= YMODEM_MAX_ERRORS)
        {
          SendCancel();
          return BOOT_ERR_IO;
        }
        BootUart_SendByte(YMODEM_NAK);
        continue;
      }

      {
        uint32_t to_write = pkt_size;

        if (expected_size > 0UL)
        {
          if (written >= expected_size)
          {
            to_write = 0UL;
          }
          else if ((expected_size - written) < to_write)
          {
            to_write = expected_size - written;
          }
        }

        if (to_write > (OTA_FLASH_SLOT_SIZE - written))
        {
          SendCancel();
          return BOOT_ERR_PARAM;
        }

        if (to_write > 0UL)
        {
          if (BootFlash_EnsureSlotBErased(written, to_write, &erased_mask) != BOOT_OK)
          {
            SendCancel();
            return BOOT_ERR_IO;
          }
          if (BootFlash_Program(OTA_FLASH_SLOT_B_ADDR + written, &s_ym_buf[2], to_write) !=
              BOOT_OK)
          {
            SendCancel();
            return BOOT_ERR_IO;
          }
          written += to_write;
        }

        /* 收到并写入前 512 B 镜像头后立即执行头预检并锁定精确镜像总长度（自动去 0x1A 尾填充） */
        if ((hdr_checked == 0U) && (written >= OTA_IMG_HEADER_SIZE))
        {
          const OtaImageHeader_t *hdr = (const OtaImageHeader_t *)OTA_FLASH_SLOT_B_ADDR;
          uint32_t hdr_total;

          if (OtaFormat_ValidateHeader(hdr) == 0U)
          {
            SendCancel();
            return BOOT_ERR_IO;
          }

          hdr_total = OTA_IMG_HEADER_SIZE + hdr->image_size;
          if ((expected_size > 0UL) && (expected_size != hdr_total))
          {
            SendCancel();
            return BOOT_ERR_PARAM;
          }
          expected_size = hdr_total;
          hdr_checked = 1U;
        }

        expected_seq++;
        err_cnt = 0U;
        BootUart_SendByte(YMODEM_ACK);
      }
    }
  }
}
