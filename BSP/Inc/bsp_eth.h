/**
 * @file    bsp_eth.h
 * @brief   LAN8720A 以太网 PHY 软复位、非阻塞链路监测与 MAC 启停板级驱动接口
 * @date    2026-11-28
 * @note    依赖 CubeMX 生成的 ETH HAL、lan8742 组件与 PA4 (FLASH_CS_GUARD) 隔离引脚；
 *          严禁依赖 App 层模块，所有操作均为非阻塞设计（无网线绝不死等）
 */

#ifndef BSP_ETH_H
#define BSP_ETH_H

#include <stdint.h>
#include "app_err.h"

/** @brief 微雪 LAN8720 ETH Board 默认硬件 PHY 地址（PHYAD0 上拉 = 1） */
#define BSP_ETH_DEFAULT_PHY_ADDR 1U

/** @brief 链路速率与双工状态枚举（与 LAN8742/LAN8720 寄存器解析对齐） */
typedef enum
{
  BSP_ETH_LINK_DOWN = 0U, /**< 网线未连通或自协商未完成 */
  BSP_ETH_LINK_10M_HD,    /**< 10 Mbps 半双工 */
  BSP_ETH_LINK_10M_FD,    /**< 10 Mbps 全双工 */
  BSP_ETH_LINK_100M_HD,   /**< 100 Mbps 半双工 */
  BSP_ETH_LINK_100M_FD    /**< 100 Mbps 全双工 */
} BspEthLinkMode_t;

/** @brief 以太网 PHY 与 MAC 底层诊断快照结构体（供 CLI net 命令排查硬件接线） */
typedef struct
{
  uint8_t lwip_ready;    /**< MX_LWIP_Init 是否已完成（1=就绪） */
  uint8_t phy_ready;     /**< PHY 芯片是否被成功探测（1=在线） */
  uint8_t mac_started;   /**< ETH MAC 中断收发是否已启动（1=运行中） */
  uint8_t phy_addr;      /**< 探测到的 PHY 地址（正常应为 1） */
  uint8_t pa4_high;      /**< PA4 选贴 Flash 片选隔离电平（应恒为 1） */
  uint8_t link_mode;     /**< 当前链路状态（BspEthLinkMode_t） */
  uint16_t bcr;          /**< PHY Reg0 (BMCR) 原始值 */
  uint16_t bsr;          /**< PHY Reg1 (BMSR) 原始值 */
  uint16_t id1;          /**< PHY Reg2 (PHYIDR1，LAN8720A 为 0x0007) */
  uint16_t scsr;         /**< PHY Reg31 (PHYSCSR) 原始值 */
  uint32_t eth_gstate;   /**< heth.gState HAL 状态枚举 */
  uint32_t eth_err_code; /**< heth.ErrorCode 最近错误掩码 */
} BspEthDiag_t;

/**
 * @brief  通过 MDIO 执行 LAN8720A PHY 软复位并开启自动协商（非阻塞，不等待网线插入）
 * @return AppErr_t APP_OK 软复位成功；APP_ERR_NOT_RDY 未检测到 PHY（如未接模块/缺 50MHz 时钟）；
 *                  APP_ERR_TIMEOUT 软复位超时；APP_ERR_IO MDIO 读写失败
 * @note   应在 LWIP/Target/ethernetif.c 的 USER CODE BEGIN PHY_PRE_CONFIG 中调用；
 *         内部会先校验 PA4 处于高电平并调用 HAL_ETH_SetMDIOClockRange() 配置 MDIO 时钟分频
 */
AppErr_t Bsp_EthPhySoftReset(void);

/**
 * @brief  标记 CubeMX MX_LWIP_Init() 已执行完毕（在 lwip.c USER CODE BEGIN 3 调用）
 */
void Bsp_EthMarkLwipReady(void);

/**
 * @brief  查询 LwIP 协议栈是否已完成基础初始化
 * @return uint8_t 1 表示已就绪，0 表示尚未完成
 */
uint8_t Bsp_EthIsLwipReady(void);

/**
 * @brief  读取当前以太网 PHY 物理链路与协商速率双工状态（非阻塞）
 * @return BspEthLinkMode_t BSP_ETH_LINK_DOWN 表示未连通，其余枚举表示已连通的速率与双工模式
 */
BspEthLinkMode_t Bsp_EthGetLinkMode(void);

/**
 * @brief  判断以太网物理链路是否连通（供快速布尔查询）
 * @return uint8_t 1=Link Up，0=Link Down
 */
uint8_t Bsp_EthIsLinkUp(void);

/**
 * @brief  按协商结果配置 ETH MAC 速率/双工并启动中断收发（HAL_ETH_Start_IT）
 * @param[in] mode Bsp_EthGetLinkMode() 返回的非 DOWN 链路模式
 * @return AppErr_t APP_OK 成功；APP_ERR_PARAM 模式非法；APP_ERR_NOT_RDY ETH 未初始化；APP_ERR_IO HAL 报错
 */
AppErr_t Bsp_EthStartMac(BspEthLinkMode_t mode);

/**
 * @brief  停止 ETH MAC 中断收发（网线拔出时调用）
 * @return AppErr_t APP_OK 成功或本就处于停止态；APP_ERR_IO HAL 停止失败
 */
AppErr_t Bsp_EthStopMac(void);

/**
 * @brief  获取以太网链路模式对应的简短英文字符串（如 "100M-FD" / "DOWN"）
 * @param[in] mode 链路模式枚举
 * @return const char* 英文描述字符串
 */
const char *Bsp_EthLinkModeStr(BspEthLinkMode_t mode);

/**
 * @brief  刷新 ETH MAC 与 LAN8720 PHY 底层寄存器缓存（仅允许由 NetTask 调用，避免 MDIO 并发）
 * @param[in] mode 最新链路模式（由 Bsp_EthGetLinkMode() 获得）
 */
void Bsp_EthRefreshDiag(BspEthLinkMode_t mode);

/**
 * @brief  获取最近一次缓存的 ETH MAC 与 LAN8720 PHY 底层诊断快照（线程安全，不触发 MDIO 硬件访问）
 * @param[out] out 输出诊断结构体指针（非空）
 */
void Bsp_EthGetDiag(BspEthDiag_t *out);

#endif /* BSP_ETH_H */
