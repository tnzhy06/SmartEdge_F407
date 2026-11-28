/**
 * @file    app_modbus_tcp.h
 * @brief   轻量级 Modbus TCP 从站协议解析与寄存器映射模块接口
 * @date    2026-11-28
 * @note    严格对齐 SRS 第 4.4 节寄存器表与 SDD 第 5.4 节功能码规范：
 *          - 支持 0x03（读保持/镜像状态）、0x04（读只读状态）、0x06（写单寄存器）、0x10（批量写寄存器）；
 *          - 自动模式下写 0x0101 返回异常码 0x04；0x10 批量写 0x0103/0x0104 采用整体合并校验规避 DR-07
 */

#ifndef APP_MODBUS_TCP_H
#define APP_MODBUS_TCP_H

#include <stdint.h>

/** @brief Modbus TCP 最大 ADU 长度（7 字节 MBAP + 253 字节 PDU = 260 字节） */
#define MODBUS_TCP_ADU_MAX 260U

/** @brief Modbus TCP 协议收发与异常统计结构体（供 CLI net 命令查看） */
typedef struct
{
  uint32_t rx_ok_cnt;   /**< 成功处理的合法请求帧数 */
  uint32_t exc_cnt;     /**< 返回 Modbus 异常响应的帧数 */
  uint32_t drop_cnt;    /**< 因 MBAP 协议头非法被静默丢弃的帧数 */
  uint8_t last_fc;      /**< 最近一次处理的功能码 */
  uint8_t last_exc;     /**< 最近一次返回的异常码（0 表示无异常） */
} ModbusTcpStats_t;

/**
 * @brief  解析一帧完整 Modbus TCP 请求 ADU 并生成响应 ADU
 * @param[in]  req      完整请求帧首地址（非空，长度 req_len）
 * @param[in]  req_len  请求帧总字节数（至少 8 字节）
 * @param[out] resp     响应缓冲区首地址（非空）
 * @param[in]  resp_max 响应缓冲区容量（建议 >= MODBUS_TCP_ADU_MAX）
 * @return uint16_t     待发送响应字节数；返回 0 表示 MBAP 非法静默丢弃或缓冲区不足
 * @note   本函数仅做内存读写与 AppCtrl_* 短锁控制调用，无任何网络阻塞 IO
 */
uint16_t ModbusTcp_HandleFrame(const uint8_t *req, uint16_t req_len,
                               uint8_t *resp, uint16_t resp_max);

/**
 * @brief  读取 Modbus TCP 协议统计计数器快照（线程安全）
 * @param[out] out 输出统计结构体指针（非空）
 */
void ModbusTcp_GetStats(ModbusTcpStats_t *out);

#endif /* APP_MODBUS_TCP_H */
