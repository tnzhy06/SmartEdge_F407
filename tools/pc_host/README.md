# SmartEdge_F407 PC 上位机控制台 (v1.1.0)

基于 **Python + PySide6 (Qt6) + pyqtgraph + pyserial** 开发的 SmartEdge_F407 专属桌面监控、协议验收与双槽 OTA 升级上位机，直接对接下位机以太网 Modbus TCP（`:502`）、以太网 OTA 二进制服务（`:5020`）、USART1 调试串口 CLI / Bootloader YMODEM-1K（`115200-8N1`）与 M5 TF 卡 CSV 日志接口。

## 核心功能

1. **运行总览与远程控制（Tab 1）**：实时展示温湿度、状态徽章（传感器 / 安全降级 / SNTP / TF）、风扇目标/反馈转速、5 项故障位、Uptime、RTC 时间（自动换算设备 UTC+8 本地时间戳并与 PC 对比）与上次复位原因；支持远程切换自动/手动模式、手动启停与调速、`0x10` 原子双写温控阈值（避免 DR-07 死区误拦截）与背光调节。
2. **实时曲线与 CSV 录制/回放（Tab 2）**：基于 `pyqtgraph` 的温湿度（带 `T_start`/`T_stop` 参考线）与目标/实测转速联动双图；支持实时录制标准 SRS §4.6 CSV，以及导入 M5 TF 卡 `/logs/YYYYMMDD.csv` 离线回放。
3. **协议监视与一键自检台（Tab 3）**：实时寄存器原始表、每帧 TX/RX Hex 报文与耗时监视、手动单步发包调试，以及 **10 项非破坏性 Modbus TCP 自动化验收套件**（兼容单工程与 OTA 双槽固件，验证 `0x01F0` 读状态与非魔数拦截且不误触发重启，执行完毕自动恢复设备原参数）。
4. **串口 CLI 与故障演示台（Tab 4）**：按需打开/释放 COM 口（不与外部串口助手抢端口），提供三类 CAN 故障注入、`sntp sync` / `bus` / `net` / `status` 快捷按钮、带二次确认的高危命令与完整串口终端。
5. **OTA 固件升级工作台（Tab 5）**：
   - `.ota` 固件包离线完整性校验（512 B 镜像头、15 项 Cortex-M4 核心向量表、CRC32、SHA-256 与槽位余量展示）；
   - 目标设备 `:5020` 实时状态查询（运行版本、构建模式、元数据状态/序号/试启次数、0x01F0 状态字）；
   - **以太网 TCP `:5020` 一键远程升级**（支持自动重启安装、15 s 试运行自动确认轮询、进度/速率与取消）；
   - **Bootloader 切入与串口 YMODEM-1K 救砖**（支持带二次确认的 Modbus `0x01F0 = 0xA55A` 与 TCP `:5020` 切入；刷机期间自动暂停 Tab 4 串口监视释放 COM 口并在结束后自动恢复）。
6. **内置本地模拟设备（Mock）**：顶部连接栏一键切换“真机 TCP / 本地模拟”，1:1 复刻固件寄存器校验、自动滞回、CAN2 转速斜坡与本地仿真 OTA `:5020` 服务端，无硬件也能端到端演练全套升级流程。

## 快速开始

```powershell
cd d:\SmartEdge_F407\tools\pc_host

# 1. 创建独立虚拟环境并同步依赖（含 pytest 与 pyinstaller）
uv sync --dev

# 2. 启动 PC 上位机
uv run smartedge-host
```

## 运行自动化测试

```powershell
cd d:\SmartEdge_F407\tools\pc_host
$env:QT_QPA_PLATFORM = "offscreen"
uv run pytest -v
```

## 按需打包单文件 `.exe`

```powershell
cd d:\SmartEdge_F407\tools\pc_host
powershell -ExecutionPolicy Bypass -File .\build_exe.ps1
```

打包输出位于 `tools/pc_host/dist/SmartEdge_Host.exe`（已纳入 `.gitignore`，不会污染 Git 仓库）。
