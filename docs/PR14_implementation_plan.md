# ESP32-C5 一键 USB 固件安装与初始化向导软件实施计划（v2）

## Goal Description

构建一款开箱即用、可打包为独立 Windows `.exe`（无需目标电脑安装 Python/ESP-IDF）的桌面图形软件 **RF Probe Flasher**，同时保留源码直跑与 `.bat` 启动方式。

用户只需：**连接 USB → 选择固件文件（单文件合并 `.bin`、发布包 `.zip` 或 `rf_probe.bin`）→ 按需自定义或套用模板设置 → 点击一键安装**，即可自动完成芯片安全校验、固件烧录、自动重启握手与全套必要初始化配置；也支持对已装机设备免重刷直接批量下发配置、从现有设备回读配置保存为模板。

同时增强 [package_release.py](file:///d:/Projects/ESP32-C5-RF-Probe/tools/package_release.py)，直接产出单文件全新合并固件（`rf-probe-c5-<version>-merged.bin`），真正实现“全新 ESP32-C5 只需选一个 `.bin` 文件”。

## User Review Required

> [!IMPORTANT]
> **独立 `.exe` 打包与依赖说明**
> - 本计划将通过 `pip install pyinstaller` 安装打包工具（仅用于开发环境构建 `.exe`，不影响固件与仓库核心代码），新增 [tools/build_flasher_exe.py](file:///d:/Projects/ESP32-C5-RF-Probe/tools/build_flasher_exe.py) 一键产出免 Python 的单文件可执行程序 `dist/RF-Probe-Flasher.exe`。
> - **关键冻结兼容设计**：在 PyInstaller 冻结后的 `.exe` 中，`sys.executable` 指向 `.exe` 自身而非 `python.exe`。因此我们在 `flasher.py` 入口内置隐藏子命令 `--esptool-worker`（直接分发到 `esptool.main()`），并通过 `--collect-data esptool` 完整打包 ESP32-C5 stub flasher 数据，确保 `.exe` 中调用烧录与进度/中止控制与脚本模式完全一致。
> - **隐私与安全边界**：遵循 `AGENTS.md`，Wi-Fi 密码、32 位管理密钥与 TLS 私钥**绝不写入普通日志或默认导出的脱敏模板**；界面密码框采用掩码输入，安装完成后提供受控的「一键复制管理密钥」按钮。

---

## Proposed Changes

```mermaid
flowchart LR
    U["用户：连接 USB + 选择固件 + 选择/自定义向导配置"] --> CORE["flasher_core.py\n固件识别 / SHA256校验 / 芯片探测"]
    CORE -->|"全新合并 bin / zip / 同目录补齐"| ESP["esptool worker (ESP32-C5, DIO 80MHz, 16MB)"]
    CORE -->|"仅更新应用 (可选)"| OTA["RP1 USB OTA 或 0x20000 烧录"]
    ESP --> WAIT["自动等待重启与 Windows COM 口重枚举"]
    WAIT --> RP1["tools/probe.py + probe_settings.py (RP1 USB)"]
    RP1 -->|"time / restore / preset / validate / patch / ap.bootstrap / tls.install / format / reboot"| DONE["回读 status 与管理密钥\n展示连接信息 / 打开 Web UI"]
```

---

### 1. 发布打包增强（产出单文件合并 `.bin`）

#### [MODIFY] [package_release.py](file:///d:/Projects/ESP32-C5-RF-Probe/tools/package_release.py)
- 保留现有 `rf-probe-c5-<version>.zip` 全部校验和产物结构不变。
- 新增调用 `esptool --chip esp32c5 merge-bin` 生成单文件全新合并固件 `build/rf-probe-c5-<version>-merged.bin`（合并 `0x2000` bootloader、`0x8000` partition-table、`0x1d000` ota_data_initial、`0x20000` rf_probe.bin，参数 `--flash-mode dio --flash-freq 80m --flash-size 16MB`），并打印文件大小与 SHA-256。

---

### 2. 核心烧录与全功能配置引擎（可独立单测）

#### [NEW] [flasher_core.py](file:///d:/Projects/ESP32-C5-RF-Probe/tools/flasher_core.py)
1. **USB 串口智能识别 (`list_usb_ports`)**：
   - 枚举本机串口，优先识别并置顶 **Espressif 原生 USB Serial/JTAG（VID `0x303A` / PID `0x1001`）** 与常见 USB-UART 桥接芯片。
2. **固件自动识别与完整性校验 (`inspect_firmware`)**：
   - **合并全量固件 (`merged_bin`)**：校验长度 `> 0x20000`、偏移 `0x2000` (`0xE9`)、偏移 `0x8000` (`0xAA 0x50`)、偏移 `0x20000` (`0xE9`) 及应用头项目名 `rf_probe` 与版本号；烧录偏移 `0x0`。
   - **正式发布包 (`release_zip`)**：校验 `flash_args`、`SHA256SUMS` 全部哈希与 4 个镜像文件。
   - **单应用镜像 (`app_bin`)**：校验 `0x0` (`0xE9`) 与应用头；自动探测同目录是否具备 `bootloader/bootloader.bin`、`partition_table/partition-table.bin`、`ota_data_initial.bin`：
     - 具备时支持「全新安装（自动补齐引导与分区表）」或「仅更新应用」；
     - 不具备时明确提示仅可用于已有系统的升级（避免把单应用误刷到全新空白芯片）。
3. **芯片安全探测与烧录 (`probe_chip`, `flash_firmware`)**：
   - 统一通过 `esptool_cmd()` 构造命令（冻结 `.exe` 时走 `[sys.executable, "--esptool-worker", ...]`，源码运行时走 `[sys.executable, "-m", "esptool", ...]`）。
   - 烧录前调用 `flash-id` 强制验证芯片为 **ESP32-C5** 且 Flash 容量为 **16 MB**，不符即拦截报错。
   - 支持可选「清除旧 NVS 配置（`erase-region 0x9000 0x14000`）」（默认关闭，防误删）。
   - 支持实时进度百分比回调与运行中安全取消（终止子进程）。
   - 「仅更新应用」支持走 `esptool write-flash 0x20000` 或复用 [tools/probe.py](file:///d:/Projects/ESP32-C5-RF-Probe/tools/probe.py) 的 USB OTA。
4. **全功能可自定义初始化配置 (`SetupProfile`, `build_patch_map`, `provision_device`)**：
   - 全部通过统一 RP1 USB 协议下发（绝不另造配置协议），按安全顺序执行：
     1. **自动等待重启并握手**：轮询串口重连（最长 20s），读取 `status`、`cap`、`config`。
     2. **可选导入 `settings.json` 配置包**：若用户指定了已有设备导出的配置包，复用 [tools/probe_settings.py](file:///d:/Projects/ESP32-C5-RF-Probe/tools/probe_settings.py) 的 `restore()` 逐对象恢复主配置、任务、上报目标与 Beacon 实验列表。
     3. **自动同步本机 UTC 时间**（`time` RPC，默认勾选）。
     4. **组合预设与自定义补丁**：
        - 若选择了场景模式（热点交互 / 静默采集 USB / 静默采集定时开窗）或无线采集预设（0–5）/ 存储预设（6–11），先从设备 `preset` 拉取基准键值，再按用户自定义字段精确覆盖，保证与固件和 Web UI 100% 一致。
        - 合并用户「自定义 `key=value` 附加补丁」，统一经过 `validate` 预校验后调用 `patch` 原子提交。
     5. **网页免密直连策略**（`ap.bootstrap`，0/1/2）。
     6. **可选 TLS 证书安装**（选择 `cert.pem` + `key.pem` 后调用 `tls.install`）。
     7. **可选格式化历史分区**（仅当用户显式勾选时，调用 `format` 传入 `confirm="ERASE HISTORY"`）。
     8. **按需自动重启与终态回读**：若修改了 `system.*`、`net.*` 或 TLS 证书，自动执行 `reboot` 并等待再次握手，回读最终 `status` 与 32 位管理 `key`。
   - **本地安装模板读写 (`save_template`, `load_template`)**：支持将向导中的全部自定义选项保存为本地 `.json` 模板（默认不保存明文密码，除非用户显式确认），方便多台新设备一键批量装机；并支持 `read_device_into_profile()` 从已连接的设备直接回读当前非敏感配置填充到向导。

---

### 3. 桌面图形界面（三步式 + 多选项卡自定义向导）与 `.exe` 打包

#### [NEW] [flasher.py](file:///d:/Projects/ESP32-C5-RF-Probe/tools/flasher.py)
现代简洁的中文桌面界面（Windows DPI 适配，后台线程执行全部串口/烧录操作，内置 `--esptool-worker` 入口）：

- **顶部栏 · 快捷模板与设备连接**：
  - USB 串口下拉框（自动选中 ESP32-C5 原生口）+「刷新」+「检测芯片」+「从设备读取设置」。
  - 模板工具栏：「加载配置模板」「保存当前模板」「恢复向导默认」。
- **第 1 区 · 固件选择与烧录模式**：
  - 「选择固件 (.bin / .zip)」按钮 + 自动识别摘要（固件类型、版本号、大小、SHA-256/校验状态）。
  - 安装模式单选：「全新安装（整套引导+分区+应用）」「仅更新应用（保留配置与历史）」，以及可选勾选「烧录前清除旧 NVS 配置」（默认关闭）。
- **第 2 区 · 烧录后必要与自定义设置（5 个清晰选项卡 + 总开关）**：
  - 总开关：「烧录完成后自动完成初始化设置」（默认开启）。
  - **选项卡 1 · 基础与启动**：
    - 自动同步本机时间（默认勾选）
    - 设备名称（`system.name`）
    - 监管区域（`region.country`：常用下拉 `CN/US/JP/GB/DE/SG/00` + 支持手动输入任意合法 ISO-2 国家码）
    - 时区（`system.timezone`：常用时区下拉如 `CST-8` / `UTC0` / `JST-9` / `EST5EDT,...` + 自定义 POSIX TZ）
    - 启动模式（`system.mode`：`NETWORK_STANDBY` / `MONITOR_AUTO` / `MANUAL` / `SCHEDULED` / `BEACON_AUTO`）
    - 日志等级（`system.log_level`：0–4）
  - **选项卡 2 · 工作模式与无线采集**：
    - 一键工作模式：`热点交互模式（默认）` / `插电静默采集 · USB 取数` / `插电静默采集 · 定时开窗网页取数（自定义静默秒数 / 开窗秒数）` / `保持默认 / 手动自定义`
    - 无线采集预设（`不更改` / `均衡监测` / `5 GHz 优先` / `Wi-Fi 深度` / `BLE 优先` / `802.15.4 优先` / `低数据量`）
    - 协议精细自定义（三态：不更改 / 开启 / 关闭）：Wi-Fi 总开关、2.4 GHz、5 GHz、DFS 信道、CSI 采集、BLE 扫描、IEEE 802.15.4 接收与能量检测
  - **选项卡 3 · 网络、Wi-Fi 与安全**：
    - Wi-Fi 模式（`net.mode`：AP 热点 / STA 路由器 / APSTA 双模 / 关闭 / 不更改）
    - SoftAP 热点名（`net.ap`）、热点密码（`net.apkey`，掩码输入，留空沿用默认）、热点信道（`net.channel` 1–11）
    - 外部 Wi-Fi STA：主 SSID（`net.ssid`）与密码（`net.key`）、备用 SSID（`net.backup`）与密码（`net.key2`）
    - 网页免密直连策略（`ap.bootstrap`：1 仅热点免密 / 0 关闭 / 2 局域网全局免密 / 不更改）
    - 隐私脱敏策略：地址隐私（`privacy.address`：原始 / 哈希 / 掩码）、SSID/设备名脱敏开关（`privacy.ssid` / `privacy.name`）
  - **选项卡 4 · 离线存储与压缩**：
    - 存储预设（`不更改` / `长期记录 LONG_TERM` / `均衡存储 STORAGE_BALANCED` / `详细记录 DETAILED` / `仅 RAM` / `关闭存储` / `仅统计 STATS_ONLY`）
    - 自定义参数：离线记录开关（`storage.enabled`）、存储去向（`storage.mode`：混合 / Flash / RAM）、自适应压缩档位（`storage.compression`：OFF / LEGACY / FAST / BALANCED / MAX）、HR4 块大小（`storage.block_bytes`：0=HR3 / 4096 / 8192 等）
    - 可选勾选「安装后格式化历史分区」（默认关闭，附红色确认提示）
  - **选项卡 5 · 高级与批量部署**：
    - 导入已有设备配置包（`settings.json` 路径选择，调用 `probe_settings.py` 恢复完整配置/任务/目标/Beacon 列表）
    - 自定义附加配置（多行 `key=value` 输入框，自动提交前经设备 `validate` 校验）
    - 可选安装独立 HTTPS TLS 证书（选择 `cert.pem` 和 `key.pem`）
- **第 3 区 · 执行控制、进度与结果**：
  - 主按钮：「**开始一键安装与设置**」（运行中切换为「中止」）；次按钮：「**仅应用设置（不重刷固件）**」。
  - 阶段状态标签 + 实时进度条 + 脱敏日志窗口。
  - 安装完成弹窗/底部结果条：显示设备版本、热点/IP 提示、**「一键复制 32 位管理密钥」**、**「打开离线 Web 管理台」**（内置支持打开打包的 `index.html`）。

#### [NEW] [build_flasher_exe.py](file:///d:/Projects/ESP32-C5-RF-Probe/tools/build_flasher_exe.py)
- 自动化构建 Windows 独立 `.exe` 的脚本：
  - 检查 PyInstaller、esptool、pyserial 可用性。
  - 调用 PyInstaller `--onefile --windowed --name RF-Probe-Flasher` 打包 `tools/flasher.py`，包含 `--collect-data esptool`（打包 ESP32-C5 stub flashers）、`--add-data components/probe/index.html;.`（内置离线 Web UI）以及 `tools` 路径模块。
  - 输出产物：`dist/RF-Probe-Flasher.exe`（并将 `dist/`、`build-exe/`、`*.spec` 确认在 `.gitignore` 中避免污染 Git 仓库）。

#### [NEW] [start_flasher.bat](file:///d:/Projects/ESP32-C5-RF-Probe/tools/start_flasher.bat)
- Windows 双击启动脚本（源码模式下免命令行启动，也便于开发者调试）。

#### [MODIFY] [.gitignore](file:///d:/Projects/ESP32-C5-RF-Probe/.gitignore)
- 忽略 PyInstaller 临时目录和输出目录（`dist/`、`build-exe/`、`*.spec`），避免大型二进制产物误入 Git。

#### [MODIFY] [README.md](file:///d:/Projects/ESP32-C5-RF-Probe/README.md)
- 在「快速开始」中补充图形化安装工具（`RF-Probe-Flasher.exe` / `tools/start_flasher.bat`）及单文件合并固件的说明。

---

## Verification Plan

### Automated Tests
1. **核心模块单元测试**（新增 `tests/check_flasher.py`）：
   ```powershell
   python tests/check_flasher.py
   ```
   验证：
   - 合并 `.bin`、发布包 `.zip`（含 SHA-256 通过与篡改拦截）、同目录带引导 `rf_probe.bin`、孤立 `rf_probe.bin`、损坏文件的识别与错误提示。
   - `esptool flash-id` 输出解析（ESP32-C5 + 16MB 放行，其他芯片或容量拦截）及进度百分比解析。
   - 5 个选项卡的自定义参数校验、工作模式与预设补丁组装、自定义 `key=value` 解析、本地模板保存/加载（验证默认不落盘敏感密码）。
   - Mock RP1 端到端测试 `provision_device`（`status` → `time` → `preset` → `validate` → `patch` → `ap.bootstrap` → `reboot` → `key` 回读，并断言日志无明文密码/密钥泄露）。
2. **合并固件打包验证**：
   - 如工作区存在完整正式构建目录（如 `build-p5release`），运行 `python tools/package_release.py build-p5release` 验证单文件 `*-merged.bin` 生成并能被 `inspect_firmware` 正确识别。
3. **独立 `.exe` 构建与冒烟验证**：
   - 运行 `python tools/build_flasher_exe.py` 生成 `dist/RF-Probe-Flasher.exe`。
   - 验证 `dist/RF-Probe-Flasher.exe --esptool-worker version` 正常输出 esptool 版本（证明冻结模式下内置 esptool worker 与数据资源工作正常）。
   - 验证 GUI 启动冒烟检查无报错。

### Manual Verification
以下硬件实机项需在真实 ESP32-C5 开发板上验证（构建完 `.exe` 后如您连着板子，可直接测试）：
1. 双击运行 `dist/RF-Probe-Flasher.exe`，确认界面高 DPI 清晰美观、无命令行黑窗闪烁、能自动识别 ESP32-C5 的 USB 端口。
2. 选择 `*-merged.bin`（或发布包 `.zip`），在向导中自定义设备名、区域、工作模式、热点/Wi-Fi 与存储压缩选项，点击「开始一键安装与设置」，确认芯片探测、烧录进度、自动重启握手、配置应用与管理密钥回读全流程一次通过。
3. 使用「保存当前模板」→「加载配置模板」验证批量装机体验；连上设备热点访问 `http://192.168.4.1` 确认全部自定义设置与时间均已生效。
