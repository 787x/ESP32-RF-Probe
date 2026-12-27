# ESP32-C5 RF Probe · 0.5.0

ESP32-C5 无线监测、离线记录与射频实验平台。面向 16 MiB Flash、8 MiB PSRAM 的 C5 模组，使用 ESP-IDF v5.5.4。开机默认 `NETWORK_STANDBY`（待命不自动扫描），同时在正式构建中默认启用 **开箱即用热点（`CONFIG_PROBE_QUICKSTART_AP=y`）** 并保留本地 USB 管理。

**PR1–PR14 已合并至 `main`（当前配置 Schema v11，固件基线 `0.5.0`）。** 除双频 Wi-Fi 监听、BLE 和 802.15.4 分时采集、历史记录、同步、Web 管理、应用 OTA 与 32 槽位 Country IE Beacon 实验外，PR6–PR14 增量特性包括：
- **一键 USB 固件安装与设置向导（PR14）**：新增桌面图形化安装工具 `tools/flasher.py`（配套免 Python 的 `dist/RF-Probe-Flasher.exe` 构建脚本 `tools/build_flasher_exe.py` 与双击启动脚本 `tools/start_flasher.bat`），支持单文件合并固件（`package_release.py` 同步产出 `rf-probe-c5-<version>-merged.bin`）、发布包 `.zip` 及 `rf_probe.bin` 的自动识别、分区表/引导/OTA 初始数据完整性校验与 ESP32-C5 16 MB 芯片强校验；合并镜像按区间写入并自动跳过 NVS，支持 5 选项卡自定义初始化（基础/无线/网络与隐私脱敏/存储与压缩/高级与 `settings.json` 配置包、TLS 证书）、模板保存/加载、设备回读、自动校时与 USB 串口重枚举跟踪。详情见 [PR14 交付与验证](docs/PR14_walkthrough.md)。
- **Beacon 实验批量添加、32 槽位列表视图与独立国家码联动（PR13）**：在「Beacon 实验」页新增 **批量添加 SSID** 面板（支持基础名称/SSID、个数 1–32、起始序号、多国家码循环分配及快捷预设、环境/信道/时长/备注、追加空位或覆盖全部模式，以及可独立或同时勾选的「追加数字序号」与「SSID 自动加国家码前缀」，并提供实时预览与 UTF-8 字节安全截断）和 **32 槽位可视化列表**（支持行内直接编辑每条 SSID 的独立国家码、环境、信道、时长与开关，修改国家码时自动同步更新带前缀的 SSID 名称，并保留下方单项详情与离线帧预览区双向联动）；同时扩展 `tests/air_rx` 抓包固件以支持多 SSID 派生 BSSID 并完成 ESP32-C5 → ESP32-S3 独立多国家码同信道空口验证。
- **Wi-Fi 国家码统计与长期历史国家码筛选（PR12）**：在频谱分析中新增第 5 个标签页 **「国家码统计」**，支持当前频段 / 全频段（2.4+5 GHz）切换，提供 KPI 概览（Country IE 携带率、主导国家码、本机监管区域一致/异区对照、室内外标识、DFS/12–14 信道与多国家码冲突 BSSID 检测）、双 SVG 图表（AP 构成堆叠图与 RSSI 箱线图）、**国家码 ↔ 信道双向分布视图**、点击联合钻取 AP 列表及 CSV/JSON 导出；同时在长期历史与 `history.summary` RPC 中新增 `country` 筛选（支持前端即时过滤与端侧预过滤），并修复历史聚合中无 Country IE 后续帧清空已识别国家码的问题。
- **端侧历史聚合、高容量查询加速与长期频谱分析（PR11）**：新增 `history.summary` 端侧异步聚合任务，设备直接遍历 Flash / RAM / 合并历史并按分组返回统计结果，支持按启动（boot）查看未校时数据或按 UTC 跨天分析、自动时间桶防溢出重查、回收页并发快照保护、多协议热力图与空闲信道评分；优化高容量历史读取与重挂载路径（79,638 行满盘重挂载由 30.89 s 降至 10.66 s，随机读 P99 由 11.45 ms 降至 4.03 ms）。
- **HR4 多记录块存储、紧凑索引与事务回收（PR10）**：Schema v11 新增 `storage.block_bytes`（支持热切换，默认 0 沿用 HR3，`LONG_TERM` / `STATS_ONLY` / `STORAGE_BALANCED` 预设启用 HR4），同类型连续记录共享元数据并按块压缩写入，支持逐行位图逻辑删除、HM3 v2 事务稀疏迁移与 OTA 待确认期自动回退兼容写入。
- **高压缩率无损编码与自适应历史压缩（PR9）**：引入无损紧凑字段编码（CFE v2）与 LZ4 / ESP32-C5 ROM Raw DEFLATE 双后端，提供 `OFF / LEGACY / FAST / BALANCED / MAX` 五档自适应压缩、按类型覆盖与压力自动降级，支持热切换且保持外部导出兼容既有 HR3。
- **Wi-Fi 四视图频谱与长期空闲信道分析（PR8）**：在「Wi-Fi」和「历史与分析」页新增零外部 CDN 的 **接入点 / 信道评级 / 信道图 / 时间图** 四视图，直接展示解码后的 SSID、BSSID、主/中心信道与带宽（20/40/80/160 MHz）、Wi-Fi 4/5/6、加密方式与 **路由器 Beacon 国家码（Country IE）**；支持按 20/40/80/160 MHz 给出空闲信道推荐与 10 星综合评分，并可一键加载最近 `200 / 500` 条 Flash 历史或调用 PR11 端侧聚合驱动跨天分析。
- **信道快照、可读历史与防 WebSerial 误复位（PR7 / PR8）**：新增只读 `channels` RPC（返回最近完整窗口快照、`uniqueBssid`、`bssLoad` 及 42 信道调度计划），重开网页立即回填并区分监管受限/DFS 关闭；历史 JSONL 导出直接展开可读摘要字段并保留 `hr3` 兼容；WebSerial 按先拉低 RTS 再拉低 DTR 避免关闭网页触发 `ESP_RST_USB`；连接未校时设备自动同步浏览器时间；出厂默认 `limits.live` 上调至 `256`。
- **插电即用 SoftAP 热点与免密直连**：默认自动开启热点 `RF-Probe`（WPA2 密码 `rfprobe123`、默认区域 `US`、时区 `CST-8`），浏览器打开 `http://192.168.4.1` 即可自动直连；在网页「首次设置」中支持三档免密直连策略（`0` 关闭 / `1` 仅热点免密[默认] / `2` 局域网全局免密），并支持一键复制密钥与浏览器记住密钥。
- **工作模式一键切换**：在网页「概览」和「首次设置」支持一键切换为「热点交互模式」、「插电静默采集 · USB 取数（自动落盘 Flash、零射频发射）」或「插电静默采集 · 定时开窗网页取数」，支持「保存并立即重启」与空闲时网络参数热重载。
- **Beacon 共存与无时长限制**：发射 Beacon 时允许保留 Wi-Fi SoftAP 与 BLE 蓝牙（SoftAP 自动切换至目标 2.4 GHz / 5 GHz 发射信道同信道发帧，结束后自动切回原信道；纯 STA 或切换失败自动临时离线并在结束后恢复）；单次时长支持设为 `0`（持续发射直到手动停止）或 `1–65535` 秒。
- **一键格式化历史分区**：格式化历史分区时如监测空闲会自动临时挂起存储记录、擦除并重新挂载，网页端如正在采集会自动先停止再格式化。

| 需要做什么 | 入口 |
|---|---|
| 首装、OTA、镜像校验或恢复旧版本 | [发布说明与校验值](docs/RELEASE_NOTES.md) |
| USB、BLE、Wi-Fi 管理、配网和监测 | [使用指南](docs/USER_GUIDE.md) · [在线 Web 管理台 (GitHub Pages)](https://787x.github.io/ESP32-RF-Probe/) · [自包含页面](components/probe/index.html) |
| 导出、断点续传与持久归档 | [操作指南](docs/USER_GUIDE.md#离线记录上报与历史) · [归档配置](docs/PR4_USAGE.md) |
| 历史压缩、HR4 块存储与端侧分析 | [PR9 压缩](docs/PR9_COMPRESSION.md) · [PR10 存储](docs/PR10_STORAGE.md) · [PR11 分析](docs/PR11_ANALYTICS.md) |
| 实验配置、状态与资源限制 | [PR5 架构](docs/PR5_ARCHITECTURE.md) · [RP1 协议](docs/PR4_PROTOCOL.md) |
| 构建、实测、未验证项 | [PR5 验证](docs/PR5_VALIDATION.md) · [PR8 实机验证](docs/PR8_walkthrough.md) · [PR11 实测与复现](docs/PR11_ANALYTICS.md#实测与复现) · [PR14 安装向导](docs/PR14_walkthrough.md) |

### 快速开始

1. **图形化一键 USB 安装与设置向导（推荐给新板装机）**：
   连接 ESP32-C5 USB 后，运行打包好的 `dist/RF-Probe-Flasher.exe`（免 Python），或双击 [tools/start_flasher.bat](tools/start_flasher.bat)（源码方式：`python tools/flasher.py`）。选择单文件合并固件（`rf-probe-c5-*-merged.bin`）、发布包（`rf-probe-c5-*.zip`）或编译产物 `rf_probe.bin`，即可在 5 选项卡向导中自定义基础/无线/网络/存储/高级参数，一键完成芯片校验、烧录、校时与初始化设置，并支持保存/加载批量装机模板。如需自行重新构建 `.exe`，运行 `python tools/build_flasher_exe.py`。

2. **烧录后直接用（推荐）**：
   全新烧录正式固件（或旧板恢复默认配置并重启）后，插电即自动发出 Wi-Fi 热点 **`RF-Probe`**（密码 **`rfprobe123`**）。手机或电脑连上热点，浏览器访问 **`http://192.168.4.1`** 即可免输 32 位密钥直接进入管理台，无需安装 Python。
   *(若从旧固件升级且 NVS 保留了旧的离线配置，可通过 USB 或网页恢复默认配置并重启以启用默认热点。)*

3. **从源码构建与 USB 调试**：
   在已激活的 ESP-IDF v5.5.4 环境中构建。端口按实际硬件替换：

```powershell
idf.py -B build-p5release -DSDKCONFIG=build-p5release/sdkconfig build
python tests/check_layout.py build-p5release
python tools/package_release.py build-p5release
python tools/probe.py COM6 status
python tools/local_ui.py --usb COM6
```

`package_release.py` 会同时生成发布包 `rf-probe-c5-<version>.zip` 与单文件全新合并固件 `rf-probe-c5-<version>-merged.bin`。

本机桥接运行时独占串口（访问 `http://127.0.0.1:8765` 并选择桥接）；也可直接访问在线版 [GitHub Pages Web 管理台](https://787x.github.io/ESP32-RF-Probe/)（支持桌面 Chrome/Edge 通过 USB Web Serial 或 BLE Web Bluetooth 直连设备，无需本地运行服务），或本地打开 [index.html](components/probe/index.html)。接入外部路由器前建议修改默认热点密码并复制保存管理密钥。PSRAM 缓存断电丢失；读取历史不会自动删除或确认归档。

## 既有版本资料

[PR4 架构](docs/PR4_ARCHITECTURE.md) · [PR4 验证](docs/PR4_VALIDATION.md)

### PR4 管理升级注意事项

设备 HTTPS 需要[通过 USB 配置独立身份](tools/tls_identity.py)，旧公用证书不再可信。见[证书、归档与升级操作](docs/PR4_USAGE.md)。管理客户端需同步更新，任务和目标写入要带 rev，实时续读要带 streamGen，OTA 分块、结束和取消都要带 otaSession。任务受理后按原请求 ID 查询结果。

[HTTPS 接收端](tools/receiver.py)与[MQTTS 接收端](tools/mqtt_receiver.py)只对持久化的完整前缀返回应用确认。自动 ACK 还会检查设备、代次、事务与逻辑客户端。合并前请核对[本轮测试范围和限制](docs/PR4_VALIDATION.md)。

以下为 PR1–PR3 基线记录。旧版工具链、测试镜像、功能状态和资源数据仅供回归对照。

## PR3 基线

固件 0.3.0，ESP-IDF v5.5.4。ESP32-C5 以互斥时间片执行双频 Wi-Fi 被动监听、可选 CSI、NimBLE 广播扫描、IEEE 802.15.4 混杂接收和能量检测。多个 C 调用方可独立读取实时事件和统计。支持离线历史、增量读取、归档确认和流式导出。出厂待命，监测与记录默认关闭。当前没有控制台命令、网络管理、OTA 或 Beacon 发射服务。

- [离线记录、配置和 PR4 接入](docs/PR3_ARCHITECTURE.md)
- [PR3 构建、故障注入和实机数据](docs/PR3_VALIDATION.md)
- [无线架构、配置表和示例](docs/PR2_ARCHITECTURE.md)
- [构建、实机验证及限制](docs/PR2_VALIDATION.md)
- [PR1 基线记录](docs/PR1_VALIDATION.md)

## 构建和烧录

安装 ESP-IDF v5.5.4 的 esp32c5 工具和 Python 环境，打开已执行 export 的 ESP-IDF 终端。使用全新工作区，或检查本地 sdkconfig 是否覆盖默认值。根 CMake 固定 esp32c5，使用最小组件集。

```sh
idf.py -B build-pr2 -DSDKCONFIG=build-pr2/sdkconfig -DPROBE_TEST=OFF build
idf.py -B build-pr2 size
python tests/check_layout.py build-pr2
idf.py -B build-pr2 -p COM6 flash monitor
```

COM6 是本次实测端口，请按实际连接替换。使用原生 USB Serial/JTAG，串口监视器可用 Ctrl+] 退出。不同板卡的 UART 桥不一定连到该接口。首次从其他分区布局迁入前先备份所有 Flash，确认目标容量及数据迁移方案。若旧数据占用新 NVS 区，在确认可以丢弃后才擦除 0x9000 起的 0x14000 字节。正常升级不要擦除 NVS。完整 flash 会重写 OTA 元数据，PR1 从 ota_0 启动。

本次 esptool 识别 ESP32-C5HR8 v1.2、48 MHz 晶振、外置 16 MiB Flash、封装内 8 MiB PSRAM。无法仅凭芯片 ID 确定模组丝印、天线或开发板原理图。C5 的 Kconfig.spiram 仅列出 Quad，选用 40 MHz、自检、显式 MALLOC_CAP_SPIRAM 分配。Flash 使用 DIO 80 MHz。采用 IDF 默认单核 240 MHz、FreeRTOS 100 Hz、主任务栈 16384 B（含测试快照和诊断结构）。缺少 PSRAM 时允许继续诊断，硬件检查将报告降级。Bootloader 无法引导的小容量 Flash 不能依赖应用层检查兜底。

## 16 MiB 分区

分区表位于 0x8000，范围采用左闭右开。启动加载器从 0x2000 开始。

|分区|起始|结束|容量|
|---|---|---|---|
|nvs|0x9000|0x1d000|80 KiB|
|otadata|0x1d000|0x1f000|8 KiB|
|phy_init|0x1f000|0x20000|4 KiB|
|ota_0|0x20000|0x420000|4 MiB|
|ota_1|0x420000|0x820000|4 MiB|
|history|0x820000|0x1000000|8064 KiB|

两个应用槽按 64 KiB 对齐，不设 factory。Web 静态资源计划随应用升级，未来构建需保证整体可放入任一槽。PHY 区预留，当前不加载独立 PHY 数据。history 是自定义数据子类型 0x40，首次写入前检查整个分区，未知格式保留原状。PSRAM 断电丢失。

## 配置与启动

公共头文件位于 components/probe/include。应用仅调用一次 probe_start，依次检测硬件、加载配置、建立事件队列、设置时区与日志、选择模式。probe_info 报告本次启动快照和实时资源，stack_free 是调用任务的历史最小剩余栈字节数，chip.revision 以主版本乘 100 加次版本表示。probe_capability 区分开启、关闭、硬件缺失、未编入、暂不可用。健康日志可因日志等级关闭。通过 running 和 monitor 查询当前活动。驱动按需初始化，空闲时可保留已分配的资源。

|system.mode|行为|
|---|---|
|0 NETWORK_STANDBY|默认 STANDBY，管理服务未实现|
|1 MONITOR_AUTO|启动已启用的监测项。无可用配置或初始化失败时降级并返回错误|
|2 MANUAL|MANUAL_IDLE，创建管理器，等待 monitor_start|
|3 SCHEDULED|MODE_UNAVAILABLE|
|4 BEACON_AUTO|MODE_UNAVAILABLE|

状态值依次为 INITIALIZING=0、STANDBY=1、MANUAL_IDLE=2、MODE_UNAVAILABLE=3、DEGRADED=4、MONITOR_READY=5。硬件或配置错误时保留错误码和诊断，不自动擦除损坏或高版本 NVS。

- probe_get 复制完整快照，调用者修改副本后用 probe_validate 和 probe_save。保存使用双槽 NVS Blob 和选择键 probe/snapshot。ESP_OK 表示运行计划切换已完成。加载或保存返回 ESP_ERR_NOT_FINISHED 时用 probe_apply_ticket() 取得已提交的命令 ID，结合 monitor_command 和 probe_save_phase 查询，勿重发或回滚。此期间的并发配置请求返回 ESP_ERR_INVALID_STATE，不修改 NVS。probe_load 重新读取，probe_restore 写回默认值。启动策略、日志等级、时区和健康周期在下次重启统一生效。配置读取和 RF Gate 查询立即使用最新提交值。
- probe_export / probe_import 使用 NUL 结尾、LF 分行的 key=value 文本，最大 8192 字节含终止符。导入是整份替换，缺失可选字段回到默认值。version 必填，v1 不含 system.health_s，先补 v2 默认值，再与 v2–v6 一起迁移到 v7，下次保存落盘。拒绝未知键、重复键和未知版本。数值为无符号十进制，开关用 0 或 1。仅导出 config.c 字段表列出的非敏感信息。probe_encode / probe_decode 可离线校验。
- system.name 为 1–32 字节。日志等级 0–4，默认 3。健康周期 5–3600 秒，默认 60。无线参数已开放，scheduler.task_count 仍为预留参数。各组默认值和范围见 probe_defaults 与 fields，FUTURE 和 FLAG 仅接受默认值，合法但未实现的变更返回 ESP_ERR_NOT_SUPPORTED。
- beacon_test.enabled 固定关闭，auto_start 默认 0，rf_gate 默认 1。probe_gate_required 查询是否还需本次确认，probe_gate_confirm 只在 RAM 标记确认。关闭 Gate 跨重启保留，无额外解锁。count 为 0–2，每个 profiles[0] 或 profiles[1] 独立保存 ssid（1–32 字节）和 country_ie（三字节国家与环境前缀，如 JP 加空格、CNI、USO）。不含信道三元组，完整帧留到 PR5。此字段不写入设备监管区域。
- probe_subscribe 在主任务分发前注册，最多 6 个监听器。任务上下文调用 probe_publish，16 项队列满时返回 ESP_ERR_TIMEOUT 并累计丢弃数。主任务 probe_dispatch 同步调用监听器，监听器应快速返回。配置已提交后通知失败不撤销提交。probe_record_meta_t 是内存元数据，不直接用作磁盘布局。

最小导入示例（恢复其余默认值）：

```ini
version=5
system.name=lab-c5
system.mode=2
system.timezone=CST-8
```

### 启动监测

新设备的统计窗口为 30 秒，已有快照保留原值。用 `probe_preset(BALANCED, &c)` 生成一份完整的可编辑默认快照，也可选 WIFI_5GHZ、WIFI_DEEP、BLE_FOCUS、IEEE_FOCUS 或 LOW_DATA。预设不会自动保存、启动或继承旧的系统设置。需要保留已有配置时，先读现有快照，再只替换目标监测组。

`monitor_preview` 可以在待命时校验选台，`monitor_channel` 查询已提交计划和实际调谐结果。用 `monitor_subscribe_ex` 选择 OBS_CHANNEL 和 OBS_STATS，可按实际监听时间比较不同信道。缺测、队列丢失和成功监听但未收到帧分别表示。传统 PHY 空口估算、AP 声明的 BSS Load 和 802.15.4 ED 各自独立，均不能代替物理 CCA 测量。

用 probe_get 读取配置副本，设置 wifi_monitor.enabled、band24、band5 和 management 为 1，按需启用 ble_monitor.enabled、ieee802154.enabled 和对应的 receive_enabled 或 energy。调用 monitor_apply 保存整份快照。monitor_init 后可先 monitor_subscribe 再 monitor_start(MON_ALL)。需要重启后自动运行时保存 system.mode=1。空信道列表使用默认选台策略，BLE 默认被动，CSI 默认关闭。当前通过固件内 C API 配置，完整示例见架构文档。

## 区域、Country IE 与时区

`region.country` 默认 `00`（未指定），也接受全部 249 个正式分配的 ISO 3166-1 alpha-2 大写 ASCII 码。Schema 的 `choices` 包含默认值和完整国家码表。列表依据 [ISO 国家码数据集](https://github.com/datasets/country-list) 整理，可与 [IBAN 国家码表](https://www.iban.com/country-codes) 交叉核对。更新时只需维护 config.c 的 countries 和对应数量检查。

每个使用中的配置文件独立设置 `country_ie`。Schema 的 `format="country-ie"`、`min=max=3` 表示固定三个 ASCII 数据字节，不计末尾 NUL。`choices=NULL` 表示由客户端组合两个选择器，避免枚举全部组合。前两字节复用 `region.country` 的 `choices` 并排除 `00`，第三字节为空格（不指定）、`I`（室内）或 `O`（室外）。例如 `GBI`、`AUO` 和 `DE `。最后一个示例末尾的 ASCII 空格必须保留，编辑器或客户端不要 trim。未使用的槽位保持空字符串。修改设备区域或任一配置文件不会联动其他字段。设备区域是用户偏好，Country IE 是测试帧数据。实际信道、频段及发射权限还要由硬件、驱动与适用法规决定。启用 Wi-Fi 后仅接受 v5.5.4 驱动支持的国家码。00 映射为 SDK 世界安全区域 01，默认选取 1–11 和 36、40、44、48。显式开启 wifi_monitor.dfs 后可尝试 52、56、60、64。所有候选均要通过驱动检查。

`system.timezone` 是 4–63 字节的 POSIX TZ 文本，64 字节缓冲区包含 NUL。Schema 的 `choices` 为空，`format` 为 `posix-tz`。保存后下次启动应用。偏移量表示从本地时间换算到 UTC 要加的时间，符号与常见 UTC 偏移相反。

| 值 | 含义 |
|---|---|
| `UTC0` | 默认 UTC |
| `CST-8`、`JST-9` | UTC+8、UTC+9 |
| `MST7` | 全年 UTC−7 |
| `EST5EDT,M3.2.0/2,M11.1.0/2` | 冬季 UTC−5，夏季 UTC−4，3 月第二个星期日和 11 月第一个星期日当地 02 时切换 |

按本工具链的 [Newlib tzset 实现](https://github.com/espressif/newlib-esp32/blob/9a0d3915/newlib/libc/time/tzset_r.c) 校验标准名和偏移，可追加夏令时名、可选偏移及一对逗号分隔的切换规则。名称限 3–10 个 ASCII 字母，尖括号内还可含数字和正负号。偏移可带正负号，时、分、秒范围分别为 0–24、0–59、0–59。规则支持 `Mm.w.d`（月 1–12、周 1–5、星期 0–6）、`J1` 至 `J365`（忽略闰日）或 0–365（含闰日），可附无符号的 `/时:分:秒`，小时 0–167（最多三位），分钟和秒各 0–59，分秒可省略。切换时间从规则日期的当地午夜算起，例如 `M3.2.0/25` 表示 3 月第二个星期日次日 01:00。UTC 偏移的小时仍限 0–24。指定夏令时名但省略两条规则时沿用 Newlib 默认切换日期。不支持 IANA 地名。v7 兼容既有时区值，无须重置 NVS。

## PR3 离线使用

配置 Schema v7 将 AP/BLE 的变化筛选、完整快照和变化补偿分开。只保存实时变化可设 `storage.changes=1`、`storage.snapshot_s=0`、`storage.compensate=0`。需要补偿时开启 compensate，默认一轮巡检后等待 5 秒，请求自首次失败起保留 60 秒。AP 与 BLE 独立推进，各自与实时观测共享限速。见 [配置和诊断](docs/PR3_ARCHITECTURE.md) 与 [本轮实机证据](docs/PR3_VALIDATION.md)。

[PR10 历史块存储与验证](docs/PR10_STORAGE.md) 说明 HR4 物理块、逐条删除、回收事务和 OTA 限制。旧配置继续写 HR3，Schema 11 可以通过 `storage.block_bytes` 热切换。使用 LONG_TERM、STATS_ONLY 或 STORAGE_BALANCED 预设前请确认回滚路径。已写 HR4 的设备如需降级，应先在新版上导出并验证历史。普通导出仍使用 HR3。

HR3 字节布局保持 v1。CSI 元数据、摘要及 IQ 都可携带瞬时 RSSI，使用 `history_rssi_valid()` 或主机解码结果的 `rssi_valid`，0 dBm 是合法值。

需要更长保留时间时，可选 `STATS_ONLY`。默认以 120 秒合并兼容统计窗口，保留状态和损失，不保存逐设备声明。只复制预设的 storage 组即可保留现有采集设置。实机短测约 167 B/s，同板 LONG_TERM 约 715 B/s，实际保留时间随负载变化。接入同步前检查 `history_status.index_state` 是否为 `H_INDEX_COMPLETE`，遇到 H_ERROR 保留原游标并暂停 ACK。快照有效性、38 列 CSV、停止重试和分区写擦指标见 [PR3 架构](docs/PR3_ARCHITECTURE.md)。

在任务上下文调用 [history.h](components/probe/include/history.h)。已有配置上只更换存储策略可从预设复制 storage 组，保留其他设置。要开机即采集，需同时选择 MONITOR_AUTO 并启用监测协议。以下为新设备完整预设，使用前确认会替换其他配置。

```c
// edit 由调用者分配，建议使用 PSRAM。
esp_err_t enable_offline(probe_config_t *edit) {
    esp_err_t err = probe_preset(STORAGE_BALANCED, edit);
    if (err) return err;
    edit->system.mode = MONITOR_AUTO;
    edit->privacy.address = 2;
    return probe_save(edit);
}
```

保存若返回 ESP_ERR_NOT_FINISHED，立即保留 probe_apply_ticket() 并等待最终状态。启动模式在重启后生效。待命也可用 history_next 读取已有数据。设备名称、日志等级、仅保存的 reporting.period_s 和相同配置重载可复用存储订阅与缓存。隐私变化会清理旧缓存，关闭或缩容可能丢弃未提交记录。需要完整尾窗时先停采、排空订阅并 history_flush。HM3 v2 为普通回收和控制区轮换记录擦除授权，兼容读取 v1，写入 v2 后请勿降级到旧 PR3。普通关闭、恢复默认配置均保留已提交历史。history_format 会整区擦除并更换代次，只能在关闭记录时显式调用。导出的 HR3 流可用 `python tools/history_decode.py records.bin` 检查。主机验证入口为 `python tests/check_history.py`。

## PR2 数据接口

事件 Schema 3 提供 capture_id、window_id、逐订阅批次编号及负载有效长度。默认队列 96 条。离线记录建议单独订阅 OBS_CHANNEL 和 OBS_STATS，用 monitor_estimate 预估计划时间与容量。通过 monitor_ap_record 和 monitor_ble_record 按槽读取当前设备。详见[事务、测量与完整性契约](docs/PR2_ARCHITECTURE.md#schema-5-事务与事件-schema-3)。

## Schema、启动诊断与恢复

- 用 `probe_schema_count()` 和 `probe_schema_field(i, &field)` 枚举字段。结果复制到调用者提供的结构，字符串指针指向只读常量，无需释放。字符串默认值读 `initial.text`，其余读 `initial.number`。字符串范围按字节计，`choices` 用竖线分隔可选值，空指针表示未列举。数值提供 min、max、step 和可选 unit。跨字段约束仍由 `probe_validate` 检查，例如有效配置文件必须同时提供 SSID 和三字节 Country IE 前缀。
- `implemented` 表示已实现该配置的处理，`writable` 表示允许修改。version 已实现且只读，预留参数两项均为假。保存启动意图或 Beacon 配置不代表服务可用。
- `probe_info` 的 mode 记录启动选择。mode_valid 为假时 mode 只是回退值。STANDBY 和 MANUAL_IDLE 表示基础固件空闲。客户端检查 running 中的 network_management、commands、scanning、beacon_tx 判断实际活动，细分活动见 running.wifi、ble、ieee802154 和 monitor.owner。
- hardware_error、boot_config_error、queue_error、listener_error、timezone_error 和 boot_event_error 保留各阶段启动错误码。启动状态保留到重启。config_state 和 config_error 是同一次查询的当前状态及原始错误码，也可通过 `probe_config_status(&error)` 获取。
- CONFIG_MISSING 表示运行时重载找不到 snapshot，保留 ESP_ERR_NVS_NOT_FOUND，不会自动重建。CONFIG_UNSUPPORTED 表示配置合法但当前固件不支持，CONFIG_INVALID 表示快照损坏或不合法，CONFIG_SCHEMA_MISMATCH 表示配置版本不兼容。CONFIG_NVS_INIT_FAILED 和 CONFIG_NVS_INCOMPATIBLE 分别表示 NVS 初始化失败和 NVS 存储格式过新，CONFIG_IO_FAILED 表示配置存储访问或资源错误。普通 `probe_restore()` 只向已打开的命名空间写默认快照，未初始化返回 ESP_ERR_INVALID_STATE。初始化失败时保留分区，先备份再诊断，不提供自动擦除或降级转换。
- FEATURE_WIFI_24 兼容旧 FEATURE_WIFI，FEATURE_WIFI_5 依据 C5 的 SOC_WIFI_SUPPORT_5G 单独判断。两者默认均为 CAP_OFF。FEATURE_CSI、FEATURE_EXT_SCAN 和 FEATURE_ED 独立查询。PSRAM 初始化成功为 CAP_ON。在本项目封装内存方案下，初始化失败且 eFuse 确认无封装内存为 CAP_NO_HW，已装但不可用或无法确认时为 CAP_UNAVAILABLE。CAP_OFF 表示支持但关闭，例如日志等级低于 INFO 时的健康日志。

只有初始化时发现快照不存在才创建默认值。运行时读取或解码失败（包括快照消失）会立即停用旧快照，读取和导出返回 ESP_ERR_INVALID_STATE，配置能力暂不可用。即使本次启动已确认 RF Gate，失效期间仍返回需要确认。显式恢复、保存或重新加载有效快照后恢复 CONFIG_READY，继续沿用本次开机的确认状态。单独保存失败保留原有效运行配置、确认状态和 RF Gate 行为，不发送 CONFIG_SAVED。

### RAM 与持久化状态

`probe_config_status()` 反映 RAM 快照是否有效。用 `probe_persistence_status()` 单独查询 NVS 是否已确认与运行配置一致。诊断仅保留在本次运行的 RAM 内。加载期间仍可读取原有效配置。有效候选应用失败时保留旧 RAM 值并报告 SAVE_DIVERGED 和 `synchronized=false`，损坏或不兼容的快照仍使配置不可用。

| 操作结果 | synchronized | save_error | rollback_error |
|---|---|---|---|
| 保存、恢复默认值或加载成功 | true | ESP_OK | ESP_OK |
| 写入或提交失败，回写原配置成功 | true | 原始错误 | ESP_OK |
| 回写原配置或回写提交失败 | false | 原始错误 | 回滚错误 |

只有之前的快照已确认一致时才尝试回滚。回滚失败后，RAM 仍为 CONFIG_READY，已确认的 RF Gate 也保持原状态。不要据此推断重启后仍会加载同一配置。再次恢复失败会保留最初的故障信息，该次调用直接返回本次错误。成功保存或显式恢复会写入所选值，成功重载则采用实际读到的有效快照，可能是之前保存失败的新值。参数校验失败不会触发 NVS 操作或清除诊断。

ESP-IDF v5.5.4 的 `nvs_set_str()` 在调用期间执行底层 `writeItem()`。有效句柄上的 `nvs_commit()` 当前为空操作，不提供撤销能力。

## 实机回归

可在配置好编译器和 ASan 的主机运行 `python tests/check_parsers.py`。在 C5 上使用 `python tests/check_monitor.py capture.log --expect beacon24 --expect beacon5 --expect ble --expect csi` 检查预期信号源。长测加 `--soak`，双板测试加 `--peer peer.log`。只有具备独立 802.15.4 发射源时才加 `--require-mac`。缺少观测会单独标记，要求必达的项目为零时脚本失败。

```sh
idf.py -B build-pr2-test -DSDKCONFIG=build-pr2-test/sdkconfig -DPROBE_TEST=ON -DPROBE_SOAK=OFF build
idf.py -B build-pr2-test -p COM6 flash monitor
python tests/check_monitor.py capture.log
```

测试版使用链接器包装模拟 NVS 无空闲页、版本过新、快照缺失、读取错误、写入和提交失败，正式版不链接该包装。测试通过指定调用次数，在首次或回滚阶段模拟 API 返回错误。被拦截的 set_str 调用不会进入底层写入，commit 错误为合成故障。测试重新打开 NVS 核对未拦截写入的实际结果；未模拟 writeItem 内部部分写入、Flash 驱动故障、写入期间复位或掉电，不能证明掉电原子性。测试会故意在测试命名空间写入一份非法配置，验证未被自动覆盖后显式恢复。断言失败时串口打印 TEST FAIL 和行号并暂停测试任务。用 `python tests/check_device.py capture.log` 检查一次完整串口记录，失败、缺失阶段或顺序异常均返回非零退出码。用 `python tests/check_layout.py build-pr2-test` 核对六个分区的类型、子类型、起始地址和容量。

配置测试使用 probe_test。首次故障恢复后和模式 0、2 后分别软件重启，模式 4 的恢复测试后再次重启进模式 1。测试固件会自动开启被动监测。短测为 12 秒，长测使用 -DPROBE_SOAK=ON，持续 1810 秒。ALL PASS 后保存非默认配置并等待 POWER_CYCLE_REQUIRED。此时才完全断电再接电。用 `python tests/check_device.py before.log after.log` 核对两份日志，人工确认另记。测试固件清理检查点后下一次启动会重新测试。最后切回正式构建，注意隔离 CMake 缓存。

## 端侧历史分析

在「Wi-Fi」或「历史与分析」选择「长期历史」后点击「分析 / 重试」，设备遍历保留记录，只传回分组统计。支持按启动查看未校时数据，或按 UTC 跨天分析。见 [使用说明](docs/USER_GUIDE.md#长期历史分析) 和 [PR11 实现与验证](docs/PR11_ANALYTICS.md)。
