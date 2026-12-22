# ESP32-C5 RF Probe 一键 USB 安装与设置向导 — 交付说明

已按批准的实施计划完成桌面图形化安装向导、单文件合并固件打包增强、单元测试与独立 Windows `.exe` 构建。

## 实际完成的修改

| 文件 | 说明 |
|---|---|
| [tools/package_release.py](file:///d:/Projects/ESP32-C5-RF-Probe/tools/package_release.py) | 在原有 `rf-probe-c5-<version>.zip` 打包流程外，新增 `build_merged_bin()`，自动调用 `esptool merge-bin` 产出单文件全新合并固件 `rf-probe-c5-<version>-merged.bin`（DIO / 80 MHz / 16 MB）。 |
| [tools/flasher_core.py](file:///d:/Projects/ESP32-C5-RF-Probe/tools/flasher_core.py) | UI 解耦的核心逻辑：USB 串口智能排序（置顶 ESP32-C5 原生 USB Serial/JTAG）、三类固件识别与校验（合并 `.bin`、发布包 `.zip` 含 SHA-256、`rf_probe.bin` 同目录引导探测）、`esptool` 芯片探测（强制 ESP32-C5 + 16 MB）、烧录进度与取消、USB OTA 升级、敏感信息脱敏、本地模板存取、以及完整 RP1 USB 初始化配置引擎（校时、`settings.json` 恢复、预设与工作模式、`validate`/`patch`、`ap.bootstrap`、`tls.install`、`format`、重启重连与密钥回读）。 |
| [tools/flasher.py](file:///d:/Projects/ESP32-C5-RF-Probe/tools/flasher.py) | 现代中文 `ttk` 桌面 GUI（Windows 高 DPI 适配、后台线程异步执行），内置 `--esptool-worker` 冻结调度入口。提供 5 个自定义选项卡（基础与启动、工作模式与无线采集、网络/Wi-Fi 与安全、离线存储与压缩、高级与批量部署），支持从已连设备回读配置、模板保存/加载、一键复制 32 位管理密钥、一键打开内置离线 Web 管理台。 |
| [tools/build_flasher_exe.py](file:///d:/Projects/ESP32-C5-RF-Probe/tools/build_flasher_exe.py) | PyInstaller 单文件 `.exe` 构建脚本，自动打包 `esptool` stub flasher 数据与 `components/probe/index.html`。 |
| [tools/start_flasher.bat](file:///d:/Projects/ESP32-C5-RF-Probe/tools/start_flasher.bat) | Windows 双击源码启动脚本（带依赖检查提示）。 |
| [tests/check_flasher.py](file:///d:/Projects/ESP32-C5-RF-Probe/tests/check_flasher.py) | 9 项主机端单元测试（固件识别/篡改拦截、芯片探测解析、进度解析、参数校验与补丁组装、模板脱敏、Mock RP1 初始化与日志脱敏、`build_merged_bin` 集成测试）。 |
| [.gitignore](file:///d:/Projects/ESP32-C5-RF-Probe/.gitignore) / [README.md](file:///d:/Projects/ESP32-C5-RF-Probe/README.md) | 忽略 `/dist/` 和 `*.spec`；在 README 快速开始中补充图形化安装工具与合并固件说明。 |

## 打包产物（Windows 免 Python `.exe`）

- **路径**：`d:\Projects\ESP32-C5-RF-Probe\dist\RF-Probe-Flasher.exe`
- **大小**：38,949,446 字节（37.15 MiB）
- **SHA-256**：`c4e3af91e137699a6d6aa7370be67f6f1a5b0c6273601d72d76e16207600a0a7`

## 实际执行的验证与结果

| 验证项 | 结果 |
|---|---|
| `python tests/check_flasher.py` | **通过**（9/9 测试通过，含真实 `esptool v5.7.0 merge-bin` 生成与回读校验） |
| `tools/flasher.py` GUI 实例化冒烟测试 | **通过**（`GUI OK, default sync_time: True`） |
| `python tools/build_flasher_exe.py` | **通过**（成功产出 `dist/RF-Probe-Flasher.exe`） |
| `dist\RF-Probe-Flasher.exe --esptool-worker version` | **通过**（返回码 0，输出 `esptool v5.7.0`，无 stderr 报错） |
| 真实 ESP32-C5 硬件端到端烧录与初始化 | **尚未验证**（需连接实机验证） |

## 后续实机验证建议

1. 双击运行 `dist/RF-Probe-Flasher.exe`，确认高 DPI 显示与 COM 端口自动识别（带 `★` 置顶 ESP32-C5）。
2. 选择单文件合并 `.bin` 或正式发布包 `.zip`，按需配置向导选项卡，点击「开始一键安装与设置」，观察芯片校验 → 烧录进度 → 自动重启握手 → 配置应用 → 密钥回读是否一次成功。
3. 使用「保存模板 / 加载模板」体验批量装机，连上热点访问 `http://192.168.4.1` 确认自定义参数与时间同步生效。
