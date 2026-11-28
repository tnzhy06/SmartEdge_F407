/**
 * @file    bsp_eth.c
 * @brief   LAN8720A 以太网 PHY 软复位、非阻塞链路监测与 MAC 启停板级驱动实现
 * @date    2026-11-28
 * @note    依赖 CubeMX 在 LWIP/Target/ethernetif.c 中定义的 heth 与 LAN8742 对象；
 *          所有 PHY MDIO 访问统一由 NetTask 顺序调用，彻底避免多任务争用 MDIO 总线
 */

#include "bsp_eth.h"
#include "bsp_sys.h"
#include "main.h"
#include "lan8742.h"
#include "cmsis_os.h"
#include <stddef.h>
#include <string.h>

/** @brief CubeMX 在 LWIP/Target/ethernetif.c 中定义的全局 ETH 句柄与 PHY 对象 */
extern ETH_HandleTypeDef heth;
extern lan8742_Object_t LAN8742;

/** @brief IEEE 802.3 与 LAN8720A 常用寄存器地址及控制位定义 */
#define PHY_REG_BMCR             0x00U   /**< Basic Mode Control Register */
#define PHY_REG_BMSR             0x01U   /**< Basic Mode Status Register */
#define PHY_REG_ID1              0x02U   /**< PHY Identifier 1 (LAN8720A = 0x0007) */
#define PHY_REG_SMR              0x12U   /**< Special Modes Register (bit4:0 = PHYAD) */
#define PHY_REG_PHYSCSR          0x1FU   /**< PHY Special Control/Status Register */
#define PHY_BMCR_SOFT_RESET      0x8000U /**< 写 1 触发软复位，复位完成后硬件自动清零 */
#define PHY_BMCR_AUTONEG_EN      0x1000U /**< 使能自动协商 */
#define PHY_BMCR_RESTART_AUTONEG 0x0200U /**< 重新触发自动协商 */
#define PHY_SOFT_RESET_TMO_MS    500U    /**< 软复位等待上限（ms） */

/** @brief 驱动内部运行状态（原子/单任务访问） */
static volatile uint8_t s_lwip_ready = 0U;
static uint8_t s_phy_addr = BSP_ETH_DEFAULT_PHY_ADDR;
static uint8_t s_phy_detected = 0U;
static uint8_t s_mac_started = 0U;

/** @brief 缓存的 PHY/MAC 诊断快照（仅由 NetTask 刷新，供 CliTask 无竞态只读拷贝） */
static BspEthDiag_t s_diag_cache;

/**
 * @brief  判断 ETH HAL 句柄是否处于可用的 READY 或 STARTED 状态（显式排除 RESET 与 ERROR 故障态）
 * @return uint8_t 1 可用，0 未初始化或处于错误态
 */
static uint8_t IsEthHalReady(void)
{
  return ((heth.Instance == ETH) &&
          ((heth.gState == HAL_ETH_STATE_READY) || (heth.gState == HAL_ETH_STATE_STARTED)))
           ? 1U
           : 0U;
}

/**
 * @brief  校验指定地址的 PHY ID1 寄存器是否合法（排除 MDIO 断线/浮空读回的全 0 或全 F 假应答）
 * @param[in] addr PHY 地址（0..31）
 * @return uint8_t 1 存在真实 PHY，0 无效或总线异常
 */
static uint8_t IsPhyIdValid(uint8_t addr)
{
  uint32_t reg_id1 = 0UL;

  if ((HAL_ETH_ReadPHYRegister(&heth, addr, PHY_REG_ID1, &reg_id1) == HAL_OK) &&
      (reg_id1 != 0x0000UL) && (reg_id1 != 0xFFFFUL))
  {
    return 1U;
  }
  return 0U;
}

/**
 * @brief  探测物理 LAN8720A 的 MDIO 地址（优先尝试默认地址 1，再扫描 0..31）
 * @param[out] out_addr 输出探测到的合法 PHY 地址（0..31）
 * @return uint8_t 1 探测成功，0 未发现有效 PHY
 */
static uint8_t ProbePhyAddress(uint8_t *out_addr)
{
  uint32_t reg_smr = 0UL;

  /* 优先探测微雪模块默认地址 1（PHYAD0 上拉），加速正常开机流程 */
  if (IsPhyIdValid(BSP_ETH_DEFAULT_PHY_ADDR) != 0U)
  {
    *out_addr = BSP_ETH_DEFAULT_PHY_ADDR;
    return 1U;
  }

  /* 兜底全地址扫描：借助 LAN8720/LAN8742 特有的 Reg18 (SMR) 低 5 位匹配并二次核验真实 ID1 */
  for (uint8_t addr = 0U; addr <= 31U; addr++)
  {
    if ((HAL_ETH_ReadPHYRegister(&heth, addr, PHY_REG_SMR, &reg_smr) == HAL_OK) &&
        (reg_smr != 0xFFFFUL) && ((reg_smr & 0x1FUL) == (uint32_t)addr))
    {
      if (IsPhyIdValid(addr) != 0U)
      {
        *out_addr = addr;
        return 1U;
      }
    }
  }

  return 0U;
}

AppErr_t Bsp_EthPhySoftReset(void)
{
  uint32_t reg_val = 0UL;
  uint32_t start_tick;
  uint8_t addr = BSP_ETH_DEFAULT_PHY_ADDR;

  /* 1. 再次强制确认 PA4（选贴 SPI Flash #CS）为高电平，避免其拉坏 PA7 (CRS_DV) */
  if (Bsp_FlashGuardIsHigh() == 0U)
  {
    HAL_GPIO_WritePin(FLASH_CS_GUARD_GPIO_Port, FLASH_CS_GUARD_Pin, GPIO_PIN_SET);
  }

  /* 若 ETH MAC 未就绪或因缺 50 MHz REF_CLK 落入 HAL_ETH_STATE_ERROR，安全退让不卡死 */
  if (IsEthHalReady() == 0U)
  {
    s_phy_detected = 0U;
    return APP_ERR_NOT_RDY;
  }

  /* 2. 在 PHY_PRE_CONFIG 阶段 LAN8742_Init 尚未执行，必须先设置 168 MHz 对应的 MDIO 分频 */
  HAL_ETH_SetMDIOClockRange(&heth);

  if (ProbePhyAddress(&addr) == 0U)
  {
    s_phy_detected = 0U;
    return APP_ERR_NOT_RDY;
  }

  s_phy_addr = addr;
  s_phy_detected = 1U;

  /* 3. 微雪 LAN8720 无独立硬件复位脚接入 MCU，通过 MDIO 写 BMCR bit15 执行软件复位 */
  if (HAL_ETH_WritePHYRegister(&heth, s_phy_addr, PHY_REG_BMCR, PHY_BMCR_SOFT_RESET) != HAL_OK)
  {
    return APP_ERR_IO;
  }

  start_tick = HAL_GetTick();
  do
  {
    if (osKernelGetState() == osKernelRunning)
    {
      (void)osDelay(10U);
    }
    else
    {
      HAL_Delay(10U);
    }

    if (HAL_ETH_ReadPHYRegister(&heth, s_phy_addr, PHY_REG_BMCR, &reg_val) != HAL_OK)
    {
      return APP_ERR_IO;
    }
    if ((HAL_GetTick() - start_tick) >= PHY_SOFT_RESET_TMO_MS)
    {
      return APP_ERR_TIMEOUT;
    }
  } while ((reg_val & PHY_BMCR_SOFT_RESET) != 0UL);

  /* 4. 显式开启并重启自动协商；立即返回，绝不在此阻塞等待网线插入（满足 DR-04） */
  if (HAL_ETH_WritePHYRegister(&heth, s_phy_addr, PHY_REG_BMCR,
                               (PHY_BMCR_AUTONEG_EN | PHY_BMCR_RESTART_AUTONEG)) != HAL_OK)
  {
    return APP_ERR_IO;
  }

  return APP_OK;
}

void Bsp_EthMarkLwipReady(void)
{
  /* 同步记录在 low_level_init 阶段是否已启动 MAC（新版 HAL ETH 运行态为 HAL_ETH_STATE_STARTED） */
  if (heth.gState == HAL_ETH_STATE_STARTED)
  {
    s_mac_started = 1U;
  }
  __atomic_store_n(&s_lwip_ready, 1U, __ATOMIC_RELEASE);
}

uint8_t Bsp_EthIsLwipReady(void)
{
  return __atomic_load_n(&s_lwip_ready, __ATOMIC_ACQUIRE);
}

BspEthLinkMode_t Bsp_EthGetLinkMode(void)
{
  int32_t st;
  uint8_t probe_addr = BSP_ETH_DEFAULT_PHY_ADDR;

  if (IsEthHalReady() == 0U)
  {
    s_phy_detected = 0U;
    return BSP_ETH_LINK_DOWN;
  }

  /* 防御性校验 LAN8742 总线 IO 回调非空，杜绝空函数指针解引用触发 HardFault */
  if ((LAN8742.IO.ReadReg == NULL) || (LAN8742.IO.WriteReg == NULL) || (LAN8742.IO.GetTick == NULL))
  {
    s_phy_detected = 0U;
    return BSP_ETH_LINK_DOWN;
  }

  /* 若开机时 PHY 未就绪（如延迟上电/抖动恢复），先用真实 ID1 探活并补做软复位，再调 LAN8742_Init */
  if (LAN8742.Is_Initialized == 0U)
  {
    HAL_ETH_SetMDIOClockRange(&heth);
    if (ProbePhyAddress(&probe_addr) == 0U)
    {
      s_phy_detected = 0U;
      return BSP_ETH_LINK_DOWN;
    }
    if (Bsp_EthPhySoftReset() != APP_OK)
    {
      s_phy_detected = 0U;
      return BSP_ETH_LINK_DOWN;
    }
    if (LAN8742_Init(&LAN8742) != LAN8742_STATUS_OK)
    {
      s_phy_detected = 0U;
      return BSP_ETH_LINK_DOWN;
    }
    s_phy_addr = (uint8_t)LAN8742.DevAddr;
    s_phy_detected = 1U;
  }
  else
  {
    s_phy_addr = (uint8_t)LAN8742.DevAddr;
    /* 运行期若 MDIO 松脱读回 0xFFFF/0x0000，直接判 DOWN，防止 LAN8742_GetLinkState 误报 10M-HD */
    if (IsPhyIdValid(s_phy_addr) == 0U)
    {
      s_phy_detected = 0U;
      return BSP_ETH_LINK_DOWN;
    }
    s_phy_detected = 1U;
  }

  st = LAN8742_GetLinkState(&LAN8742);
  switch (st)
  {
    case LAN8742_STATUS_100MBITS_FULLDUPLEX:
      return BSP_ETH_LINK_100M_FD;
    case LAN8742_STATUS_100MBITS_HALFDUPLEX:
      return BSP_ETH_LINK_100M_HD;
    case LAN8742_STATUS_10MBITS_FULLDUPLEX:
      return BSP_ETH_LINK_10M_FD;
    case LAN8742_STATUS_10MBITS_HALFDUPLEX:
      return BSP_ETH_LINK_10M_HD;
    default:
      return BSP_ETH_LINK_DOWN;
  }
}

uint8_t Bsp_EthIsLinkUp(void)
{
  return (Bsp_EthGetLinkMode() != BSP_ETH_LINK_DOWN) ? 1U : 0U;
}

AppErr_t Bsp_EthStartMac(BspEthLinkMode_t mode)
{
  ETH_MACConfigTypeDef mac_conf = {0};
  uint32_t speed;
  uint32_t duplex;

  if (IsEthHalReady() == 0U)
  {
    return APP_ERR_NOT_RDY;
  }

  switch (mode)
  {
    case BSP_ETH_LINK_100M_FD:
      speed = ETH_SPEED_100M;
      duplex = ETH_FULLDUPLEX_MODE;
      break;
    case BSP_ETH_LINK_100M_HD:
      speed = ETH_SPEED_100M;
      duplex = ETH_HALFDUPLEX_MODE;
      break;
    case BSP_ETH_LINK_10M_FD:
      speed = ETH_SPEED_10M;
      duplex = ETH_FULLDUPLEX_MODE;
      break;
    case BSP_ETH_LINK_10M_HD:
      speed = ETH_SPEED_10M;
      duplex = ETH_HALFDUPLEX_MODE;
      break;
    default:
      return APP_ERR_PARAM;
  }

  /* 若 MAC 当前处于 STARTED 运行态，必须先 Stop_IT 回到 READY 态，SetMACConfig/Start_IT 才会接受 */
  if (heth.gState == HAL_ETH_STATE_STARTED)
  {
    if (HAL_ETH_Stop_IT(&heth) != HAL_OK)
    {
      return APP_ERR_IO;
    }
    s_mac_started = 0U;
  }

  if (heth.gState != HAL_ETH_STATE_READY)
  {
    return APP_ERR_BUSY;
  }

  if (HAL_ETH_GetMACConfig(&heth, &mac_conf) != HAL_OK)
  {
    return APP_ERR_IO;
  }

  mac_conf.Speed = speed;
  mac_conf.DuplexMode = duplex;
  if (HAL_ETH_SetMACConfig(&heth, &mac_conf) != HAL_OK)
  {
    return APP_ERR_IO;
  }

  if (HAL_ETH_Start_IT(&heth) != HAL_OK)
  {
    return APP_ERR_IO;
  }

  s_mac_started = 1U;
  return APP_OK;
}

AppErr_t Bsp_EthStopMac(void)
{
  if (IsEthHalReady() == 0U)
  {
    s_mac_started = 0U;
    return APP_OK;
  }

  if (heth.gState == HAL_ETH_STATE_STARTED)
  {
    if (HAL_ETH_Stop_IT(&heth) != HAL_OK)
    {
      return APP_ERR_IO;
    }
  }

  s_mac_started = 0U;
  return APP_OK;
}

const char *Bsp_EthLinkModeStr(BspEthLinkMode_t mode)
{
  switch (mode)
  {
    case BSP_ETH_LINK_100M_FD:
      return "100M-FD";
    case BSP_ETH_LINK_100M_HD:
      return "100M-HD";
    case BSP_ETH_LINK_10M_FD:
      return "10M-FD";
    case BSP_ETH_LINK_10M_HD:
      return "10M-HD";
    default:
      return "DOWN";
  }
}

void Bsp_EthRefreshDiag(BspEthLinkMode_t mode)
{
  BspEthDiag_t snap;
  uint32_t reg_val = 0UL;
  uint32_t primask;

  memset(&snap, 0, sizeof(snap));
  snap.lwip_ready = Bsp_EthIsLwipReady();
  snap.phy_ready = s_phy_detected;
  snap.mac_started = (heth.gState == HAL_ETH_STATE_STARTED) ? 1U : s_mac_started;
  snap.phy_addr = (LAN8742.Is_Initialized != 0U) ? (uint8_t)LAN8742.DevAddr : s_phy_addr;
  snap.pa4_high = Bsp_FlashGuardIsHigh();
  snap.link_mode = (uint8_t)mode;
  snap.eth_gstate = (uint32_t)heth.gState;
  snap.eth_err_code = heth.ErrorCode;

  if (IsEthHalReady() != 0U)
  {
    uint8_t addr = snap.phy_addr;

    if (HAL_ETH_ReadPHYRegister(&heth, addr, PHY_REG_BMCR, &reg_val) == HAL_OK)
    {
      snap.bcr = (uint16_t)(reg_val & 0xFFFFUL);
    }
    /* BSR 的 Link 位具有低电平锁存特性，读两次获取实时链路状态 */
    (void)HAL_ETH_ReadPHYRegister(&heth, addr, PHY_REG_BMSR, &reg_val);
    if (HAL_ETH_ReadPHYRegister(&heth, addr, PHY_REG_BMSR, &reg_val) == HAL_OK)
    {
      snap.bsr = (uint16_t)(reg_val & 0xFFFFUL);
    }
    if (HAL_ETH_ReadPHYRegister(&heth, addr, PHY_REG_ID1, &reg_val) == HAL_OK)
    {
      snap.id1 = (uint16_t)(reg_val & 0xFFFFUL);
    }
    if (HAL_ETH_ReadPHYRegister(&heth, addr, PHY_REG_PHYSCSR, &reg_val) == HAL_OK)
    {
      snap.scsr = (uint16_t)(reg_val & 0xFFFFUL);
    }
  }

  /* 仅用微秒级短临界区更新缓存结构体，彻底避免 CliTask 与 NetTask 并发争用 MDIO 总线 */
  primask = __get_PRIMASK();
  __disable_irq();
  s_diag_cache = snap;
  __set_PRIMASK(primask);
}

void Bsp_EthGetDiag(BspEthDiag_t *out)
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
}
