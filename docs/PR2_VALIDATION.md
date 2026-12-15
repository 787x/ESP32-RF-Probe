# PR2 验证记录

## 环境及可复现命令

2026-12-15，Windows PowerShell，riscv32-esp-elf-gcc 14.2.0（esp-14.2.0_20260121），ESP-IDF v5.5.4，esp32c5，固件 0.2.0。COM6 原生 USB Serial/JTAG。esptool 4.14.0 识别 ESP32-C5HR8 v1.2、48 MHz 晶振、16 MiB 外置 Flash 和 8 MiB 封装 PSRAM。模组丝印、PCB 版本、天线接线和辐射性能未独立核实。

使用 ESP-IDF Python 虚拟环境，实际通过 python 调用 IDF_PATH/tools/idf.py。指定独立 SDKCONFIG 避免根目录 PR1 缓存干扰。默认配置启用软件共存、NimBLE Observer、扩展扫描、IEEE 802.15.4 和 Wi-Fi CSI 编译支持。默认运行时所有监测关闭。

```sh
idf.py -B build-pr2 -DSDKCONFIG=build-pr2/sdkconfig -DPROBE_TEST=OFF build
idf.py -B build-pr2-test -DSDKCONFIG=build-pr2-test/sdkconfig -DPROBE_TEST=ON -DPROBE_SOAK=OFF build
idf.py -B build-pr2 size
idf.py -B build-pr2-test size
python tests/check_layout.py build-pr2
python tests/check_layout.py build-pr2-test
idf.py -B build-pr2-test -p COM6 app-flash monitor
python tests/check_monitor.py capture.log
python tests/check_device.py capture.log cold.log
```

长测使用 -DPROBE_SOAK=ON 重新构建测试版，并运行 python tests/check_monitor.py --soak soak.log。提供独立 802.15.4 发射节点后，设置与测试匹配的信道，增加 --require-mac。该选项要求接收到已解析的帧，仍需通过受控节点和时间关联确认来源。完成后切回正式固件。

本次烧录前以 read_flash 备份全部 16 MiB，SHA-256 为 `3eaa3ffddf724bcd8c46511d2000c2f2dbe665496561f6ab6ea4429134b3073e`，备份仅留本机。确认 ota_0 中原应用为 rf_probe 0.1.0。使用 `python -m esptool --chip esp32c5 -p COM6 -b 921600 write_flash 0x20000 <bin>` 只写该应用槽，沿用匹配的引导程序和分区表，不擦除 NVS 或重写 otadata。地址只适用于已核对的本板。测试配置位于 probe_test，正式配置位于 probe。原始串口日志保存为二进制，包含启动控制字符和本机控制器地址，不输出周围设备的地址或名称。

## 构建与布局

| 镜像 | 结果 | size 映像字节 | 实际 .bin 字节 | 每槽余量 |
|---|---|---:|---:|---:|
| 正式 | PASS | 1297028 | 1297136 | 2897168 |
| 测试 | PASS | 1348120 | 1348224 | 2846080 |
| 关闭 CSI 的附加测试构建 | PASS | 未单独执行 size | 1346880 | 2847424 |
| 最终长测 | PASS | 未单独执行 size | 1348224 | 2846080 |

四个构建的 check_layout.py 均通过。原六个分区未变化，两个 OTA 槽各 4194304 字节。附加构建从独立 sdkconfig 关闭 CONFIG_ESP_WIFI_CSI_ENABLED，保留其他默认项。正式与普通测试 ELF 含 csi_rx，关闭 CSI 的 ELF 不含应用回调。

通过 riscv32-esp-elf-nm 和 objdump 检查正式 ELF。接收回调 0x408021ee，ED 回调 0x408022ac，释放入口 0x40815c92，底层释放 0x408161cc，xQueueGenericSendFromISR 0x40811194，ingress 位于 0x408275b4。该检查只能说明静态布局，不能代替带实际帧的缓存关闭压力试验。

## 测试方法

- 回归沿用 PR1 的时区、国家码、RF Gate、NVS 读写与提交故障、回滚失败及恢复、类型和长度检查。日志中的预期 NVS 错误属于故障注入。测试不覆盖写入途中掉电或 Flash 物理损坏。
- 人工边界样本在设备上运行，覆盖截断管理帧、重复或隐藏 SSID、IE 越界、非法 AD 长度、扩展状态、不同 MAC 地址模式、PAN 压缩、安全头、非法配置和过滤匹配。仲裁测试替身运行 10000 次公平轮换，另测权重、重复申请、启动失败与停止超时、保留持有者并重试。实际接收的 Wi-Fi 和 BLE 数据经相同解析器处理。
- MANUAL 中的合成队列测试与无线实测分属不同启动周期。注入计数不进入 MONITOR_AUTO。无线测试保存并重载配置后软件重启，记录真实回调和订阅统计。慢订阅者故意一直不读，subscriber_drops 属预期。其余订阅端可能因调度错过数据，不将 AP 事件数等同于现场全部帧。
- 实测配置为 00 世界安全区域，Wi-Fi 管理帧信道 1、6、11、36、40、44、48，每信道 170 ms，CSI 限 10 Hz。BLE 被动，扩展扫描开启，间隔 100 ms，窗口 50 ms，每轮 500 ms。802.15.4 接收与 ED 使用 11、15、20、25，驻留 100 ms，ED 1024 µs 即 64 symbol。公平轮询，目标周期和统计窗口均为 2 s，地址隐藏。没有主动 Wi-Fi 扫描或 Beacon 测试。
- 冷启动要求在 POWER_CYCLE_REQUIRED 后完全断电，接回后核对 POWER_CYCLE_PASS、相同 RUN_ID 和人工确认。USB 复位不会计为通过。

## 实机结果

[首轮短测](evidence/pr2/initial.log) 已通过断电前的 PR1 脚本。操作者确认完全断电并接回。首轮串口重连错过了带 RUN_ID 的恢复记录，不能单凭操作确认把该轮日志判为成对通过。

[连续运行日志](evidence/pr2/soak.log) 的测试镜像 SHA-256 为 `c412fb95154371d56fc6d485fc4b1f24566b5308482defd81368bcf75202f31b`。无线测试运行 1810 秒，check_monitor.py --soak 和 check_device.py 单日志检查通过。以下取 t=1800 的最后一次周期快照，而非估算全程总数。

| 项目 | 窗口启动次数 | 回调数 | 可核实结果 |
|---|---:|---:|---|
| Wi-Fi | 5050 | 40328 | 订阅端收到 19363 个 2.4 GHz Beacon 和 1488 个 5 GHz Beacon，驱动上报 3050 个有效 CSI 样本，0 个无效 |
| BLE | 901 | 43488 | 订阅端收到 20997 条，其中 1017 条扩展广播。应用层去重 22484 条 |
| 802.15.4 接收 | 3600 | 0 | 能切换和停止，独立节点原始帧接收 BLOCKED |
| ED | 3600 | 3600 | 实际能量检测回调 3600 次，订阅端收到 3600 条 |

四类窗口的启动失败、停止失败、超时和入口队列丢弃在采样点均为 0。刻意不读取的订阅者在 1810 秒结束时丢弃 156152 条。Wi-Fi 持有窗口时内部可用堆采样 46460–46480 B，BLE 持有窗口时 43760–43784 B，PSRAM 可用量各采样点均为 8265548 B。停止后健康日志可用内部堆 46480 B，最低 43296 B。未见持续下降、重启、看门狗或死锁，未进行逐分配泄漏追踪。

长测使用开发过程中的镜像。之后增加了 BLE 当前窗口记录查询、驱动运行态回读、切换计时、逾期优先、按掩码重排、配置版本检查和附加单测。下述第二轮长测覆盖了这些更改。

[关闭 CSI 的测试](evidence/pr2/no-csi.log) 通过。设备确认 CAP_NO_BUILD，拒绝启用 CSI，仍收到双频 Beacon、Legacy 和扩展广播、ED 样本。注入 30 个合成入队请求后，24 项被处理、6 项溢出、23 项重复，后续变化的 AD 产生更新。配置字段总长度保守上界 2650 字节。用 US 配置和信道 14 触发监管校验拒绝后，重载旧快照仍为 00，暂停状态保持，后续加权配置可恢复扫描。

[最终测试版](evidence/pr2/final-test.log) 通过 12 秒实机回归。第 10 秒周期快照有 110 个 2.4 GHz Beacon、5 个 5 GHz Beacon、117 条 BLE 广播（4 条扩展）、13 个有效 CSI 样本和 20 个 ED 样本。暂停、无效配置拒绝、驱动准备失败恢复、重新加载、恢复、停止、只启动 BLE、将活动选择改为 802.15.4 和取消均通过。慢读者丢弃 959 条，正常接收任务未被阻塞。原始 MAC 回调仍为 0。

[最终冷启动](evidence/pr2/cold.log) 成对脚本 PASS。USB 监听程序记录端口消失和重新枚举。恢复端 reset=1，POWER_CYCLE_PASS 和断电前的 POWER_CYCLE_REQUIRED 均为 `06a6354cb2e47cd0`。测试检查非默认配置、待命、无扫描、RF Gate 后恢复测试命名空间默认快照。

[正式固件](evidence/pr2/production.log) 已切回 COM6 板卡，写入校验通过。保留原有 NVS，启动输出 mode=0、state=1、schema=3、phase=0、owner=0、channel=0。未启动无线驱动或 Beacon。另在 probe_test 写入 v2 旧名称和关闭 RF Gate 的快照，迁移至 v3 后保存、重载、比较均通过。

### 最终代码长测

[第二轮原始日志](evidence/pr2/final-soak.log) 对应 build-pr2-soak。与最终测试版同一份源码，PROBE_SOAK=ON。连续运行 1810 秒后完成动态重排、监管失败恢复、暂停恢复和按协议切换。第 1800 秒的结果如下。

| 协议 | 启动窗口 | 接收回调 | 真实观测 |
|---|---:|---:|---|
| Wi-Fi | 5050 | 39530 | 2.4 GHz Beacon 18649 个，5 GHz Beacon 1996 个，CSI 有效 2910 个、无效 0 个。普通帧 17 个未通过解析，未保留原始载荷，无法追溯具体失败字段 |
| BLE | 901 | 48593 | 24108 条订阅事件，含 1264 条扩展广播，24472 条被应用去重 |
| 802.15.4 RX | 3600 | 0 | 驱动进入接收状态，原始帧未观测到 |
| ED | 3600 | 3600 | 3600 条离散能量观测 |

各采样点未见入口丢弃或驱动启停错误及超时。慢读者累计丢弃 159826 条。Wi-Fi 窗口可用内部堆 38532–38544 B，BLE 窗口 35768–35848 B，PSRAM 可用量 8167244 B。停止后内部堆 38544 B，最低 35360 B。未观察到持续内存下降、崩溃或死锁。

第二轮 check_monitor.py --soak PASS。该轮未重复物理冷启动，成对日志取自相同源码的短测。[第二轮结束后恢复正式镜像](evidence/pr2/restored.log)，烧录校验成功，mode=0 state=1，phase=0 owner=0。

### 双板 BLE 主动扫描和过滤验证

2026-12-15，COM3 为 ESP32-S3 v0.2（16 MiB Flash，8 MiB PSRAM），COM6 为原 C5。使用独立工程，正式固件默认设置未变。在项目根目录的 ESP-IDF 终端构建，SDKCONFIG 请指定各自构建目录内的绝对路径。

```sh
idf.py -C tests/s3 -B "$PWD/build-s3" -DSDKCONFIG="$PWD/build-s3/sdkconfig" build
idf.py -C tests/peer -B "$PWD/build-peer" -DSDKCONFIG="$PWD/build-peer/sdkconfig" build
```

[S3 广播端](evidence/pr2/fixture.log) 每 100 ms 发送不可连接、可扫描的 Legacy 广播，广播和响应都包含测试 UUID FFF0、厂商 ID FFFF 和 PR2 标记，仅响应带完整名称 S3-RSP2。[C5 接收端](evidence/pr2/peer.log) 通过内部测试入口使用临时配置，每组观察 3.8 秒，扫描间隔和窗口均为 80 ms，控制器及应用层去重关闭，地址隐藏。结果仅统计目标测试标记。

| 顺序 | 扫描 | UUID | 厂商 ID | 广播 | 名称匹配的扫描响应 |
|---|---|---|---|---:|---:|
| 1 | 被动 | FFF0 | FFFF | 34 | 0 |
| 2 | 主动 | FFF0 | FFFF | 30 | 9 |
| 3 | 主动 | FFF1 | FFFF | 0 | 0 |
| 4 | 主动 | FFF0 | FFFE | 0 | 0 |
| 5 | 被动 | FFF0 | FFFF | 35 | 0 |

PASS。五组均无目标响应名称错误。未建立连接。S3 不支持原生 802.15.4，不能代替独立 MAC 测试节点。烧录前已在本机保存 S3 全部 16 MiB。仅临时改写 [0, 0x90000)，含启动加载器、分区表、测试用空白 NVS 和应用，不能直接覆盖有数据的设备。[恢复校验](evidence/pr2/s3restored.log) 确认该区域 589824 字节与原备份摘要一致。[C5 恢复日志](evidence/pr2/peer-restored.log) 确认正式版待命，owner=0。

### 未验证及边界

- BLOCKED：没有可控的独立 802.15.4 节点，无法确认空中原始帧、ISR 缓冲释放、PAN 过滤的端到端结果。实测进入 RECEIVE 状态和获得 ED 样本不能代替该验证。
- NOT RUN：所有国家和频段组合、不同 PHY 的 CSI 长度及首字无效分支、每一种管理或控制帧的空中覆盖、物理断电中断 NVS 提交、长期 Flash 磨损、真实资源耗尽、SDK 驱动内部永久阻塞。队列溢出按合成入口和真实慢消费者分别验证。
- DFS 信道未列入候选集。不同供电、天线和射频环境可能显著影响计数。此处不对距离、吞吐或空口占用率作推断。

## 证据校验

基线提交为 `c8564b77c39773c24df724d83f336f7ab83d352a`。以下 SHA-256 对应本机实测构建及原始日志。编译时间和本地路径可能影响重新构建的哈希。

| 文件 | SHA-256 |
|---|---|
| build-pr2/rf_probe.bin | `da4bb49296a607a39c90eeb5bf839edb0b42173db6bfb2e0fe941f61562943ba` |
| build-pr2-test/rf_probe.bin | `d1d616839c0c8af4b4bb0019e7db571a85e6d3b91d1691a25db762c5b6ce22f2` |
| build-pr2-no-csi/rf_probe.bin | `fe29e5e7e26a7545e53ce52d15437f7c536b43ff1bdd0b7dc4f883e1867d26a7` |
| docs/evidence/pr2/cold.log | `0e6ca390e74f27b918ed0b7b53c3c334eea1214570634f33207c00c4439fe8c7` |
| docs/evidence/pr2/final-test.log | `d09707a54c6b3a28f72d4a1471756f3380cbd2152c72ff76045386cc688ffa78` |
| docs/evidence/pr2/initial.log | `b8ec5166e47e3e64954407cfec82d0aa1b02eaa007c2282486dfabf321fffee1` |
| docs/evidence/pr2/no-csi.log | `d1dfb6a6940667fc66dd8888fcf6e3863747141327d05f040cc000ce0c910ecc` |
| docs/evidence/pr2/production.log | `20f8d41e51ac384d1f2a7bab8f015a6f6ab7fbe2867cf2ca6c8c38ed2d46f3a8` |
| docs/evidence/pr2/soak.log | `68cb15cfc1d8b5f283f532f6807f28e5cd1036025398ccd18caddc71e6534292` |
| build-pr2-soak/rf_probe.bin | `7364f76c9a7617d4f5732c476f71ffbeaa058acfcd8b4b02a354ac1df21ebe70` |
| docs/evidence/pr2/final-soak.log | `7ce47b33bd123b33d1704ecc5fa19f02df57c8409903deac0f7295012cc16da9` |
| docs/evidence/pr2/restored.log | `76c0946720091836841b9a9533743c7977c4ba1b1b84ac3e2d8053cf3a1774e1` |
| build-s3/ble_fixture.bin | `3c25aa7b6c926e5b2a0151ccaa59b549fce41d19e5734fdce9e866d0cd3dada2` |
| build-peer/peer_check.bin | `54c8142c7e5a5be547541c8e2d7346e5b91029803d831423f208857f0435430c` |
| build/s3-original.bin | `adad25fcb6ad2f3f6a0a674f83deab814f36c1062894e844489603a5d21e6cba` |
| docs/evidence/pr2/fixture.log | `e52e43c168d11cacfead9d209f5ad30f8c7c35639fb421a794558d312f995fb3` |
| docs/evidence/pr2/peer.log | `8c8b869f5e824cf8f8ecda7f8641fd5861e5eadb261f8a542adc41ec846dc7b0` |
| docs/evidence/pr2/s3restored.log | `083b0e25ed6a00385a2828f46cebea919315b37cfd104bc4a549f1075dd0488b` |
| docs/evidence/pr2/peer-restored.log | `76c0946720091836841b9a9533743c7977c4ba1b1b84ac3e2d8053cf3a1774e1` |
