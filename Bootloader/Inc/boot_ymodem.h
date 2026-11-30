/**
 * @file    boot_ymodem.h
 * @brief   Bootloader 串口标准 YMODEM-1K 固件接收器接口（边收边写 Slot B）
 * @date    2026-11-30
 * @note    兼容 Tera Term / SecureCRT / Xshell / lrzsz 以及本项目 PC 上位机 Tab 5 YMODEM 发送端；
 *          同时支持从第 0 包文件大小字段与前 512 B OtaImageHeader_t 自动识别精确长度，
 *          彻底避免尾部 0x1A SUB 填充字节破坏 SHA-256 摘要
 */

#ifndef BOOT_YMODEM_H
#define BOOT_YMODEM_H

#include <stddef.h>
#include <stdint.h>
#include "boot_err.h"

/**
 * @brief  通过 USART1 执行一次完整 YMODEM-1K 接收，并将有效字节直接写入 Slot B（0x0808_0000）
 * @param[out] out_bytes_written 实际写入 Slot B 的有效总字节数（可选，允许为 NULL）
 * @param[out] out_filename      可选输出发送端上报的文件名（允许为 NULL）
 * @param[in]  filename_max      out_filename 缓冲区最大容量（out_filename 非空时至少为 1）
 * @return BootErr_t             BOOT_OK 传输完成；BOOT_ERR_TIMEOUT 等待超时；
 *                               BOOT_ERR_ABORT 对端取消；BOOT_ERR_IO 校验/写 Flash 失败
 */
BootErr_t BootYmodem_ReceiveToSlotB(uint32_t *out_bytes_written,
                                    char *out_filename,
                                    size_t filename_max);

#endif /* BOOT_YMODEM_H */
