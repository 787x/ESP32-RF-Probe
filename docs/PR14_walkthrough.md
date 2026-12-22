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
| [tests/check_flasher.py](file:///d:/Projects/ESP32-C5-RF-Probe/tests/check_flasher.py) | 16 项主机端单元测试（固件识别/篡改拦截、芯片探测解析、进度解析、参数校验与补丁组装、模板脱敏、Mock RP1 初始化与日志脱敏、`build_merged_bin` 集成测试）。 |
| [.gitignore](file:///d:/Projects/ESP32-C5-RF-Probe/.gitignore) / [README.md](file:///d:/Projects/ESP32-C5-RF-Probe/README.md) | 忽略 `/dist/` 和 `*.spec`；在 README 快速开始中补充图形化安装工具与合并固件说明。 |

## 打包产物（Windows 免 Python `.exe`）

- **路径**：`d:\Projects\ESP32-C5-RF-Probe\dist\RF-Probe-Flasher.exe`
- **大小**：39,005,388 字节
- **SHA-256**：`505b5560005be529c372b33984fb036c5731c4fa8511768b5907e58edd5889f6`

## 实际执行的验证与结果

| 验证项 | 结果 |
|---|---|
| `python tests/check_flasher.py` | **通过**（24/24 测试通过，含真实 `esptool v5.7.0 merge-bin` 生成与回读校验） |
| `tools/flasher.py` GUI 实例化冒烟测试 | **通过**（`GUI OK, default sync_time: True`） |
| `python tools/build_flasher_exe.py` | **通过**（成功产出 `dist/RF-Probe-Flasher.exe`） |
| `dist\RF-Probe-Flasher.exe --esptool-worker version` | **通过**（返回码 0，输出 `esptool v5.7.0`，无 stderr 报错） |
| 真实 ESP32-C5 硬件端到端烧录与初始化 | 通过，范围见下文 |

## PR14 修复后验证

使用 ESP-IDF v5.5.4 重新构建 build-p5release，运行 python tools/package_release.py build-p5release。正式应用 2255072 字节。COM6 实测为 ESP32-C5HR8 v1.2、16 MB Flash、8 MB PSRAM。测试期间暂停采集，启动后自动恢复。

- 原引导程序下第一次 USB OTA 切槽后返回 otaState=0xffffffff、verified=0。向导拒绝确认。读取分区表与正式构建一致，引导程序不同。状态未定义时应检查引导程序回滚支持。
- 使用合并镜像更新引导程序、分区表、OTA 数据与应用。向导按区间写入，跳过 NVS。直接用其他工具从零地址连续写入整个合并文件仍会覆盖 NVS。
- 正式引导程序下，ZIP 经 USB OTA 从 ota_0 切换到 ota_1，verified=1、otaPhase=4。校时和管理密钥回读成功。实测 ota_1 上固定地址直刷被拒绝。
- 最终使用 Python 核心调用新 EXE 的 esptool worker 再次实刷合并镜像，四段写入校验通过。配置导出文本和管理密钥与本次刷写前一致。最终 ota_0、verified=1、phase=3，历史高水位从测试开始的 75569 增至 77059，未逐条比较历史内容。
- 主机回归覆盖默认模板附加密码、取消后阻止格式化、文件变化、摘要缺失、端口变化、重启错误和存储模式等。未在实机清除 NVS、格式化历史或强制回滚。GUI 完成实例化测试，未逐按钮测试。

## 第二轮修复与验证

- 向导开启 SSID 或设备名脱敏时写入 0，回读时反向映射。旧模板的开关沿用界面含义。旧版本从设备回读的模板可能记录了相反的开关，批量部署前请重新回读。
- 从设备生成的模板保留网络策略、Wi-Fi 管理开关和开窗时长。旧模板缺失的网络参数需要重新回读。选择关闭 Wi-Fi 时同步关闭 Wi-Fi 管理。
- 勾选校时后，重启重连时再次校时并检查 trusted。恢复配置包时每次提交前检查取消请求，已提交的对象保留。
- 本轮通过 20 项主机测试、Tk 模板加载与重置检查、Windows 单文件构建和 worker 版本检查。上节的实机结果属于前一版，本轮未重新烧录硬件。

## 第三轮修复与验证

- 读取 ESP32-C5 应用和引导镜像时检查分段、校验和、附加 SHA-256 和长度。仅支持带摘要的本项目构建格式。摘要用于检测损坏，不能认证发布者。
- 设备回读生成的模板会记录预设相关字段的原值。切换预设时保留手动修改，旧模板缺少原值信息，建议重新回读。USB 静默模式关闭 Wi-Fi 联网、BLE 管理广播和 BLE 摘要。高级补丁仍有最高优先级。
- 串口切换、刷新或开始新操作时清除上一台设备的密钥和结果。遵循 patch 的 restart 标志并检查最终 pendingRestart。
- 通过 24 项主机测试、现有 build-p5release 三种正式产物识别、Windows 单文件构建和 worker 版本检查。未重新烧录硬件或测量空口发射。

## 第四轮修复与验证

- 向导与分区检查工具共用正式布局。向导按本项目构建格式校验分区表、MD5、填充和 8 KiB 全 FF 的 OTA 初始数据。
- 手动选择的网络模式优先于场景预设。回读模板保留 BLE 管理、摘要和主动上报开关，旧模板需重新回读才能补齐。
- 烧录或配置重启后，向导同步选择重新枚举的串口。找不到对应端口时清空选择。
- 25 项主机测试通过。使用 build-p5release 三种产物验证识别，并确认修改合并镜像中的 OTA_0 偏移、分区摘要或 OTA 初始化数据均被拒绝。已重建 Windows EXE 并验证 worker。串口变化使用模拟设备验证，本轮未实刷。

## 第五轮修复与验证

- 回读启用主动上报的设备时，模板同时保存主目标地址、端口和主题。旧模板缺少目标时，请重新回读，或在附加配置补齐 target.url、target.port 和 MQTT 所需的 target.topic。也可设置 reporting.push=0 关闭主动上报。
- 烧录成功后立即更新串口选择。模拟 COM6 重新枚举为 COM9 后初始化失败，重试仍使用 COM9。
- 27 项主机测试通过。已重建 Windows EXE，worker 返回 esptool v5.7.0。本轮未实刷或向真实服务器发送数据。
