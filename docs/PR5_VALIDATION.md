> 当前分支为 0.5.0-rc2 开发快照。下文的镜像、测试证据与限制均对应 rc1。rc2 新增 5 GHz 候选信道 36、40、44、48，尚未完成独立空口验证、最终长测和发布验收。降回 rc1 前请先导出列表并移除 5 GHz 项。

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
