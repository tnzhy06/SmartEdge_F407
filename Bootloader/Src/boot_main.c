/**
 * @file    boot_main.c
 * @brief   SmartEdge_F407 独立裸机 Bootloader 主流程、搬运状态机、串口救砖菜单与干净跳转
 * @date    2026-11-30
 * @note    1. 严禁调用 HAL_RCC_DeInit()（其末尾强写 RCC_CSR_RMVF 会清空硬件复位标志），改为手写
 *             ResetClockToHsi()，确保 App 的 Bsp_SysEarlyInit() 完整捕获 IWDG/POR/NRST/SW；
 *          2. 跳转 TRIAL_BOOT 新固件前启封 ~8 s 硬件 IWDG，即使坏固件首条指令即 HardFault 也能
 *             自动触发 3 次复位并停留在 USART1 YMODEM 救砖菜单，彻底杜绝变砖；
 *          3. 切 MSP 与跳转 Reset_Handler 在单段内联汇编内完成，彻底消除切栈后读写局部变量的隐患
 */

#include "boot_flash.h"
#include "boot_meta.h"
#include "boot_uart.h"
#include "boot_ymodem.h"
#include "ota_format.h"
#include "ota_meta.h"
#include "ota_sha256.h"
#include "stm32f4xx_hal.h"
#include <stdint.h>
#include <string.h>

/** @brief Bootloader 版本号字符串 */
#define BOOT_VERSION_STR "1.0.0"

/** @brief 上电按住 PA0 (SW2) 强制进救砖菜单的去抖确认时长（单位：ms） */
#define BOOT_FORCE_KEY_HOLD_MS (500UL)

/** @brief 救砖菜单 LED2 快闪半周期（100 ms -> 5 Hz 快闪，肉眼易分辨） */
#define BOOT_RECOVERY_LED_MS (100UL)

/** @brief GPIO 引脚映射（严格遵循 HW 7.2 节） */
#define BOOT_KEY_PORT      GPIOA
#define BOOT_KEY_PIN       GPIO_PIN_0  /**< 板载 SW2 按键（下拉输入，按下高电平） */
#define BOOT_FLASH_CS_PORT GPIOA
#define BOOT_FLASH_CS_PIN  GPIO_PIN_4  /**< 板载选贴 SPI Flash #CS 隔离拉高 */
#define BOOT_LED_PORT      GPIOB
#define BOOT_LED_PIN       GPIO_PIN_2  /**< 板载 LED2（高电平点亮） */

/**
 * @brief  配置 STM32F407 主频至 168 MHz（HSE 8 MHz / M4 * N168 / P2，与主工程完全一致）
 * @note   若外置 HSE 异常起振失败，自动回退 HSI 16 MHz 保障串口与救砖流程仍可运行
 */
static void SystemClock_Config(void)
{
  RCC_OscInitTypeDef osc = {0};
  RCC_ClkInitTypeDef clk = {0};

  __HAL_RCC_PWR_CLK_ENABLE();
  __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);

  osc.OscillatorType = RCC_OSCILLATORTYPE_HSE | RCC_OSCILLATORTYPE_LSI;
  osc.HSEState = RCC_HSE_ON;
  osc.LSIState = RCC_LSI_ON;
  osc.PLL.PLLState = RCC_PLL_ON;
  osc.PLL.PLLSource = RCC_PLLSOURCE_HSE;
  osc.PLL.PLLM = 4UL;
  osc.PLL.PLLN = 168UL;
  osc.PLL.PLLP = RCC_PLLP_DIV2;
  osc.PLL.PLLQ = 7UL;
  if (HAL_RCC_OscConfig(&osc) != HAL_OK)
  {
    /* HSE 起振异常时保持默认 HSI 16 MHz 降级运行，不死循环卡死 */
    return;
  }

  clk.ClockType = RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_PCLK1 |
                  RCC_CLOCKTYPE_PCLK2;
  clk.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
  clk.AHBCLKDivider = RCC_SYSCLK_DIV1;
  clk.APB1CLKDivider = RCC_HCLK_DIV4;
  clk.APB2CLKDivider = RCC_HCLK_DIV2;
  (void)HAL_RCC_ClockConfig(&clk, FLASH_LATENCY_5);
}

/**
 * @brief  初始化 Bootloader 所需的最小 GPIO（PA4 Flash 隔离拉高、PA0 按键、PB2 LED2）
 */
static void BootGpio_Init(void)
{
  GPIO_InitTypeDef gpio = {0};

  __HAL_RCC_GPIOA_CLK_ENABLE();
  __HAL_RCC_GPIOB_CLK_ENABLE();

  /* PA4：拉高屏蔽板载选贴 SPI Flash U5 */
  HAL_GPIO_WritePin(BOOT_FLASH_CS_PORT, BOOT_FLASH_CS_PIN, GPIO_PIN_SET);
  gpio.Pin = BOOT_FLASH_CS_PIN;
  gpio.Mode = GPIO_MODE_OUTPUT_PP;
  gpio.Pull = GPIO_NOPULL;
  gpio.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(BOOT_FLASH_CS_PORT, &gpio);

  /* PA0：板载 SW2 按键（外部 10 kΩ 下拉，按下为高电平） */
  gpio.Pin = BOOT_KEY_PIN;
  gpio.Mode = GPIO_MODE_INPUT;
  gpio.Pull = GPIO_NOPULL;
  HAL_GPIO_Init(BOOT_KEY_PORT, &gpio);

  /* PB2：板载 LED2 指示灯（高电平点亮） */
  HAL_GPIO_WritePin(BOOT_LED_PORT, BOOT_LED_PIN, GPIO_PIN_SET);
  gpio.Pin = BOOT_LED_PIN;
  gpio.Mode = GPIO_MODE_OUTPUT_PP;
  gpio.Pull = GPIO_NOPULL;
  gpio.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(BOOT_LED_PORT, &gpio);
}

/**
 * @brief  检测上电时用户是否持续按住 PA0 (SW2) 满 500 ms 以强制进入救砖菜单
 * @return uint8_t 1 触发强制进入；0 未触发
 */
static uint8_t CheckForceKeyHold(void)
{
  uint32_t start;

  if (HAL_GPIO_ReadPin(BOOT_KEY_PORT, BOOT_KEY_PIN) != GPIO_PIN_SET)
  {
    return 0U;
  }

  start = HAL_GetTick();
  while ((HAL_GetTick() - start) < BOOT_FORCE_KEY_HOLD_MS)
  {
    if (HAL_GPIO_ReadPin(BOOT_KEY_PORT, BOOT_KEY_PIN) != GPIO_PIN_SET)
    {
      return 0U;
    }
    HAL_Delay(20UL);
  }

  return 1U;
}

/**
 * @brief  读取并立即清除 RTC_BKP_DR2 中的 OTA 交接魔数（直接访问硬件寄存器 RTC->BKP2R）
 * @return uint8_t 1 检测到 OTA_REQ_MAGIC；0 无标志
 */
static uint8_t ConsumeRtcOtaRequest(void)
{
  __HAL_RCC_PWR_CLK_ENABLE();
  HAL_PWR_EnableBkUpAccess();

  if (RTC->BKP2R == OTA_REQ_MAGIC)
  {
    RTC->BKP2R = 0UL;
    return 1U;
  }
  return 0U;
}

/**
 * @brief  仅在跳转 TRIAL_BOOT 新固件前启封约 8 s 硬件 IWDG，防止坏包首条指令死机永久变砖
 * @note   LSI 标称 32 kHz / 128 = 250 Hz，Reload = 2000 -> 标称 ~8.0 s（最坏 47 kHz 下仍 >= 5.4 s），
 *         足够 App 完成 SystemClock + MX_LWIP_Init + 1.5 s 预热并由 Bsp_WdtStart() 接管为 ~4.0 s
 */
static void ArmTrialIwdg(void)
{
  IWDG_HandleTypeDef hiwdg = {0};

  hiwdg.Instance = IWDG;
  hiwdg.Init.Prescaler = IWDG_PRESCALER_128;
  hiwdg.Init.Reload = 2000UL;
  (void)HAL_IWDG_Init(&hiwdg);
  (void)HAL_IWDG_Refresh(&hiwdg);
}

/**
 * @brief  打印当前 Slot A、Slot B 头部信息及元数据诊断摘要
 */
static void PrintBootDiag(void)
{
  OtaMetaRecord_t meta;
  OtaImageHeader_t hdr_a;
  OtaImageHeader_t hdr_b;
  uint8_t err_a = 0U;
  uint8_t err_b = 0U;
  uint8_t has_meta = BootMeta_ReadLatest(&meta);

  BootUart_Printf("\r\n--- Bootloader Status ---\r\n");
  BootUart_Printf(" Meta   : %s | seq=%lu | state=%s | attempts=%u/%u | src=%s | err=%s\r\n",
                  (has_meta != 0U) ? "VALID" : "EMPTY",
                  (unsigned long)meta.seq,
                  OtaMeta_StateStr(meta.state),
                  (unsigned int)meta.boot_attempts,
                  (unsigned int)OTA_MAX_BOOT_ATTEMPTS,
                  OtaMeta_SourceStr(meta.last_source),
                  OtaMeta_ErrStr(meta.last_err));

  if (BootFlash_VerifySlot(OTA_FLASH_SLOT_A_ADDR, &hdr_a, &err_a) == BOOT_OK)
  {
    BootUart_Printf(" Slot A : VALID v%u.%u.%u | size=%lu B | sha=%02X%02X%02X%02X...\r\n",
                    (unsigned int)hdr_a.fw_major, (unsigned int)hdr_a.fw_minor,
                    (unsigned int)hdr_a.fw_patch, (unsigned long)hdr_a.image_size,
                    (unsigned int)hdr_a.image_sha256[0], (unsigned int)hdr_a.image_sha256[1],
                    (unsigned int)hdr_a.image_sha256[2], (unsigned int)hdr_a.image_sha256[3]);
  }
  else
  {
    BootUart_Printf(" Slot A : INVALID (%s)\r\n", OtaMeta_ErrStr(err_a));
  }

  if (BootFlash_VerifySlot(OTA_FLASH_SLOT_B_ADDR, &hdr_b, &err_b) == BOOT_OK)
  {
    BootUart_Printf(" Slot B : VALID v%u.%u.%u | size=%lu B | sha=%02X%02X%02X%02X...\r\n",
                    (unsigned int)hdr_b.fw_major, (unsigned int)hdr_b.fw_minor,
                    (unsigned int)hdr_b.fw_patch, (unsigned long)hdr_b.image_size,
                    (unsigned int)hdr_b.image_sha256[0], (unsigned int)hdr_b.image_sha256[1],
                    (unsigned int)hdr_b.image_sha256[2], (unsigned int)hdr_b.image_sha256[3]);
  }
  else
  {
    BootUart_Printf(" Slot B : INVALID (%s)\r\n", OtaMeta_ErrStr(err_b));
  }
  BootUart_Printf("-------------------------\r\n");
}

/**
 * @brief  将系统时钟树干净复位回 HSI 16 MHz 默认态，同时严格保留 RCC->CSR 复位标志与 LSI 状态
 * @note   替代 HAL_RCC_DeInit()（后者末尾强制执行 SET_BIT(RCC->CSR, RCC_CSR_RMVF) 会擦除复位原因）
 */
static void ResetClockToHsi(void)
{
  uint32_t start;

  /* 1. 打开内部 16 MHz HSI 并等待就绪 */
  SET_BIT(RCC->CR, RCC_CR_HSION);
  start = HAL_GetTick();
  while (READ_BIT(RCC->CR, RCC_CR_HSIRDY) == 0UL)
  {
    if ((HAL_GetTick() - start) >= 100UL)
    {
      break;
    }
  }

  /* 2. 将 SYSCLK 切回 HSI 并复位 AHB/APB1/APB2 分频寄存器 */
  RCC->CFGR = 0UL;
  start = HAL_GetTick();
  while ((RCC->CFGR & RCC_CFGR_SWS) != 0UL)
  {
    if ((HAL_GetTick() - start) >= 100UL)
    {
      break;
    }
  }

  /* 3. 关闭 HSE / CSS / 主 PLL / PLLI2S 并等待锁相环彻底停振 */
  CLEAR_BIT(RCC->CR, RCC_CR_HSEON | RCC_CR_CSSON | RCC_CR_PLLON | RCC_CR_PLLI2SON);
  start = HAL_GetTick();
  while (READ_BIT(RCC->CR, RCC_CR_PLLRDY | RCC_CR_PLLI2SRDY) != 0UL)
  {
    if ((HAL_GetTick() - start) >= 100UL)
    {
      break;
    }
  }
  CLEAR_BIT(RCC->CR, RCC_CR_HSEBYP);

  /* 4. 恢复 PLLCFGR/PLLI2SCFGR 硬件复位初值，禁止并清除所有 RCC 中断标志（绝不碰 RCC->CSR） */
  RCC->PLLCFGR = RCC_PLLCFGR_PLLM_4 | RCC_PLLCFGR_PLLN_6 | RCC_PLLCFGR_PLLN_7 |
                 RCC_PLLCFGR_PLLQ_2;
  RCC->PLLI2SCFGR = RCC_PLLI2SCFGR_PLLI2SN_6 | RCC_PLLI2SCFGR_PLLI2SN_7 |
                    RCC_PLLI2SCFGR_PLLI2SR_1;
  RCC->CIR = 0UL;
  SET_BIT(RCC->CIR, RCC_CIR_LSIRDYC | RCC_CIR_LSERDYC | RCC_CIR_HSIRDYC |
                        RCC_CIR_HSERDYC | RCC_CIR_PLLRDYC | RCC_CIR_PLLI2SRDYC | RCC_CIR_CSSC);

  /* 5. 在 16 MHz HSI 下将 Flash 等待周期降回 0 WS 并刷新 ART 缓存，还原复位默认态 */
  FLASH_FlushCaches();
  MODIFY_REG(FLASH->ACR, FLASH_ACR_LATENCY, FLASH_LATENCY_0);
  SystemCoreClock = HSI_VALUE;
}

/**
 * @brief  使用单段内联汇编原子切换 MSP、复位 CONTROL、开中断并跳转至 App Reset_Handler
 * @param[in] msp      App 初始主栈顶地址
 * @param[in] reset_fn App Thumb 模式复位入口地址
 * @note   M3 防坑：通过寄存器约束传入参数并在切 MSP 后立即 bx，绝不访问 C 栈帧局部变量
 */
static __attribute__((noreturn)) void BranchToAppAsm(uint32_t msp, uint32_t reset_fn)
{
  __asm volatile(
      "msr msp, %0\n"
      "mov r2, #0\n"
      "msr control, r2\n"
      "isb\n"
      "cpsie i\n"
      "bx %1\n"
      :
      : "r"(msp), "r"(reset_fn)
      : "r2", "memory");

  for (;;)
  {
  }
}

/**
 * @brief  干净反初始化 Bootloader 外设并跳转至 Slot A App（0x0802_0200）
 * @param[in] arm_trial_iwdg 非 0 时在跳转前启封 ~8 s IWDG 防试运行新包死机
 */
static void JumpToSlotA(uint8_t arm_trial_iwdg)
{
  uint32_t app_msp = *(const volatile uint32_t *)OTA_FLASH_SLOT_A_VTOR;
  uint32_t app_reset = *(const volatile uint32_t *)(OTA_FLASH_SLOT_A_VTOR + 4UL);

  if (OtaFormat_ValidateVectorTable(app_msp, app_reset) == 0U)
  {
    BootUart_Printf("[BOOT] FATAL: Invalid vector table (MSP=0x%08lX, PC=0x%08lX)\r\n",
                    (unsigned long)app_msp, (unsigned long)app_reset);
    return;
  }

  BootUart_Printf("[BOOT] Jumping to Slot A @ 0x%08lX (trial_wdt=%u)...\r\n",
                  (unsigned long)OTA_FLASH_SLOT_A_VTOR, (unsigned int)arm_trial_iwdg);

  /* 1. 先等待串口末字节发送完毕并反初始化 USART1（此时 SysTick 仍在运行，HAL_GetTick 有效） */
  BootUart_DeInit();

  /* 2. 若为试运行态，在关闭 SysTick 前启封 ~8 s 硬件 IWDG（IWDG 一旦启动不受复位外设影响） */
  if (arm_trial_iwdg != 0U)
  {
    ArmTrialIwdg();
  }

  /* 3. B1 防坑：手写时钟回切 HSI（绝不调用会清 RCC_CSR_RMVF 的 HAL_RCC_DeInit），再复位外设 */
  ResetClockToHsi();
  (void)HAL_DeInit();

  /* 4. 关全局中断、彻底停用 SysTick 并清除全部 NVIC 使能与挂起位 */
  __disable_irq();
  SysTick->CTRL = 0UL;
  SysTick->LOAD = 0UL;
  SysTick->VAL = 0UL;
  SCB->ICSR = SCB_ICSR_PENDSTCLR_Msk;

  for (uint32_t i = 0UL; i < 8UL; i++)
  {
    NVIC->ICER[i] = 0xFFFFFFFFUL;
    NVIC->ICPR[i] = 0xFFFFFFFFUL;
  }

  /* 5. 重定位中断向量表至 0x0802_0200（0x200 对齐），经无栈内联汇编切 MSP 并跳转 App */
  SCB->VTOR = OTA_FLASH_SLOT_A_VTOR;
  __DSB();
  __ISB();

  BranchToAppAsm(app_msp, app_reset);
}

/**
 * @brief  执行 Slot B -> Slot A 搬运安装、更新元数据为 TRIAL_BOOT 并跳转新固件
 * @param[in] meta        当前元数据记录（用于保留 last_source 与校验 target_sha256）
 * @param[in] check_sha   非 0 时额外比对 Slot B SHA-256 与 meta->target_sha256
 * @return BootErr_t      成功将直接跳转不返回；失败返回错误码并写回 last_err
 */
static BootErr_t InstallFromSlotBAndBoot(const OtaMetaRecord_t *meta, uint8_t check_sha)
{
  OtaImageHeader_t installed_hdr;
  OtaMetaRecord_t next_meta;
  uint8_t berr = (uint8_t)OTA_BERR_NONE;
  const uint8_t *exp_sha = ((check_sha != 0U) && (meta->target_size > 0UL))
                               ? meta->target_sha256
                               : NULL;

  BootUart_Printf("[BOOT] Installing firmware from Slot B -> Slot A...\r\n");

  if (BootFlash_InstallSlotBToSlotA(exp_sha, &installed_hdr, &berr) != BOOT_OK)
  {
    BootUart_Printf("[BOOT] ERROR: Install failed (err=%s)!\r\n", OtaMeta_ErrStr(berr));

    /* 若在擦除 Slot A 前即因 Slot B 校验失败而终止，且 Slot A 仍完好，则保全原有可运行固件 */
    memset(&next_meta, 0, sizeof(next_meta));
    next_meta.last_source = meta->last_source;
    next_meta.last_err = berr;

    if (((berr == (uint8_t)OTA_BERR_BAD_HDR) || (berr == (uint8_t)OTA_BERR_BAD_SHA)) &&
        (BootFlash_VerifySlot(OTA_FLASH_SLOT_A_ADDR, &installed_hdr, NULL) == BOOT_OK))
    {
      next_meta.state = (uint8_t)OTA_STATE_CONFIRMED;
      next_meta.target_size = installed_hdr.image_size;
      next_meta.fw_version_u32 =
          OTA_MAKE_VERSION(installed_hdr.fw_major, installed_hdr.fw_minor, installed_hdr.fw_patch);
      memcpy(next_meta.target_sha256, installed_hdr.image_sha256, OTA_SHA256_DIGEST_SIZE);
      (void)BootMeta_Append(&next_meta);
      BootUart_Printf("[BOOT] Slot A intact, falling back to existing App v%u.%u.%u.\r\n",
                      (unsigned int)installed_hdr.fw_major,
                      (unsigned int)installed_hdr.fw_minor,
                      (unsigned int)installed_hdr.fw_patch);
      JumpToSlotA(0U);
    }

    next_meta.state = (uint8_t)OTA_STATE_RECOVERY;
    (void)BootMeta_Append(&next_meta);
    return BOOT_ERR_IO;
  }

  /* 搬运并双校验通过：原子追加 TRIAL_BOOT 记录（首次试运行即计为第 1 次尝试） */
  memset(&next_meta, 0, sizeof(next_meta));
  next_meta.state = (uint8_t)OTA_STATE_TRIAL_BOOT;
  next_meta.boot_attempts = 1U;
  next_meta.last_source = meta->last_source;
  next_meta.last_err = (uint8_t)OTA_BERR_NONE;
  next_meta.target_size = installed_hdr.image_size;
  next_meta.fw_version_u32 =
      OTA_MAKE_VERSION(installed_hdr.fw_major, installed_hdr.fw_minor, installed_hdr.fw_patch);
  memcpy(next_meta.target_sha256, installed_hdr.image_sha256, OTA_SHA256_DIGEST_SIZE);

  /* M4 防坑：必须确认 TRIAL_BOOT 落盘成功才可跳转，否则 Flash 仍残留 PENDING_INSTALL 会反复擦写 Slot A */
  if (BootMeta_Append(&next_meta) != BOOT_OK)
  {
    BootUart_Printf("[BOOT] ERROR: Failed to persist TRIAL_BOOT meta, aborting boot!\r\n");
    return BOOT_ERR_IO;
  }

  BootUart_Printf("[BOOT] Install OK: v%u.%u.%u (%lu B). Starting trial boot (1/%u)...\r\n",
                  (unsigned int)installed_hdr.fw_major,
                  (unsigned int)installed_hdr.fw_minor,
                  (unsigned int)installed_hdr.fw_patch,
                  (unsigned long)installed_hdr.image_size,
                  (unsigned int)OTA_MAX_BOOT_ATTEMPTS);

  JumpToSlotA(1U);
  return BOOT_ERR_IO;
}

/**
 * @brief  打印交互式串口救砖菜单
 */
static void PrintMenu(void)
{
  BootUart_Printf("\r\n=== SmartEdge_F407 Bootloader Menu ===\r\n");
  BootUart_Printf(" [1] YMODEM-1K Flash (.ota -> Slot B -> Slot A)\r\n");
  BootUart_Printf(" [2] Show Slot A/B & Metadata Status\r\n");
  BootUart_Printf(" [3] Boot Slot A Now\r\n");
  BootUart_Printf(" [4] System Reboot\r\n");
  BootUart_Printf("Select (1-4): ");
}

/**
 * @brief  进入串口救砖与本地 YMODEM 刷机主循环（LED2 5 Hz 快闪提示）
 * @param[in] reason 进入救砖菜单的原因描述
 */
static void EnterRecoveryMenu(const char *reason)
{
  uint32_t last_led_tick = HAL_GetTick();

  BootUart_Printf("\r\n[BOOT] Entering Recovery Mode: %s\r\n",
                  (reason != NULL) ? reason : "REQUESTED");
  PrintBootDiag();
  PrintMenu();

  for (;;)
  {
    uint8_t key = 0U;

    if ((HAL_GetTick() - last_led_tick) >= BOOT_RECOVERY_LED_MS)
    {
      HAL_GPIO_TogglePin(BOOT_LED_PORT, BOOT_LED_PIN);
      last_led_tick = HAL_GetTick();
    }

    if (BootUart_RecvByte(&key, 50UL) != BOOT_OK)
    {
      continue;
    }

    if ((key == (uint8_t)'\r') || (key == (uint8_t)'\n'))
    {
      continue;
    }

    BootUart_Printf("%c\r\n", (char)key);

    if (key == (uint8_t)'1')
    {
      uint32_t rx_bytes = 0UL;
      char fname[64];
      BootErr_t ym_err;

      BootUart_Printf("[YMODEM] Waiting for .ota file (115200-8N1, YMODEM-1K)...\r\n");
      HAL_GPIO_WritePin(BOOT_LED_PORT, BOOT_LED_PIN, GPIO_PIN_SET);
      ym_err = BootYmodem_ReceiveToSlotB(&rx_bytes, fname, sizeof(fname));
      /* 清理对端可能连续发送的尾部 CAN 残渣字节，防止回到菜单后误触发 Invalid option */
      HAL_Delay(50UL);
      BootUart_FlushRx();

      if (ym_err == BOOT_OK)
      {
        OtaImageHeader_t hdr_b;
        uint8_t berr = (uint8_t)OTA_BERR_NONE;

        BootUart_Printf("\r\n[YMODEM] Received '%s' (%lu B). Verifying Slot B...\r\n",
                        fname, (unsigned long)rx_bytes);

        if (BootFlash_VerifySlot(OTA_FLASH_SLOT_B_ADDR, &hdr_b, &berr) == BOOT_OK)
        {
          OtaMetaRecord_t pending = {0};
          pending.state = (uint8_t)OTA_STATE_PENDING_INSTALL;
          pending.last_source = (uint8_t)OTA_SRC_YMODEM;
          pending.last_err = (uint8_t)OTA_BERR_NONE;
          pending.target_size = hdr_b.image_size;
          pending.fw_version_u32 =
              OTA_MAKE_VERSION(hdr_b.fw_major, hdr_b.fw_minor, hdr_b.fw_patch);
          memcpy(pending.target_sha256, hdr_b.image_sha256, OTA_SHA256_DIGEST_SIZE);

          /* 先持久化 PENDING_INSTALL 再搬运，保证即使搬运瞬间断电也能自动续装 */
          if (BootMeta_Append(&pending) == BOOT_OK)
          {
            (void)InstallFromSlotBAndBoot(&pending, 1U);
          }
          else
          {
            BootUart_Printf("[YMODEM] ERROR: Failed to write PENDING_INSTALL metadata!\r\n");
          }
        }
        else
        {
          BootUart_Printf("[YMODEM] ERROR: Slot B verify failed (%s)!\r\n", OtaMeta_ErrStr(berr));
        }
      }
      else
      {
        BootUart_Printf("\r\n[YMODEM] Transfer failed (err=%d).\r\n", (int)ym_err);
      }

      PrintMenu();
    }
    else if (key == (uint8_t)'2')
    {
      PrintBootDiag();
      PrintMenu();
    }
    else if (key == (uint8_t)'3')
    {
      OtaImageHeader_t hdr_a;
      uint8_t berr = (uint8_t)OTA_BERR_NONE;

      if (BootFlash_VerifySlot(OTA_FLASH_SLOT_A_ADDR, &hdr_a, &berr) == BOOT_OK)
      {
        OtaMetaRecord_t rec = {0};
        rec.state = (uint8_t)OTA_STATE_CONFIRMED;
        rec.last_source = (uint8_t)OTA_SRC_NONE;
        rec.target_size = hdr_a.image_size;
        rec.fw_version_u32 =
            OTA_MAKE_VERSION(hdr_a.fw_major, hdr_a.fw_minor, hdr_a.fw_patch);
        memcpy(rec.target_sha256, hdr_a.image_sha256, OTA_SHA256_DIGEST_SIZE);
        (void)BootMeta_Append(&rec);
        JumpToSlotA(0U);
      }
      else
      {
        BootUart_Printf("[BOOT] Slot A invalid (%s), cannot boot.\r\n", OtaMeta_ErrStr(berr));
      }
      PrintMenu();
    }
    else if (key == (uint8_t)'4')
    {
      BootUart_Printf("[BOOT] Rebooting...\r\n");
      BootUart_DeInit();
      NVIC_SystemReset();
    }
    else
    {
      BootUart_Printf("Invalid option.\r\n");
      PrintMenu();
    }
  }
}

/**
 * @brief  Bootloader 入口函数：执行 4 入口判定、搬运续装、Trial Boot 计数与跳转
 * @return int 永不返回
 */
int main(void)
{
  uint8_t force_key;
  uint8_t rtc_ota_req;
  OtaMetaRecord_t meta;
  OtaImageHeader_t hdr_a;
  uint8_t berr = (uint8_t)OTA_BERR_NONE;

  HAL_Init();
  SystemClock_Config();
  BootGpio_Init();
  (void)BootUart_Init();

  BootUart_Printf("\r\n[BOOT] SmartEdge_F407 Bootloader v%s (SYSCLK=%lu Hz, CSR=0x%08lX)\r\n",
                  BOOT_VERSION_STR, (unsigned long)HAL_RCC_GetSysClockFreq(),
                  (unsigned long)RCC->CSR);

  /* 优先级 1：上电按住板载 SW2 (PA0) >= 500 ms 无条件强进救砖菜单 */
  force_key = CheckForceKeyHold();
  rtc_ota_req = ConsumeRtcOtaRequest();
  (void)BootMeta_ReadLatest(&meta);

  if (force_key != 0U)
  {
    EnterRecoveryMenu("PA0 (SW2) held on boot");
  }

  /* 优先级 2：存在待安装镜像（含搬运中途断电续装）优先自动搬运 Slot B -> Slot A */
  if (meta.state == (uint8_t)OTA_STATE_PENDING_INSTALL)
  {
    (void)InstallFromSlotBAndBoot(&meta, 1U);
    EnterRecoveryMenu("Slot B install failed");
  }

  /* 优先级 3：App 通过 CLI 'ota enter' 或 Modbus 0x01F0 写入了 RTC_BKP_DR2 请求进救砖 */
  if (rtc_ota_req != 0U)
  {
    EnterRecoveryMenu("RTC_BKP_DR2 OTA_REQ_MAGIC");
  }

  /* 优先级 4：试运行态计数检查（连续 3 次未自确认 -> 拦截坏固件并停在 YMODEM 救砖菜单） */
  if (meta.state == (uint8_t)OTA_STATE_TRIAL_BOOT)
  {
    if (meta.boot_attempts >= OTA_MAX_BOOT_ATTEMPTS)
    {
      OtaMetaRecord_t rec = meta;
      rec.state = (uint8_t)OTA_STATE_RECOVERY;
      rec.last_err = (uint8_t)OTA_BERR_TRIAL_EXCEEDED;
      (void)BootMeta_Append(&rec);
      EnterRecoveryMenu("Trial boot failed 3 times (anti-brick)");
    }

    if (BootFlash_VerifySlot(OTA_FLASH_SLOT_A_ADDR, &hdr_a, &berr) == BOOT_OK)
    {
      OtaMetaRecord_t rec = meta;
      rec.boot_attempts++;
      /* M4 防坑：递增尝试计数写盘失败时严禁盲跳，防止坏固件绕过 3 次上限进入无限重启循环 */
      if (BootMeta_Append(&rec) != BOOT_OK)
      {
        EnterRecoveryMenu("Failed to persist trial boot attempt count");
      }
      BootUart_Printf("[BOOT] Trial boot attempt %u/%u for v%u.%u.%u...\r\n",
                      (unsigned int)rec.boot_attempts,
                      (unsigned int)OTA_MAX_BOOT_ATTEMPTS,
                      (unsigned int)hdr_a.fw_major,
                      (unsigned int)hdr_a.fw_minor,
                      (unsigned int)hdr_a.fw_patch);
      JumpToSlotA(1U);
    }
    EnterRecoveryMenu("Slot A verify failed during trial");
  }

  /* 优先级 5：上次已被标记为 RECOVERY 态则直接停在救砖菜单 */
  if (meta.state == (uint8_t)OTA_STATE_RECOVERY)
  {
    EnterRecoveryMenu("Previous state is RECOVERY");
  }

  /* 正常启动（IDLE / CONFIRMED / 空片）：校验 Slot A 镜像头 + 向量表 + CRC32 + SHA-256 */
  if (BootFlash_VerifySlot(OTA_FLASH_SLOT_A_ADDR, &hdr_a, &berr) == BOOT_OK)
  {
    BootUart_Printf("[BOOT] Slot A OK: v%u.%u.%u (%lu B, %s)\r\n",
                    (unsigned int)hdr_a.fw_major,
                    (unsigned int)hdr_a.fw_minor,
                    (unsigned int)hdr_a.fw_patch,
                    (unsigned long)hdr_a.image_size,
                    OtaMeta_StateStr(meta.state));
    JumpToSlotA(0U);
  }

  BootUart_Printf("[BOOT] Slot A check failed (%s).\r\n", OtaMeta_ErrStr(berr));
  EnterRecoveryMenu("No valid App in Slot A");
  return 0;
}
