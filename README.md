# SmartEdge_F407

基于 **立创·梁山派·天空星 `STM32F407VGT6` + `FreeRTOS`（CMSIS-RTOS v2）** 的工业边缘采集网关与本地触控终端，以“工业机柜环境监测与智能通风”为核心演示场景。

## 核心功能特性

- **温湿度现场采集（RS-485 / Modbus RTU 主站）**：通过 `USART2 + DMA + MAX3485E` 周期读取 `KTH2-R` 变送器温湿度（支持负温度补码解析），具备断线告警与自动恢复能力。
- **自动滞回与手动通风控制**：自动模式下默认 `30.0 °C` 启动、`27.0 °C` 停止并支持温差线性调速（`1200–3000 RPM`），传感器失效时自动切入 `1500 RPM` 安全降级通风；手动模式支持启停与 `800–3000 RPM` 转速调节。
- **双路物理 CAN 总线闭环**：片内 `CAN1`（控制主站）与 `CAN2`（模拟风扇节点）分别通过两块外部 `SN65HVD230` 收发器接入同一物理总线，实时识别并区分**风扇堵转、命令超时、节点失联**三类故障。
- **本地触控交互（LVGL v9）**：2.8 英寸横屏 `320×240`（`ST7789 + XPT2046`，`SPI2 DMA` 异步刷屏），提供 `Overview` / `Trend` / `Diag` 纯英文三页面界面及 4 点触摸校准。
- **以太网上位机接入与校时（LwIP）**：基于 `LAN8720 RMII` 提供 `Modbus TCP`（端口 `502`）多连接遥测与远程控制服务，并支持联网 `SNTP` 自动校时与硬件 `RTC` 备用电池断电走时。
- **黑匣子日志、看门狗自恢复与低功耗预留**：板载 `SDIO` TF 卡按日期记录 `CSV` 运行日志；独立看门狗（`IWDG ~4 s`）监控 5 个核心任务心跳并结合 `RTC_BKP_DR3` 与 `RCC->CSR` 精准追溯复位与卡死原因；预留 `app_pm` 低功耗外设挂起/恢复与唤醒接口桩。
- **工业级双槽 IAP/OTA 固件升级系统（三通道防变砖）**：独立裸机 `Bootloader`（`19.6 KiB`，`Sector 0–2`）+ Append-Only 元数据（`Sector 3` 256 槽 / `Sector 4` 回卷备份槽 0）+ `384 KB` 双槽（Slot A `VTOR=0x08020200` / Slot B 下载缓存槽）+ `Sector 11` 配置隔离；支持 **以太网 TCP `:5020` 远程升级**、**TF 卡 `0:/ota/app.bin` 离线升级（归档为 `app.bak`）** 与 **USART1 `115200` YMODEM-1K 串口救砖**，内置 `512 B` 镜像头 + 向量表 + CRC32/SHA-256 校验、试运行 `8 s` IWDG 兜底、`15 s` 稳定自动确认与连续 3 次未确认拦截进入 `RECOVERY` 救砖菜单防变砖。

## 项目文档导航

- [软件需求规格说明书（SRS）](./docs/SmartEdge_F407_软件需求规格说明书_SRS.md)
- [硬件资源分配表（HW）](./docs/SmartEdge_F407_硬件资源分配表.md)
- [软件架构设计文档（SAD）](./docs/SmartEdge_F407_软件架构设计文档_SAD.md)
- [软件详细设计文档（SDD）](./docs/SmartEdge_F407_软件详细设计文档_SDD.md)
- [AI 辅助开发规范与工程约束（AGENTS.md）](./AGENTS.md)
- [PC 上位机控制台说明（tools/pc_host/README.md）](./tools/pc_host/README.md)

## 固件构建与 OTA 打包速查

- **四套 CMake 预设（保留单工程调试与双槽 OTA 并行）**：
  - 单工程直烧：`cmake --preset Debug && cmake --build --preset Debug`（或 `Release`）
  - 双槽 OTA App：`cmake --preset OTA-Release && cmake --build --preset OTA-Release`（或 `OTA-Debug`）
  - 裸机 Bootloader：`cmake -S Bootloader -B Bootloader/build/Release -DCMAKE_TOOLCHAIN_FILE=cmake/gcc-arm-none-eabi.cmake -DCMAKE_BUILD_TYPE=Release && cmake --build Bootloader/build/Release`
- **打包与合并工厂镜像**：
  - 打包 `.ota`：`python tools/ota_pack.py pack build/OTA-Release/SmartEdge_F407.bin --version 1.1.0 -o build/OTA-Release/SmartEdge_F407_app_v1.1.0.ota`
  - 合并工厂全量包（ST-Link 首次烧录 `0x0800_0000`）：`python tools/ota_pack.py merge Bootloader/build/Release/SmartEdge_F407_Boot.bin build/OTA-Release/SmartEdge_F407_app_v1.1.0.ota -o build/OTA-Release/SmartEdge_F407_factory.bin`
  - 命令行以太网推送：`python tools/ota_push.py --host 192.168.31.100 build/OTA-Release/SmartEdge_F407_app_v1.1.0.ota`

## 开发路线（M1–M5 & O1–O5）

- [x] **M1**：STM32CubeMX 原生 CMake 工程骨架、`USART1` CLI 与复位原因检测
- [x] **M2**：`ST7789` + `XPT2046` + `LVGL v9` 纯英文三页面、4 点触摸校准与 `Sector 11` 掉电配置持久化
- [x] **M3**：`RS-485`（`KTH2-R`）采集 + 双路物理 `CAN` 闭环控制与三类故障注入
- [x] **M4**：`LAN8720` 以太网（热插拔/静态与 DHCP）、`Modbus TCP` 服务与 `SNTP` / `RTC` 掉电走时校时
- [x] **M5**：板载 `TF` 卡按日 `CSV` 日志、`IWDG` 监督、扩展预留接口与全量 `AT-01`~`AT-10` 验收
- [x] **O1**：`Common/` 契约层（512 B 头 / SHA-256 / CRC32 / Append-Only 元数据）与独立裸机 `Bootloader/`（`19.6 KiB` + YMODEM-1K + 3 次未确认进 `RECOVERY` 防变砖）
- [x] **O2**：双槽 Slot A 重定位预设（`OTA-Debug`/`OTA-Release`）、`tools/ota_pack.py`、`bsp_flash` 白名单、`app_ota` 状态机、15 s 自动确认与 `0x01F0` / CLI `ota`
- [x] **O3**：以太网 TCP `:5020` 二进制 OTA 服务（`app_ota_net` 零新增任务挂载 `NetTask`）与 `tools/ota_push.py` 命令行推送器
- [x] **O4**：TF 卡 `0:/ota/app.bin -> 0:/ota/app.bak` 离线升级（`app_ota_sd` 零自锁挂载 `LogTask`）与 CLI `ota sd [force]`
- [x] **O5**：PC 上位机 `tools/pc_host/` v1.1.0（新增 Tab 5 OTA 固件升级与 YMODEM-1K 救砖、16 项 `pytest` 与文档基线全量同步）

> 说明：第三方芯片数据手册与硬件模块原厂资料未随仓库上传（已在 `.gitignore` 中忽略 `docs/*/`）。
