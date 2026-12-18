# 0.5.0-rc3 验证记录（最终候选版本）

PR5 已合并至 `main`（`0.5.0-rc3` 候选版本），尚未创建正式版本标签或远程 Release。测试日期 2026-12-18，Windows、ESP-IDF v5.5.4、COM6 为 ESP32-C5HR8 v1.2（16 MiB Flash、8 MiB PSRAM、原生 USB Serial/JTAG、MAC `10:bd:a3:f0:0a:38`），COM3 为独立被动接收板 ESP32-S3 v0.2（16 MiB Flash、8 MiB PSRAM、MAC `ec:d6:1b:3f:06:78`）。COM3 测试前已完整备份 16 MiB Flash（本机受保护目录，未入库）并经 `esptool verify_flash` 逐字节核对一致；2.4 GHz 空口验证结束后已完整恢复原固件并再次经 `esptool verify_flash` 全片验证通过。未切换主机 WLAN，未修改任何 eFuse。

## 1. 编译、分区、发布包与主机测试

### 1.1 最新增量提交 `cbfb3ab`（同信道多 Profile 轮发与审查修复）

在 `96951c9` 完整实机验收之后，`cbfb3ab` 补充了同信道多 Profile 轮发及第二轮代码审查修复，已完成正式版构建、分区检查、发布包校验与主机回归：

| 构建（`cbfb3ab`） | 字节 | OTA 剩余 | SHA-256 |
|---|---:|---:|---|
| 正式版（`build-p5release`，含 CSI） | 2,039,888 | 2,154,416 | `0e43e188b736b46f9050270b7906fffc20af6d3deca2aec395cf2393b8fb5bea` |
| 正式发布包（`rf-probe-c5-0.5.0-rc3.zip`） | 1,215,819 | — | `f793edc59488e79698df34d066fb5349fbf2fb9b91084285318be6b5b35e4c6e` |

- `tests/pr5_host.c` 新增多 Profile 同信道轮发、跨信道拒绝、`beacon.status` 未加载自动探测与 `BEACON_AUTO` 永久配置错误不误判重试用例，主机 ASan 回归 PASS。
- `tools/probe_settings.py` 补充 `targets`/`jobs` 写入前范围校验与顺序无关回读比对。
- 说明：下表及第 2–4 节的 30 分钟长测、2.4 GHz 独立空口与 OTA 强制回滚实机证据对应 `96951c9` 基线构建，未在 `cbfb3ab` 上重复完整 30 分钟长测或重跑多 Profile 实机空口测试。

### 1.2 `96951c9` 完整实机验收基线构建

四个 `0.5.0-rc3`（`96951c9`）构建均通过 `tests/check_layout.py`，正式包通过 `tools/package_release.py` 校验（无测试开关、含 CSI 与回滚、内置 `index.html` 与镜像字节一致）：

| 构建 | 字节 | OTA 剩余 | SHA-256 |
|---|---:|---:|---|
| 正式版（`build-p5release`，含 CSI） | 2,037,392 | 2,156,912 | `3a3cbeaa82ad86bcdcfdb33b7f2dfb186cd5ae18e51815b51397116bccff6add` |
| 无 CSI 版（`build-p4nocsi`） | 2,035,440 | 2,158,864 | `7dfee3a607fb93fefb23d135fb8942a247547e51f636f87534ab64c9e13d8645` |
| 隔离管理版（`build-mgmt`） | 2,037,760 | 2,156,544 | `8ea94a23d7b5824a3bd7b0278ccfbdd07ca1f8889cbb35514a4652b31966bbf5` |
| 强制回滚版（`build-reviewforce`） | 2,037,696 | 2,156,608 | `5b9ef8faa8898a6b0901d5fac33b064b4c09aecb78a08870c8f18f6384f47f1a` |
| 正式发布包（`rf-probe-c5-0.5.0-rc3.zip`） | 1,193,510 | — | `bb6e7ebb4bf35fa504a8435969f6e85567a4c7d342a6a338bec5806067403c75` |

主机测试（MSVC x64 + AddressSanitizer，全部 PASS）：

- `tests/check_history.py`：v1–v9 配置迁移、HR3/HM3 编解码、磨损与故障恢复、导出回归 PASS。
- `tests/check_parsers.py`：每类协议 100,000 组边界输入 PASS。
- `tests/check_pr4.py`：计划持久化隔离、MQTT 分片、URL OTA 流式校验、任务调度与 ACK 回归 PASS。
- `tests/check_pr5.py`：新增 `lab1` 魔数/长度/CRC 损坏区分、`beacon.replace` 损坏恢复、空列表跨重启不复活 v9、分配失败保护、拒绝手动启动不误清自动等待、释放重试保留原始错误、自动启动有界重试与双频合成抓包验证全部 PASS。
- `tools/probe_settings.py` 单元测试：写入前敏感凭据拦截、非法 Profile 拦截、令牌跨端点复用拦截、跨对象依赖校验与部分提交中断诊断 PASS。

## 2. 独立空口验证与 5 GHz 驱动验证（[air-rc3.json](evidence/pr5/air-rc3.json)）

在隔离管理版 `0.5.0-rc3`（COM6，实际区域 `US`）与独立被动接收板 ESP32-S3（COM3，信道 6）上执行 `tests/pr5_air.py`，显式区分四个等级：

| 验证层级 | 结果 | 实测详情 |
|---|---|---|
| 离线生成与解析 | **PASS (6/6)** | 2 组 2.4 GHz + 4 组 5 GHz 预览帧经 `beacon_verify.py` 全部通过 |
| 2.4 GHz 实机驱动准入与运行 | **PASS (2/2)** | 槽 0（`USI`/ch6/开放/4s 超时）：`accepted=40`、`reason=timeout`；槽 1（`GBI`/ch6/隐藏+RSN/2s 手动停止）：`accepted=24`、`reason=cancelled` |
| 独立 2.4 GHz 空口接收（COM3 ESP32-S3） | **PASS (2/2)** | 槽 0 收到 **40/40** 帧（RSSI -17~-14 dBm），槽 1 收到 **24/24** 帧（RSSI -16~-14 dBm），硬校验 `rx_state==0`，导出 classic pcap 经 `tools/beacon_verify.py` 独立复核全部匹配 BSSID、信道、Country IE 与安全声明 |
| 5 GHz 实机驱动准入与运行（ch 36/40/44/48） | **DRIVER_ACCEPTED (4/4)** | 区域 `US` 下信道 36/40/44/48 均通过驱动准入与 3 秒运行（每信道 `accepted=30`、`result=0`、`lastDriverAccepted=1`），结束后均正常释放 `beaconBusy=0` |
| 独立 5 GHz 空口接收 | **BLOCKED** | 当前独立接收板为 2.4 GHz 专用 ESP32-S3，缺少独立 5 GHz 监听接收设备；不将驱动接受计数等同于 5 GHz 空口证据 |

## 3. COM6 0.5.0-rc3 30 分钟综合长测（[summary-rc3.json](evidence/pr5/summary-rc3.json) · [samples-rc3.jsonl](evidence/pr5/samples-rc3.jsonl)）

静态 DRAM 优化（`scheduler.c` 的 `worker`/`request`/`next_plan` 迁至 PSRAM，`links.c` USB 通知缓冲迁至 PSRAM、`extract_json_cmd` 改为零堆分配扫描）释放约 **14 KiB 内部 DRAM**。使用隔离管理版 `0.5.0-rc3`（SHA-256 `8ea94a23...66bbf5`）执行 1,820 秒连续综合长测，并于活跃管理窗口内并发执行 `tests/pr4_window.py`：

| 观测项 | 0.5.0-rc1（旧） | 0.5.0-rc3（本轮） |
|---|---:|---:|
| 设备计时 / 样本 / 管理窗口 | 1,822.78 s / 340 / 22 | **1,823.22 s / 340 / 22**（暂停 448.74 s） |
| 最低内部堆（`minInternal`） | 11,296 B | **29,412 B**（+18,116 B） |
| 最小观测最大连续内部块 | 10,240 B | **15,360 B**（+5,120 B） |
| 最低 PSRAM | 4,243,864 B | **4,228,172 B** |
| 栈最低余量（RPC / radio / parser / history / USB / IO） | 2448 / 2172 / 4444 / 4104 / 1072 / 5832 B | **2448 / 2152 / 4440 / 4104 / 1584 / 5832 B** |
| 管理窗口并发 BLE（`pr4_window.py`） | FAIL（12,388 B < 14 KiB busy） | **PASS**（窗口内 `internal=30,716 B`，`status`/`beacon.status`/`beacon.preview` 全通过） |
| Wi-Fi / BLE / 802.15.4 / ED 有效监听 | 145.7 / 277.3 / 118.2 / 1.24 s | **121.5 / 231.8 / 98.7 / 1.04 s**（Wi-Fi 9,781、BLE 20,890、ED 918） |
| 历史写入与回收 | 写 848,127 B / 擦 0 B | **写 784,221 B / 擦 155,648 B**（自然触发物理回收，写/擦/恢复错均为 0，ACK 不变） |
| 稳定性与错误 | 无重启，1 次 BLE 准入拒绝 | **无重启、无看门狗、USB/GATT 丢包与收发错均为 0** |

## 4. COM6 0.5.0-rc3 管理回归、OTA、回滚与正式版验证

- **事务与故障注入**（`tests/pr4_transactions.py`、`tests/pr5_device.py`）：PASS（32 满槽、修订冲突、非法字段、分配与提交失败、禁用拒绝、重复停止）。
- **RF Gate 持久化**（`tests/pr5_gate.py`）：PASS（RAM 确认 + 三次软件重启 1→0→1 + 配置精确恢复）。
- **容量与并存**（`tests/pr5_capacity.py`）：PASS（32 Profile + 8 任务 + 4 目标 + TLS 身份 + 24 次满表提交 + 5 次双槽轮换 + 重启回读，余 558 NVS 条目）。
- **Web UI**（`tests/pr4_web.py`，Edge 本机 USB 桥）：PASS（223 个 Schema 字段、13 个移动端宽度页面、离线预览、保存/复制/独立 Country IE/删除）。
- **空闲 BLE GATT**（`tests/pr4_ble.py`）：PASS（status/config/schema/history/beacon.* 与 USB 一致，BLE 写 USB 读回）。
- **PR4 (`0.4.0`) → PR5 (`0.5.0-rc3`) OTA、强制回滚与调度对比**（[upgrade-rc3.txt](evidence/pr5/upgrade-rc3.txt)）：PASS。
  - PR4 基线（`0dbad0bb...3a5e`）调度专项：`minInternal=13,604 B`、`rpcStack=880 B`。
  - 强制回滚版（`5b9ef8fa...4f7f1a`）`ota_0 -> ota_1(state=1) -> ota_0(state=2)` 真实硬件回滚 PASS。
  - 正常升级版（`8ea94a23...66bbf5`）`ota_0 -> ota_1(state=1->2)` PASS；调度专项 **`minInternal=32,104 B`**、**`internalLargest=16,384 B`**、**`rpcStack=1,800 B`**（相比 PR4 880 B 与 RC1 888 B 翻倍）。配置、管理密钥、TLS 指纹、历史代次、ACK、历史样本和主名称全程一致。
- **正式生产版非破坏性启动验证**（`build-p5release/rf_probe.bin`，SHA-256 `3a3cbeaa...cff6add`）：OTA 写入 `ota_0` 启动验证 `otaState=2`、`NETWORK_STANDBY`、`beacon.status` 正常、`test.inject` 返回 `ESP_ERR_NOT_SUPPORTED`（确认不含任何测试注入入口），原有 TLS 身份与历史分区完好无损。

## 5. 尚未验证与受阻项（0.5.0-rc3）

| 项目 | 状态 | 说明 |
|---|---|---|
| `cbfb3ab` 同信道多 Profile 轮发实机空口与复测 | **NOT RUN** | 已在主机 ASan（`tests/pr5_host.c`）通过轮发、BSSID 派生、跨信道拒绝与自动启动回归；实机 2.4 GHz 空口、30 分钟长测与 OTA 回滚证据对应 `96951c9` 单槽基线 |
| 独立 5 GHz 空口接收 | **BLOCKED** | 缺少 5 GHz 监听接收设备（COM3 为 ESP32-S3 仅支持 2.4 GHz）；ESP32-C5 驱动已实测接受 ch 36/40/44/48 |
| 独立 802.15.4 MAC 源、可控活动触发、物理断电 | **BLOCKED** | 无独立信号源或程控电源；软件重启不替代物理掉电 |
| 外部路由 STA、外部客户端接入 SoftAP、真实 HTTPS/MQTTS 外部归档 | **BLOCKED** | 未切换用户主机 WLAN，无外部隔离接收端 |
| 实体移动端浏览器与原生 Web Serial / Web Bluetooth | **NOT RUN** | 已通过 Edge 本机 USB 桥与 Python `bleak` 配对 GATT 验证 |

---

# 历史归档：0.5.0-rc1 验证记录（仅供参考，不代表 rc3 产物）

> 以下为早期 `0.5.0-rc1`（提交 `ffd2e47ce74bc05a0bd9f70fe4a5cba96b38430b`）的原始历史记录，予以保留以便与 `0.5.0-rc3` 对照。

# 0.5.0-rc1 验证记录

功能提交 `ffd2e47ce74bc05a0bd9f70fe4a5cba96b38430b`，基线 `38c8f765cf4e2456008b946b5b11f7c760443818`。测试日期 2026-12-18，Windows、ESP-IDF v5.5.4、ESP32-C5HR8 v1.2，COM6 原生 USB Serial/JTAG。设备枚举确认 8 MiB PSRAM，已读出 16 MiB Flash 并比对分区表。备份留在本机用户目录，不入库。未核实模组丝印、天线或屏蔽条件。未切换主机 WLAN，未进行 Beacon 实验发射。

## 编译与主机测试

[镜像、sdkconfig 哈希与 CMake 开关](evidence/pr5/builds.txt)。六个构建均完成并通过 tests/check_layout.py。正式版 2,029,824 B，无 CSI 版 2,027,888 B，隔离管理版 2,030,208 B，强制回滚版 2,030,128 B。目标单测与历史验证镜像仅构建，未运行会写入或破坏测试存储的目标测试套件。正式版构建及打包方法见 [发布说明](RELEASE_NOTES.md)。不含 CSI 的构建使用独立 sdkconfig 将 CONFIG_ESP_WIFI_CSI_ENABLED 设为 n。

[主机输出](evidence/pr5/host.txt)。在 MSVC x64 开发环境设置 IDF_PATH 后运行以下脚本，使用 MSVC AddressSanitizer。驱动替身和合成抓包只用于软件判定。

```powershell
python -B tests/check_history.py
python -B tests/check_parsers.py
python -B tests/check_pr4.py
python -B tests/check_pr5.py docs/evidence/pr5/offline-previews.txt
```

- PASS：v1–v9 配置解析、旧双槽 Profile 与 Gate 字段以及回编码，主配置保守上界 7,946 B。HR3 格式、独立解码、账本、字节级故障、损坏与恢复、去重、确认与筛选回归。
- PASS：协议解析器每类 100,000 组长度边界测试，任务代次、排队、取消、重试、计划持久化故障、I/O 租约、活动窗口、OTA 头与归档 ACK 回归。
- PASS：实验模拟驱动的互斥、Gate 等待、自动开始、超时、提交不确定、损坏、发帧失败、停止失败与释放重试。四种隐藏与声明组合、截断、错误 IE、负例和两种合成 classic pcap 链路。六份 [USB 离线样本](evidence/pr5/offline-previews.txt) 经独立 Python 解析核对。无真实空口证据。

## COM6 最终源码综合长测

固件为隔离管理版，SHA-256 `2359bfec4a209a207d6f0935f1a844d42a2373a3dfd07749d3cb0698e5b09d04`，与正式版共用功能源码，使用 pr4_test 命名空间，有故障注入入口。长测通过原 tests/pr4_soak.py 与 tests/pr4_summary.py 的断言。早期未完成的短测和 PR4 的历史证据未计入。

```powershell
python -B tests/pr4_soak.py COM6 --seconds 1820 > build-pr5-final.log
python -B tests/pr5_summary.py build-pr5-final.log docs/evidence/pr5/samples.jsonl
```

配置为 NETWORK_STANDBY 后手动启动掩码 7，Wi-Fi 1/6/11/36/44，BLE 及 802.15.4 RX/ED，Flash 模式，SoftAP 与 BLE 管理，60 秒离线、20 秒管理窗口，关闭主动网络推送。每约 5 秒轮询状态、实时游标与历史，并定期修改上报周期。状态点见 [脱敏轨迹](evidence/pr5/samples.jsonl)，汇总见 [原始计数与指标](evidence/pr5/summary.json)。

| 观测项 | 结果 |
|---|---|
| 墙钟跨度（设备开机单调时间差） | 1,822.776623 秒，340 次采样，22 个管理窗口，暂停 448.779 秒 |
| Wi-Fi / BLE 有效监听 | 145.725 / 277.319 秒，分别收到 12,751 / 25,480，Wi-Fi 丢 36，BLE 丢 0 |
| 802.15.4 / ED | 118.246 秒 RX，未收到 MAC 帧。ED 累计 1.239 秒，1,100 样本 |
| 历史 | 高水位增 5,142，写入 848,127 B，297 次有内容的记录读取，9 次配置修改，四个 ACK 未变 |
| 完整性与损失 | 写入、擦除、恢复错误和不完整批次均为 0。本次擦除量为 0，未覆盖物理回收。订阅丢弃增 46，慢速读取累计错过 34,302 个实时环位置，不能据此推断历史缺失条数 |
| USB / GATT | USB 收发错误与 USB/GATT 丢弃计数增量均为 0。另有一次高负载下的 BLE 业务准入拒绝 |
| 内部 RAM / PSRAM | 最低内部堆 11,296 B，最小观测最大连续内部块 10,240 B，最低 PSRAM 4,243,864 B |
| 栈最低余量（字节） | RPC 2,448，radio 2,172，parser 4,444，history 4,104，USB 1,072，I/O 5,832 |
| 缓冲区峰值 | 帧队列 24，短帧 1，CSI 0，历史缓存 39,744 B，统计与详情订阅 27 / 23 |
| 运行稳定性 | 未见重启、看门狗复位或驱动释放错误，最后一次停止后回到空闲并 flush |

## 实机管理与容量

- [USB 事务](evidence/pr5/transactions.txt) PASS。tests/pr4_transactions.py 验证命令迟到终态、启动与停止失败、APPLY 一次、超时停止、任务和目标写入故障。tests/pr5_device.py 验证满长度 32 项、重复 ID、修订冲突、非法字段、分配和提交失败、禁用时启动拒绝、重复停止和 Gate 状态保持。该脚本要求隔离测试固件且实验总开关关闭。
- [容量及恢复](evidence/pr5/capacity.txt) PASS（有限范围）。tests/pr5_capacity.py 在已配置 TLS 身份的板上同时保有 8 个任务、4 个目标和 32 个停用项，对含转义字符的满表循环提交 24 次，轮换主配置双槽 5 次后重启。主配置脱敏文本 6,219 B，报告余 559 个 NVS 条目。回读比较全部设置、TLS 指纹、历史代次和四个 ACK，随后逐对象恢复原设置。最大网络字符串通过 validate，未将临时密码写入设备。**未证明**所有主配置字段同时取最大值时的 NVS GC 和断电原子性。空闲条目数也不保证连续可写空间。
- [Edge 本机 USB 桥](evidence/pr5/web.txt) PASS。tests/pr4_web.py 检查全部 223 个字段中的可写已实现项、错误与正常保存、目标管理、历史读取、13 个移动页面宽度及实验帧预览。未将桌面浏览器缩窄窗口当作实体手机测试。
- [空闲 BLE 与 USB](evidence/pr5/ble.txt) PASS。Windows 配对，配置、Schema、历史、实验列表、状态和预览一致，BLE 修改后 USB 回读。长测管理窗口的 tests/pr4_window.py 在读出认证状态后，新增 beacon.status 请求返回 busy，**该项未通过**。当时内部空闲堆 12,388 B，低于 14 KiB 普通远程准入预算。未降低预算。空闲测试不能替代并发验证。
- 首轮 OTA 准入在监测回归后返回 ESP_ERR_NO_MEM，未进入升级写入。重启待命后重试。USB 仍可用。
- [RF Gate](evidence/pr5/gate.txt) PASS。tests/pr5_gate.py 在空列表、总开关及自动开关均关闭时确认 RAM Gate，连续三次软件重启检查开、关、再开启。确认状态按开机清空，关闭选择持久化，未产生实验实例。结束后设置包与测试前一致。
- Web 扩展测试再次通过保存、复制、独立修改 Country IE 和删除。CLI 以 [示例配置](evidence/pr5/profiles.json) 生成原始样本后，通过 tools/beacon_verify.py 核对了 SSID、DEI、信道 6 和开放声明。未发射。

## 同板 OTA、回滚与调度对照

[实机记录](evidence/pr5/upgrade.txt)。使用 tests/pr5_upgrade.py，底层为 tests/pr4_ota.py 与 tests/pr4_schedule_window.py。仅在专用、已全片备份、具备回滚引导程序的板上运行。参数依次为串口、PR4 管理版、PR5 强制回滚版、PR5 管理版和不存在的私有日志目录。脚本会覆盖两个应用槽、修改隔离配置并写入共用历史。不要在生产设备上执行。

1. 从备份恢复的 PR4 隔离应用 SHA-256 与 PR4 scheduler 记录的 0dbad0bb…3a5e 完全一致。通过 OTA 进入 ota_0，验证状态 1 → 2。
2. 从 PR4 升级到强制验证失败的 PR5 ota_1，实测进入状态 1，再回到 PR4 ota_0 状态 2。随后正常升级至 PR5 ota_1，状态 1 → 2。三次过程均核对配置文本、管理密钥、TLS 指纹、历史代次、四个 ACK、历史首个返回数据块和主任务与目标名称。没有逐条比对整个历史区。最终跨版本设置包读回一致。此项仅覆盖隔离版本，未在生产配置上验证。
3. 使用相同测试板与同一 sdkconfig，主任务定时 105 秒，观察 30 秒采集与 10 秒管理窗口轮换，在第一个窗口替换主计划。两个版本均完成两次窗口与两次恢复。负载相同，周围无线流量未受控。

| 指标 | PR4 管理版 | PR5 管理版 |
|---|---:|---:|
| 设备计时 ms | 105107 | 105105 |
| 最低内部堆 B | 12740 | 14260 |
| 最小观测连续内部块 B | 10240 | 10240 |
| 最低 PSRAM B | 4713756 | 4712728 |
| RPC 栈余量 B | 880 | 888 |
| radio / parser 栈余量 B | 2172 / 4440 | 2172 / 4440 |
| 历史高水位增量 | 332 | 333 |
| Wi-Fi / BLE 接收计数 | 743 / 1353 | 754 / 1332 |
| 802.15.4 MAC / ED | 0 / 68 | 0 / 68 |

调度专项最低内部堆增加 1,520 B，RPC 栈仅多 8 B，最坏观测路径仍偏紧。运行资源需要按负载评估，不能用长测的 RPC 余量代替专项最低值。两个版本接收数量的差异不足以证明吞吐改善。

## 本轮边界

| 项目 | 结论 |
|---|---|
| 独立接收、屏蔽、射频区域与天线条件 | BLOCKED。未发射实验帧，2.4 GHz 驱动和空口均未实测，5 GHz 测试发射不支持 |
| 独立 802.15.4 MAC 源、可控活动触发、物理断电 | BLOCKED。无独立信号源或电源控制，软件重启不代替断电 |
| 外部路由 STA、外部客户端接入 SoftAP、真实 HTTP/HTTPS/WS 与 HTTPS/MQTTS 归档 | BLOCKED。没有确认可用的独立网络与接收端，未切换主机 WLAN。USB 桥与主机回环不覆盖这些项目 |
| 长测期间真实主动网络上报、存储写满回收、主动网络掉线恢复、CSI 专项 | NOT RUN。长测关闭主动推送，未写满分区。现有主机覆盖不代表这些路径已实机验证 |
| 原生 Web Serial / Web Bluetooth、实体移动端及 BLE 最大消息 | NOT RUN。已验证 Edge 本机桥接和 Python 配对 GATT |
| 全字段极限并存、真实掉电中的 NVS GC、生产固件全流程 | NOT RUN。受测的是隔离应用，未对生产命名空间执行破坏性验证 |

COM6 最终保留已确认的 0.5.0-rc1 隔离管理版，恢复测试设置，NETWORK_STANDBY、Gate 开、实验关。历史包含本轮测试记录。未创建远程发布或标签。
