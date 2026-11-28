# SmartEdge_F407 PC 上位机控制台

基于 **Python + PySide6 (Qt6) + pyqtgraph + pyserial** 开发的 SmartEdge_F407 专属桌面监控与联调上位机，**零侵入下位机固件**，直接复用现有以太网 Modbus TCP（`:502`）、USART1 调试串口 CLI（`115200-8N1`）与 M5 TF 卡 CSV 日志接口。

## 核心功能

1. **运行总览与远程控制（Tab 1）**：实时展示温湿度、状态徽章（传感器 / 安全降级 / SNTP / TF）、风扇目标/反馈转速、5 项故障位、Uptime、RTC 时间（自动换算设备 UTC+8 本地时间戳并与 PC 对比）与上次复位原因；支持远程切换自动/手动模式、手动启停与调速、`0x10` 原子双写温控阈值（避免 DR-07 死区误拦截）与背光调节。
2. **实时曲线与 CSV 录制/回放（Tab 2）**：基于 `pyqtgraph` 的温湿度（带 `T_start`/`T_stop` 参考线）与目标/实测转速联动双图；支持实时录制标准 SRS §4.6 CSV，以及导入 M5 TF 卡 `/logs/YYYYMMDD.csv` 离线回放。
3. **协议监视与一键自检台（Tab 3）**：实时寄存器原始表、每帧 TX/RX Hex 报文与耗时监视、手动单步发包调试，以及 **10 项非破坏性 M4 Modbus TCP 自动化验收套件**（执行完毕自动恢复设备原参数）。
4. **串口 CLI 与故障演示台（Tab 4）**：按需打开/释放 COM 口（不与外部串口助手抢端口），提供三类 CAN 故障注入、`sntp sync` / `bus` / `net` / `status` 快捷按钮、带二次确认的高危命令与完整串口终端。
5. **内置本地模拟设备（Mock）**：顶部连接栏一键切换“真机 TCP / 本地模拟”，1:1 复刻固件寄存器校验、自动滞回与 CAN2 转速斜坡，无硬件也能体验全部功能与故障告警。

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
