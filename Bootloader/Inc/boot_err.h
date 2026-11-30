/**
 * @file    boot_err.h
 * @brief   SmartEdge_F407 Bootloader 统一返回码定义
 * @date    2026-11-30
 * @note    语义与主工程 App/Inc/app_err.h 保持一致（0 成功，负值失败）
 */

#ifndef BOOT_ERR_H
#define BOOT_ERR_H

/** @brief Bootloader 全局统一返回码 */
typedef enum
{
  BOOT_OK = 0,          /**< 操作成功 */
  BOOT_ERR_PARAM = -1,  /**< 参数越界或指针为空 */
  BOOT_ERR_PERM = -2,   /**< 禁止访问的地址区域（如 Bootloader 或 Sector 11） */
  BOOT_ERR_TIMEOUT = -4, /**< 串口收发或等待超时 */
  BOOT_ERR_IO = -6,     /**< Flash 擦写、CRC 或 SHA-256 校验失败 */
  BOOT_ERR_ABORT = -8   /**< 对端主动取消传输（如 YMODEM CAN） */
} BootErr_t;

#endif /* BOOT_ERR_H */
