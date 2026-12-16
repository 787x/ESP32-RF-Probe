# PR2 验证记录

## Schema v5 / 事件 v3（2026-12-15）

基线 3ce499b。沿用下节的 C5、100 Hz、Windows、ESP-IDF v5.5.4、应用槽和串口。复用已配置的四个构建目录，分别执行 idf.py -B <目录> build、size 和 python tests/check_layout.py <目录>。四项构建及布局通过，history 未写入。应用版本字段未改动，见 [v5 证据](evidence/pr2/v5/)。

| 构建目录 | size B | bin B | 相对 v4 增加 B | 槽余量 B |
|---|---:|---:|---:|---:|
| build-pr2 | 1323310 | 1323424 | 7952 | 2870880 |
| build-pr2-test | 1404946 | 1405056 | 18416 | 2789248 |
| build-pr2-soak | 1404948 | 1405056 | 18416 | 2789248 |
| build-pr2-no-csi | 1403268 | 1403376 | 18368 | 2790928 |

执行 python tests/regulatory.py 后生成表无差异。MSVC 14.51 下 python tests/check_parsers.py 通过，每个解析器 100000 个等长分配 ASan 输入。开发中发现移入 PSRAM 后编码容量误用指针宽度，以及大配置嵌套触发主任务栈保护。已修正容量、移动临时对象并重跑。板上测试覆盖配置迁移、US 混合非法列表、排除规则、96 个 BSSID 的 4322 B 文本往返、手工损坏 Blob CRC、选择键写入及提交错误、回滚失败、时区、RF Gate、命令超时两侧、STOP 多次失败后完成、两批各 49 条的多订阅者投递、元数据省略及四路队列时间切分。全部字段最宽保守上界 5059 B，距文本上限尚有 3133 B。未测试每种列表同时达到最大合法组合。

### C5 综合测量

首次采集在约 272 秒出现 Windows ClearCommError，保留中断日志，不计入长测。随后同一长测固件重新复位，从头运行。配置沿用 v4 长测，读者均为 96 条。第 1800 秒有 900 个统计窗、31414 / 3415 条双频 Beacon、20408 条 BLE（扩展 694）、CSI 有效 22848 / 无效 0 / 发布 2975 / 限频 19815 / 过滤 58。四类启动、停止错误和超时均为零，stale 149，unassigned 0。

| 窗口 | 启动 | 软件窗口 μs | 入口报告 | 入口丢弃 |
|---|---:|---:|---:|---:|
| Wi-Fi | 4943 | 872724269 | 43139 | 31 |
| BLE | 901 | 454598703 | 35110 | 0 |
| MAC RX | 3600 | 389446129 | 0 | 0 |
| ED | 3600 | 4062919 | 3600 | 0 |

1810 秒结束，快读者峰值 93，丢弃 0，慢读者故意不消费丢弃 175121。AP 第一个槽位累计 427 样本。Wi-Fi 1/6/11/36/40/44/48 各累计约 124–126 秒。世界区域 DFS 52/56/60/64 调谐成功，60 有 5 个入口报告，无受控 AP 证明每信道解码。固定信道检查时 CSI 过滤累计 151。802.15.4 MAC 仍 BLOCKED，复测步骤同下节。物理写入中断、ED 丢失终结通知注入、空中自动 ACK 检查均 NOT RUN。未测试 PR3 写 Flash 并发。

内部堆历史最低 58284 → 59156 B，PSRAM 最低 7079340 → 6754716 B。池 1253144 B，两个读者数据区 301056 B。AP、按 BSSID 的负载、扩展字段和默认读者容量增加了 PSRAM 使用。入口峰值 24/1/2，解析与调度栈最低余量 4480/3264 B，结束时主任务日志 stack_min=2528。压力下 Wi-Fi 入口仍会丢包，快读者未丢统计不能消除采集损失。

### 日志检查与物理重启

在工程根目录执行。冷启动工具需在测试固件已报告检查点且原串口读者退出后运行，输出文件必须不存在。

```powershell
python tests/check_monitor.py build/v5final.log --soak --expect beacon24 --expect beacon5 --expect ble --expect csi
python tests/check_verdicts.py build/v5final.log
python tests/check_monitor.py build/v5-test.log --expect beacon24 --expect beacon5 --expect ble
python tests/check_monitor.py build/v5-no-csi.log --expect beacon24 --expect beacon5 --expect ble
python tests/capture_cold.py COM6 build/v5-pair.log build/v5-paired-cold.log --timeout 360
python tests/check_device.py build/v5-pair.log build/v5-paired-cold.log
```

以上检查通过。长测编号 3e3251ff172d75ca。判定脚本负例覆盖六项缺信号和四项损坏记录。无 CSI 构建验证 CAP_NO_BUILD 和拒绝不支持配置。第一次真实断电时 Windows 重枚举中断读取，后续仅见 reset=1（unpaired.log），不计配对成功。修改主机端捕获方式后重跑无 CSI 测试，操作者再次确认断电重接。对照 [断电前](evidence/pr2/v5/before-power.log)、[USB 事件](evidence/pr2/v5/usb.log) 和 [上电后](evidence/pr2/v5/cold.log)，编号 4525afe959d9b9c6 一致。固件只有通过 ESP_RST_POWERON、待命、RF Gate、GB 配置快照和恢复默认值检查才输出 POWER_CYCLE_PASS。串口日志在匹配成功后结束，末条健康日志不完整。此项仅验证已提交数据的冷启动恢复。

### S3 受控广播与恢复

沿用 v4 的扩展广播发射固件，重新编译 tests/peer（PEER_EXTENDED=ON）。首次错误 UUID 组出现一条目标记录，测试按原门槛失败，见 peer-first.log。定时读取结束与 STOP 确认之间仍能产生记录。测试程序现先核实并排空上个 session 的尾部，然后检查新记录的 session 和 revision，未改匹配门槛。重测确实在会话 2 后读到一条旧记录。此修改仅限双板接收测试，未改长测固件。

执行 python tests/check_monitor.py build/v5final.log --soak --peer build/v5-peer.log --expect beacon24 --expect beacon5 --expect ble --expect csi --expect csi-filter 通过。被动、主动、错误 UUID、错误厂商、返回被动的目标广播/响应分别为 36/0、30/4、0/0、0/0、34/0。扩展广播完整 9 条，每条 268 B，分片计数 18、损失 0。未独立验证 Coded PHY、匿名实例或所有分片超时组合。S3 每次写入前备份起始 0x90000 B，恢复后 verify_flash 摘要匹配。原始备份未上传。

C5 最终仅写回 ota_0 正式应用，esptool 哈希校验通过。[正式启动](evidence/pr2/v5/production.log) 确认 mode=0、state=1、phase=0、owner=0，Schema 5。未擦除正式配置或历史分区。[本轮日志与本地镜像 SHA-256](evidence/pr2/v5/SHA256SUMS)。

## Schema v4 修订验证（2026-12-15）

本节对应 ac2eefc 之后的修订。下方原始 Schema v3 记录和原文件均保留。新增日志与 SHA-256 放在 [v4 证据目录](evidence/pr2/v4/)。C5 仍为 COM6，ESP-IDF v5.5.4，100 Hz，固件版本字段仍为 0.2.0。用应用 SHA-256、Schema 和日志区分版本。仅更新已核对的 ota_0 应用，沿用原分区、引导器和 otadata。测试只写 probe_test 命名空间，不擦除正式快照或 history。

### 构建

沿用下文正式和测试构建命令，另在禁用 CSI 的独立 sdkconfig 和长测目录构建。四个目录都执行 idf.py size 和 python tests/check_layout.py，全部通过。

| 目录 | size 字节 | bin 字节 | 4 MiB 槽余量 |
|---|---:|---:|---:|
| build-pr2 | 1315366 | 1315472 | 2878832 |
| build-pr2-test | 1386536 | 1386640 | 2807664 |
| build-pr2-no-csi | 1384894 | 1385008 | 2809296 |
| build-pr2-soak | 1386538 | 1386640 | 2807664 |

正式镜像比上一版增加 18,336 字节，测试镜像增加 38,416 字节。主要变化是监管表、解析、统计、控制、订阅逻辑及板上测试。主机在 MSVC 14.51 x64 Developer Shell 下执行以下检查。复现时把证据目录中的日志替换成自己的串口文件。

```sh
python tests/check_parsers.py
python tests/regulatory.py
python tests/check_verdicts.py docs/evidence/pr2/v4/test.log
python tests/check_monitor.py docs/evidence/pr2/v4/test.log --expect beacon24 --expect beacon5 --expect csi --expect csi-filter --expect ble --expect ext --peer docs/evidence/pr2/v4/peer.log
python tests/check_monitor.py docs/evidence/pr2/v4/soak.log --soak --expect beacon24 --expect beacon5 --expect csi --expect ble
python tests/check_monitor.py docs/evidence/pr2/v4/no-csi.log --expect beacon24 --expect beacon5 --expect ble
```

- ASan 对三个解析器各运行 100,000 个精确长度输入，包含逐字节截断、多 Service Data、HT/VHT/HE IE 与传统速率估算断言，通过。重新生成监管表与仓库版本一致。
- 判定脚本负对照通过。将六类观测分别置零，未要求的信号源显示 BLOCKED，显式要求则失败。四个故障样本覆盖关键统计丢失、信道缺测、驱动错误和测试失败。临时副本只用于验证脚本。
- C5 在 MANUAL 启动中进行合成输入和驱动替身测试。10000 次仲裁、提前退出、启动失败、停止失败保留所有权、4 秒超时和迟到完成隔离、恢复旧计划及恢复失败均通过。故障注入中的 ESP_FAIL 属预期。跨队列先入新帧、后入旧 ED 和丢包通知，核对两个窗口的逐项计数与过滤前活动，实际监听时间相加严格为 1200000 μs。另覆盖读者预算、溢出策略、隐私清理、BLE 分片、v1–v3 兼容与预设。软件重启后才开始真实测量。
- 旧版故障注入、时区、启动模式和 RF Gate 回归通过。配置各字段最大长度之和为 3704 字节，NVS 另实写并读回含 NUL 的 3951 字节越界样本，验证拒绝加载且不覆盖。该容量验证与真实掉电原子性试验不同。
- 正式 ELF 的 nm 检查显示接收入口 4080227a、ED 入口 4080233a、send_short 408021ee、入队 40811212、时间源 408002e8、释放包装 40815d10 和释放实现 4081624a 均在内部 RAM，ingress 在 408268fc。ISR 队列使用内部 RAM，任务队列才使用 PSRAM。实际 Flash 擦写与连续 MAC RX 并发压力未运行。

### 双板 BLE

S3 COM3 重新读取 [0, 0x90000) 共 589824 字节作为独立备份。用 tests/s3 的 sdkconfig.defaults 和 extended.defaults 构建，使用 tests/peer 的 PEER_EXTENDED 选项接收。烧录仅限已备份的 S3 范围和 C5 应用槽。测试后恢复本次 S3 备份并通过 esptool verify_flash 摘要比对。原镜像只留本地。此项在最后调整独占 Wi-Fi 续约、采样窗口输出与补充测试前执行，BLE 驱动和重组器此后未改变。

```powershell
idf.py -C tests/s3 -B "$PWD/build-s3-ext" -DSDKCONFIG="$PWD/build-s3-ext/sdkconfig" "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;extended.defaults" build
idf.py -C tests/peer -B "$PWD/build-peer" -DSDKCONFIG="$PWD/build-peer/sdkconfig" -DPEER_EXTENDED=ON build
```

| 条件 | 目标广播 | 目标响应 |
|---|---:|---:|
| 被动 FFF0 / FFFF | 35 | 0 |
| 主动 FFF0 / FFFF | 31 | 24 |
| 主动错误 UUID | 0 | 0 |
| 主动错误厂商 | 0 | 0 |
| 返回被动 | 34 | 0 |

另一个实例每 200 ms 发 SID 3、268 字节的 1M 扩展广播，第 260 字节起含完整名称字段。C5 在 4.5 秒内收到 10 条满足 UUID、SID、长度和末尾名称检查的完整广播，统计 20 个非终结报告，重组损失 0。未验证 Coded PHY 的独立信号源。

### 射频环境和限制

真实监测使用世界区域 01（配置 00），Wi-Fi 仅管理帧，信道 1、6、11、36、40、44、48 各 170 ms，CSI 摘要 10 Hz，BLE 扩展被动 500 ms，802.15.4 RX 100 ms 和 ED 1024 μs 各走 11、15、20、25。轮询目标与统计周期均设为 2 秒。地址隐藏。快读者 96 条，慢读者 16 条且故意不消费。随后暂停、重配、权重与自动选台、恢复、停止，并分别测试 DFS、独占固定信道与掩码切换。

短测的第 10 秒快照包含 164 / 7 条双频 Beacon、111 条 BLE、14 条 CSI 发布及 20 条 ED。独占信道 11 时 CSI 只允许信道 1，实际增加过滤且没有新发布。DFS 52、56、60、64 设置、读回和混杂启动均成功，短测没有收到 DFS 帧。一次较早的无 CSI 调试捕获在信道 60 看到两个入口帧，缺少受控 AP，不能证明每个 DFS 信道的解码能力。世界区域排除 100–144，未更改国家绕过限制。独立 AP 扫描未实现。

802.15.4 实际 MAC RX 仍为 BLOCKED。S3 不具备对应射频。复测需独立节点在 11、15、20、25 中选一信道，以已知 PAN、源地址和帧计数发送正常测试流量。比较匹配与不匹配过滤、RSSI/LQI、丢包和 release_errors，持续接收超过驱动缓冲池容量后确认仍可收包。运行检查时加 --require-mac。无空口抓包仪确认自动 ACK，当前依据是 SDK 混杂实现与状态回读。ED 样本不能替代 MAC RX 测试。

### 最终综合长测

[原始串口日志](evidence/pr2/v4/soak.log) 的无线阶段 1810 秒，检查点 RUN_ID 为 5d08024ecd4adcf3。首轮开发中发现配置对象扩展导致测试栈保护故障，已把测试快照、文本缓冲和计数表移至 PSRAM。一次中途结束的调试运行未计入结果。修正固定信道续约和空窗后，从头执行本轮，检查脚本通过。

| 第 1800 秒快照 | 窗口启动 | 已观测时间 μs | 驱动报告 | 入口丢弃 |
|---|---:|---:|---:|---:|
| Wi-Fi | 5040 | 890523080 | 44162 | 1 |
| BLE | 901 | 455166512 | 34471 | 0 |
| MAC RX | 3600 | 390418143 | 0 | 0 |
| ED | 3600 | 4062527 | 3600 | 0 |

此快照中双频 Beacon 为 36339 / 1238，BLE 发布 19036（含扩展 502），CSI 有效 21800、无效 0、过滤 36、限频 19000、发布 2764。统计 900 窗，四项启动和停止错误、超时均为 0。stale=80 是隔离的过期或非当前通道回调，unassigned=0。普通、短帧和 CSI 入口采样峰值 24 / 1 / 1。快读者峰值 59 / 96，丢弃 0。故意不消费的慢读者丢弃 179484。没有异常重启、死锁或持续内存下降迹象。测试设计中的软件重启发生在测量前。

结束时已收到的信道记录如下，时间取微秒累计值。汇总不包含暂停后尚未读取的尾窗。ED 每个信道 905 样本。后续独立 DFS 验证中信道 60 收到两个入口帧，52、56、64 为零，四者调谐成功。固定信道 11 验证连续监听期间切换次数不变，CSI 累计过滤增加至 157。

| Wi-Fi 信道 | 1 | 6 | 11 | 36 | 40 | 44 | 48 |
|---|---:|---:|---:|---:|---:|---:|---:|
| listen_us | 127499472 | 128108916 | 128172864 | 126803031 | 127964281 | 128465391 | 128454829 |
| frames | 15068 | 4629 | 22095 | 2446 | 24 | 39 | 49 |

内部堆历史最低从旧长测 35360 B 增至 58284 B，增加 22924 B。内部最大连续块采样最低 40960 B。PSRAM 空闲量从 8167244 B 降至 7079340 B，最大连续块 7077888 B。池 1081640 B，读者数据区 171136 B。解析与调度任务剩余栈最低分别为 4576 / 4480 B。比较包含测试程序本身的内存变化，不能据此保证后续网络栈和存储同时运行时的余量。

无 CSI 固件运行至 POWER_CYCLE_REQUIRED（d89f5174bba2f03a）。等待期间未检测到 USB 断开，无匹配上电日志，本轮物理冷启动为 NOT RUN。随后仅写回 C5 的 ota_0 正式应用，esptool 哈希校验通过。[正式启动日志](evidence/pr2/v4/production.log) 显示 Schema 4、mode=0、state=1、phase=0、owner=0。此复位不计为断电验证。[原始日志及本地构建镜像 SHA-256](evidence/pr2/v4/SHA256SUMS)。

## 原始 Schema v3 验证归档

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

## 第三轮合并前回归（基线 f9bc535）

ESP-IDF v5.5.4，Windows，COM6 的 ESP32-C5HR8 rev 1.2，16 MiB Flash 和 8 MiB PSRAM。仅写 OTA0 应用地址 0x20000，测试使用 probe_test。分区、配置 Schema 5 和事件 Schema 3 均未变。下列日志存放于 [review3](evidence/pr2/review3/)，按 SHA256SUMS 校验。

| 镜像 | 字节 | 较基线增加 | 4 MiB 槽 |
|---|---:|---:|---|
| 正式 | 1324944 | 1520 | PASS |
| 测试 | 1413760 | 8704 | PASS |
| 长测 | 1413760 | 8704 | PASS |
| 关闭 CSI 的测试 | 1412064 | 8688 | PASS |

在已有对应配置的构建目录执行以下命令。MSVC ASan 使用 vcvars64 环境。

```sh
idf.py -B build-pr2 build
idf.py -B build-pr2-test build
idf.py -B build-pr2-no-csi build
idf.py -B build-pr2-soak build
python tests/check_layout.py build-pr2
python tests/check_layout.py build-pr2-test
python tests/check_layout.py build-pr2-no-csi
python tests/check_layout.py build-pr2-soak
python tests/check_parsers.py
python tests/check_monitor.py build/r3final.log --review3 --expect beacon24 --expect beacon5 --expect ble --expect csi
python tests/check_monitor.py build/r3soak.log --review3 --soak --expect beacon24 --expect beacon5 --expect ble --expect csi
```

- 开发中 r3a、r3b 均 FAIL，新增回归的两处主任务深栈路径触发栈保护。恢复测试复用 PSRAM 配置，单元测试配置改用有界 PSRAM 临时对象。保留两次失败日志。r3final 短测 PASS，12 秒内收到 80 条信道报告。ASan 每种解析器 100000 个精确长度输入 PASS。
- 板上 PR1 启动、配置迁移、4322 B 快照、回滚和 RF Gate 通过。MANUAL 阶段使用替身验证提交前取消、提交后等待、并发加载与写入、选择键和选中 Blob 重载、保存事件次数、重复和错误 ID、revision、停止重试。ED 测试模拟超时无终结、跨重启扫描隔离、BLE 继续、迟到成功和失败、失败无能量样本。此处测试扫描任务重启，未重启芯片。真实 SDK 内部故障 NOT RUN。
- 确定性回归包含 29.98 / 30 / 30.02 秒边界，两窗各 20000 us 不确定，第二次结算不重复累计。交换局部丢失位置并注入全局损失，检查各通道和汇总。零代号、过期代号和迟到丢弃通知均拒收。AP 合并测试覆盖名称发现、接收参数波动、负载、截断、安全、主信道和带宽。
- r3soak 综合监测 1810 秒 PASS。1800 秒快照中，双频 Beacon 37351 / 2236，BLE 21887（扩展 1007），CSI 有效 23830、无效 1、发布 2749，ED 3600，统计窗 900。Wi-Fi 入口 51102，丢弃 514，其余三路无线调度项入口丢弃均为零。BLE 解析失败 3，stale 139，入口 unassigned 计数 0。没有驱动启停错误、超时或异常重启。
- 16 个监测项共消费 14464 条信道记录，其中 70 条时间不确定，已检查不确定标志、时长上限和速率 NaN。快读者峰值 96/96，丢弃 98，OBS_STATS 和 OBS_CHANNEL 均零丢失。故意阻塞的慢读者丢弃 191367。PR3 应单独订阅统计并按写入停顿留余量。入口与投递损失均不可忽略。
- 长测内部堆历史最低 59220 B（较上轮增加 64 B），PSRAM 最低 6754700 B（减少 16 B）。最大连续块采样最低分别为 43008 和 6684672 B。解析和调度栈最低余量 4448 / 3264 B。上述差异受流量影响。
- DFS 52、56、60、64 调谐成功，60 有 4 帧，受控 AP 逐信道解码 NOT RUN。无独立发送节点，802.15.4 MAC RX BLOCKED。沿用上轮已提交配置配对冷启动证据，选择键与 CRC 持久化流程未变。本轮没有执行物理断电，写入中途断电 NOT RUN。独立 AP 扫描仍留给 PR4。
- 无 CSI 镜像执行 `python tests/check_monitor.py build/r3nocsi.log --review3` PASS，确认 CAP_NO_BUILD 和配置拒绝，12 秒短测通过。最终使用 `python -m esptool --chip esp32c5 -p COM6 -b 921600 write_flash 0x20000 build-pr2/rf_probe.bin` 恢复正式固件并校验写入，r3production 记录 mode=0、state=1、phase=0、owner=0、beacon=off。
