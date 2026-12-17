# PR3 验证记录

2026-12-16，基线 e92e05f49c152a3bf27281e11e5736eca93d31c3。ESP-IDF v5.5.4，目标 esp32c5。正式、PR1/2 测试、无 CSI 测试和两个历史测试入口均使用原分区表。镜像大小、SHA-256 及两个 OTA 槽余量见 [layout.txt](evidence/pr3/layout.txt)。无 CSI 复用 build/no-csi-sdkconfig，确认 CONFIG_ESP_WIFI_CSI_ENABLED 关闭。未修改 sdkconfig.defaults。检查了本地 v5.5.4 esp_flash_api.c 的内部缓冲判定、显式 PSRAM 分配模式与 40 MHz Quad 设置。没有据此假定擦写期间射频无停顿。

## 复现

在 IDF 环境分别使用独立构建目录。Windows 主机 C 测试使用 Visual Studio 18 Build Tools x64 开发环境和 AddressSanitizer。工具不需要在线服务。

```sh
python tests/check_history.py
python tests/check_parsers.py
idf.py -B build-pr2 -DSDKCONFIG=build-pr2/sdkconfig -DPROBE_TEST=OFF build
idf.py -B build-pr2-test -DSDKCONFIG=build-pr2-test/sdkconfig -DPROBE_TEST=ON -DPROBE_SOAK=OFF build
idf.py -B build-pr2-no-csi -DSDKCONFIG=build/no-csi-sdkconfig -DPROBE_TEST=ON build
idf.py -B build-pr2-soak -DSDKCONFIG=build-pr2-soak/sdkconfig -DPROBE_TEST=OFF -DPROBE_HISTORY_TEST=ON build
idf.py -B build-pr3-verify -DSDKCONFIG=build-pr3-verify/sdkconfig -DPROBE_TEST=OFF -DPROBE_HISTORY_TEST=ON -DPROBE_HISTORY_VERIFY=ON build
python tests/check_layout.py build-pr2
python tests/check_history_device.py docs/evidence/pr3/soak.log
python tools/history_decode.py --log docs/evidence/pr3/soak.log
```

**硬件测试入口会写入实际 history 分区。** 限已备份、可擦除的隔离测试板，不能在用户数据上运行。history_device 使用 pr3_test 命名空间，需空白分区或上次隔离压力测试留下的已启用配置。测试完成后再运行 history_verify。原有回归使用 probe_test。实测 COM6 为 ESP32-C5HR8 v1.2，48 MHz，16 MiB Flash，8 MiB PSRAM，原生 USB Serial/JTAG。未据此推断模组丝印或天线型号。已备份全片，首次读取的分区表与构建一致，history 8257536 字节全 FF。另一块板没有烧录。

## 主机 PASS

[输出](evidence/pr3/host.txt) 对实际 C 编解码器、缓存、合并、控制日志和分区算法运行。NOR 替身仅允许 1 写至 0，检查页边界，注入读失败、编程中断、提交标志中断、擦除失败和读回失败。逐项比较重挂载后的 ID、序号、值、缺失区间和替代项。独立模型用固定宽度 ED、12 KiB 配额，核对 10020 次追加、15 次重新挂载。还覆盖 CRC、未知版本、异常长度、未知分区、尾损坏、中间损坏、最新记录清理、保护区间、控制槽轮换、ACK 乱序、慢读者、过滤、软硬配额、预留、限写、时间回拨、分阶段丢失和聚合数值。

12 类合成事件分别测试无压缩和按收益压缩。独立 Python 解码器对比 HR3、CBOR、JSON Lines 与 CSV 的逐条内容。配置 v1–v5 迁移和全部预设往返通过，字段上界 6281 B 含 NUL，小于 8192 B。解析器回归每个解析器 100000 个精确长度输入。故障注入不能替代真实物理断电。

## C5 连续压力测试 PASS

[原始日志](evidence/pr3/soak.log) 对应 0.3.0 长测构建，ELF 前缀 232f7f74c。之前的 64 KiB 压测过早淘汰源段，初次 256 KiB 测试中反向过滤遍历出现缓存丢失。调整为按跨度切段、近期 ID 提示、占用段目录和有限分页后从头运行。最终长测使用已经包含前两次试验记录的同一隔离代次。窗口 2 秒，提交周期 1 秒，256 KiB 逻辑配额，过期后按最旧顺序淘汰，10 秒后合并跨度不超过 20 秒的旧统计。限制普通状态速率，采集 BLE 详情和 ED。10 秒处暂停、flush 并恢复。每 5 秒反向查询并轮换四种导出格式。

|实测项|结果|
|---|---|
|连续运行|1810 秒，最高 ID 17943 → 48934，共 30991 次提交含 1521 次降采样。停采后 flush 到 48959，软件重启代次和最高 ID 一致，关闭记录后读到 48957|
|收件及质量|Wi-Fi 47499、BLE 48361、ED 3620。904 个综合窗口中 94 个不完整。统计、信道、BLE 的订阅、缓存、写入丢失均为 0。匹配序号的 287 次比较核对 Wi-Fi 接收数及窗口起点|
|字节与寿命|原记录计费 4623448 B，平均 156.89 B/条，含对齐和提交开销。编程 4787637 B，均速 2645 B/s，峰值约 7210 B/s，累计擦除 8785920 B。256 KiB 按原记录速率约 102 秒，7996 KiB 同负载约 53 分钟，未计段尾、保护和降采样收益，不能当作保证|
|内存|历史分配统计 1954640 B，缓存峰值 79488 B。内部堆最低 56384 B，PSRAM 最低 5100564 B。历史、解析、调度任务最小剩余栈分别为 4156、4456、2744 B|
|独立解码|记录 18008 的 HR3 共 289 B，原体 1441 B，Wi-Fi received=43，UTC 缺失。导出回调累计 216167 B|

## C5 集成对照 PASS

[对照日志](evidence/pr3/verify.log) 使用长测后新增的订阅替换、游标绑定、软配额、限写检查和分段 flush 代码。此版未重复完整 1810 秒。两阶段各采集 30 秒。关闭记录时 14 窗、1 窗不完整，Wi-Fi 有效监听 13.446 秒，双频 566/55 帧，BLE 635，ED 56。开启时 15 窗、0 窗不完整，监听 14.132 秒，双频 763/70，BLE 758，ED 60。信号环境未受控，不能由此推断开关记录改善质量。快速读者均无丢弃，故意阻塞的独立读者分别丢弃 696 和 761 条。内部空闲均为 60600 B，外部空闲 6194572 / 5131912 B。历史分配 1954888 B，474 槽。94 条统计中 85 条合并多窗。

关闭记录后遍历 2461 条，模拟两个客户端累计 ACK。重启验证 ID 49409 的保护及 ACK，保护中清理跳过，解除后预览和清理一致，续读返回对应缺口。这里仅验证本机 ACK 语义，未连接外部持久化客户端。


## PR1 / PR2 目标回归

首次运行在模式 4 后触发 [栈保护](evidence/pr3/stack-failure.log)。将健康周期配置读取放入单独函数，同时让偏好测试复用 PSRAM 快照。主任务仍为 16384 B。重新编译正式、测试、无 CSI 镜像，复跑测试镜像，见 [原始记录](evidence/pr3/regression.log) 和 [检查输出](evidence/pr3/monitor.txt)。使用 `python tests/check_monitor.py docs/evidence/pr3/regression.log --review3`。目标端最大文本计算 6281 B，实际 NVS Blob 往返 5236 B。启动模式、RF Gate、NVS 故障、解析器、仲裁、测量、超时取消、异步应用、回滚、两个外部订阅者同时在线时的读者替换、RAM 缓存和隐私清理通过。回归到 POWER_CYCLE_REQUIRED 为止。

## 边界与未验证项

* NOT RUN 真正物理断电、写擦期间拔电、冷热循环、长期磨损、所有容量组合的实机测试。C5 软件重启、USB 复位和内存后端注入分别记录。无 CSI 仅构建及分区检查。
* BLOCKED 本次没有独立的 802.15.4 MAC 发射源，收到 ED 样本不能证明 MAC 收帧。没有外部持久化客户端、可信 RTC/NTP 授时或原始空口帧验证。
* [优化前的压力日志](evidence/pr3/pressure-before.log) 保留反向过滤导致的信道缓存丢失。最终长测验证了优化后的该工作负载。其他策略，尤其高频 IQ、混合大量受保护段或长时间擦除，仍可能丢失。每段最多 32 条，实际可利用容量受记录大小和分组影响。仅一级降采样，不能合并不连续段。未启动新会话时不能按离线时长推断跨重启过期。PSRAM 数据及运行诊断断电丢失。
* 版本差异按测试范围区分。长测后完成的接口与事务调整由主机和短时实机覆盖。主栈修复后复跑 PR1/2 和构建，未再次跑满 1810 秒。


测试结束后再次按芯片身份和 HM3 代次核对目标，清空起初为全 FF 的测试 history 区，写回原 ota_0 4 MiB 备份，esptool 哈希校验通过。板上恢复 0.2.0 原应用。未整区恢复或擦除 NVS，测试命名空间内仍可能有测试状态。原始备份仅留在本机忽略目录，未加入仓库。


## PR #3 可靠性修复复验

基线 cb757e9，最终测试源码 43584e0ffd546d0fc5227243d42ce5abd96aab99。ESP-IDF v5.5.4，C5HR8 v1.2，COM6。以下为本轮结果，以上保留原始证据。参见 [五个镜像与 SHA-256](evidence/pr3/reliability/images.txt) 和 [主机测试](evidence/pr3/reliability/host.txt)。正式、PR1/2 测试、无 CSI、压力、集成镜像依次为 1373616、1467328、1465632、1388960、1384144 B，布局检查均通过。无 CSI 仅构建。

* 主机 MSVC ASan 运行 check_history.py、check_parsers.py。增加头部和提交字逐字节中断、实际改变 NOR 内容的 0/25/50/75/100% 擦除中断、恢复中再次擦除或编程失败、控制页轮换标志、删除字、HM3 v1 兼容、同页重用及误重放。独立按中断点核对原件或替代项、保护、ACK、最高 ID、代次及继续追加。另覆盖接收后指纹、拒收重试、累计快照、投递增量、停止后排空、物理满盘、禁止后台清理、封存保护、维护预算、百万 token 缺口和四种导出中途取消重试。
* [轮换设计调整前的阶段日志](evidence/pr3/reliability/rotation-precheck.log) 主动中止，镜像 SHA-256 为 3b6a4ac33c316a7b5dc84e5beddd19eeec4bc33696e854f04ab05bf5be25e547。bbe86d2 的 [首次完整运行](evidence/pr3/reliability/empty-migration-failure.log) 在 1810 秒和重启追加之后未通过空缓存迁移断言，见第 91 行失败。对应 [此前构建](evidence/pr3/reliability/layout.txt)。修复空实例继承旧 token 上界，并将连续缺口合并后，重新从头运行。
* [最终串口日志](evidence/pr3/reliability/soak.log) 的 ELF 前缀 d118a0630，镜像 SHA-256 为 1a630d221b86b530355312c350390d4ecbe75344b94b2cdbaf9458ece450eb06。[检查结果](evidence/pr3/reliability/soak.txt) 可用 `python tests/check_history_device.py docs/evidence/pr3/reliability/soak.log --reliability` 复现。继承前一次的隔离测试数据，未混入生产历史。

|最终工作负载|实测|
|---|---|
|256 KiB 压力，1810 秒|ID 37025 → 67141，30116 次提交含 1521 次降采样。最旧 ID 推进到 63145。停采后 flush 至 67166，软件重启确认代次和高水位，读回统计 67165。每 5 秒检查配额与进度，217 次同序号内容比对，导出 215844 B。|
|质量|Wi-Fi 44415、BLE 53760、ED 3619。904 窗中 111 窗采样不完整。统计、信道、BLE 各自的订阅、缓存、写入丢失报告均为零。未据此推断其他类型零损失。|
|资源|存储分配 1954912 B，缓存峰值 94392 B。最低内部堆 56100 B，PSRAM 5100252 B。历史、解析、无线任务最小剩余栈分别为 4076、4456、3032 B。未见崩溃、持续下降或死锁。|
|写入|原记录计费 4499492 B，平均 157.35 B，2485.91 B/s。分区编程 5231920 B，2890.56 B/s，擦除 9412608 B 共 2298 页。原记录速率下 256 KiB 约 105 秒，7996 KiB 约 55 分钟。|
|重启后 LONG_TERM|统计 30 秒，运行 95 秒，地址隐藏，关闭名称及声明中的私有字段。新增 432 条，至 67598。计费 67416 B，平均 156.06 B，709.64 B/s。编程 65047 B，684.71 B/s，擦除 0。按 7996 KiB 约 3.21 小时。样本含启动及停采尾窗，未计保护、段尾及未来回收，不能外推长期磨损。|
|事务|设备名、日志等级和仅保存的上报周期修改、重复保存、重载、强制预检资源不足后，缓存游标仍有效且待提交 3312 B。先捕获旧代次，再换计划并递交 STOP，过期命令被拒绝，有效代次成功停采。空迁移首个 token 为 1，隐私切换清理 2 项，旧游标失效。|

相较最初 PR3 的同类负载，分区编程均速从 2645.10 升至 2890.56 B/s（约 +9.3%），编程量与原记录计费量比从 1.036 升至 1.163，擦除页数从 2145 升至 2298。新增的回收快照和轮换标志占用写入及控制页，换取可重放的擦除授权。以上是分区 API 统计，不能测得芯片内部写放大。原测试和本次初始存量及无线环境不同，不由帧数或不完整窗数变化推断性能因果。

[集成对照](evidence/pr3/reliability/verify.log) 关闭和开启记录各 30 秒，均收到双频 Wi-Fi、BLE 和 ED。关闭时双频帧数 668/77，BLE 880，ED 56，14 窗中 1 窗不完整。开启时分别为 552/49、814、56，14 窗中 2 窗不完整。快速订阅者均未丢弃，故意阻塞的独立订阅分别丢弃 944 和 874 项。94 条统计中 85 条跨窗合并，遍历 2825 条。模拟两位客户端累计 ACK 至 67945，软件重启验证保护，解除后清理并返回对应缺口。

[PR1/2 板端回归](evidence/pr3/reliability/regression.log) 和 [检查输出](evidence/pr3/reliability/monitor.txt) 通过至 POWER_CYCLE_REQUIRED，包括启动模式、RF Gate、NVS 回滚、命令取消和异步完成、双频、CSI、BLE、ED 和独立订阅测试。复现用 `python tests/check_monitor.py docs/evidence/pr3/reliability/regression.log --review3`。本轮实际编程或擦除期间物理断电、冷启动确认和长期磨损均为 NOT RUN，无可控断电装置。独立 802.15.4 MAC 接收为 BLOCKED，未观察到所需信号。窗口采样、重启和模拟中断不替代这些测试。

试验前完整备份 16 MiB，确认 history 原为全 FF。结束核对设备和 256 个控制快照的 CRC、代次，擦除隔离测试 history 并写回原 ota_0 全部 4 MiB，esptool 校验通过。未擦除 NVS，pr3_test 与 probe_test 可能保留测试状态。未改动另一块板。原始备份不随仓库分发。证据校验见 [SHA256SUMS](evidence/pr3/reliability/SHA256SUMS)。

## PR3 收尾复验

原长测源码 43584e0 和原始证据保留。本轮 COM6 为 ESP32-C5HR8 v1.2，IDF v5.5.4。压力镜像来自 2d88f8f，ELF 前缀 8e0ea97b9。后续 bd66b66 在生产代码仅调整只读状态 writable 的清零位置，避免累加扇区尾部后显示正数，另改测试和验证镜像链接选项。未更改正常写入、恢复和并发路径。最终正式、PR1/2、无 CSI 和集成镜像均包含该诊断调整。见 [分区、字节与 SHA-256](evidence/pr3/close/images.txt)。各固件均小于 4 MiB，布局不变。PR1/2 本轮仅构建，前次目标测试证据不作此次运行结果。

### 可重复主机输入

[MSVC ASan 输出](evidence/pr3/close/host.txt) 对应 python tests/check_history.py 和 python tests/check_parsers.py。覆盖配置 v1–5、预设往返、12 类编解码、四种导出、最新及较旧控制快照 CRC、两区读失败、局部抢救和游标、写擦中断矩阵、停止状态机及变化补偿。控制繁忙、提交取消和异步失败由状态机注入，未在实机逐一制造这些调度故障。

600 秒合成输入，每隔 30 秒各一条综合、信道、BLE、AP、ED 和状态，共 120 条。各组统计都覆盖原始 40 条统计输入。未触发 Hz 限速。下表的占用含对齐与提交/删除字，按 7996 KiB 除以生成速率估算，未计页尾、配额、淘汰和后续降采样。

|预设|按上述顺序保存数|按类型主动过滤数|统计 HR3 B|总 HR3 B|占用 B|分区编程 B|占用 B/s|估算 h|
|---|---|---|---:|---:|---:|---:|---:|---:|
|LONG_TERM|20/20/20/20/0/20|0/0/0/0/20/0|4463|8773|9668|9429|16.11|141.15|
|STORAGE_BALANCED|20/20/20/20/20/20|0/0/0/0/0/0|4463|10143|11228|10879|18.71|121.54|
|STATS_ONLY|5/5/0/0/0/20|0/0/20/20/20/0|1180|2530|2804|2906|4.67|486.68|

模拟 NOR 用 6100 个单窗页施压，独立计数与诊断一致。数据区编程 881673 B、擦除 6074 次，各扇区 3–4 次。控制区编程 1582408 B、擦除 364 次，各扇区 22–23 次，其中回收授权及完成 1579240 B，轮换标记 2912 B。该极端负载下控制区每扇区平均擦除约为数据区的 7.5 倍。两区内部轮换均匀，未削弱 HM3 授权以换取写入量下降。另核对 ACK 重发、保护、删除和恢复完成字计费。

### 实机

[压力原始日志](evidence/pr3/close/soak.log) 及 [检查结果](evidence/pr3/close/soak.txt) 可用 python tests/check_history_device.py docs/evidence/pr3/close/soak.log --reliability 复现。256 KiB 配额下持续 1810 秒，30486 次提交，1522 次降采样，2133 次擦除，生成 2521.82 B/s，编程 2905.43 B/s，比上轮 2890.56 B/s 高约 0.5%。原记录平均占用 157.59 B。904 窗中 140 窗采样不完整，综合、信道和 BLE 投递、缓存、写入损失计数为零。内部堆最低 47724 B，PSRAM 最低 5098380 B，存储任务栈最低余量 4016 B，历史分配 1956528 B，缓存峰值 52992 B。内部堆低于上一轮 56100 B，需要继续关注。无线环境非受控。

停止和最终 flush 后高水位 30505，控制区编程 527644 B（回收 526500、轮换 888），擦除 111 次，数据区编程 4735660 B，擦除 2025 次。软件重启恢复相同代次和高水位，读取 ID 30503，继续写入。配置复用、申请失败保留缓存、隐私切换清理、旧计划拒绝和 RAM 满实际 STOP 通过。另启用 5 秒全量快照并取消类型 Hz 上限，65 秒内检查 AP 616 条、BLE 491 条。去重后补偿命中由主机确定性输入验证，实机未隔离计数。

|实机预设|时长 s|提交数|生成 B|编程 B|平均占用 B|占用 B/s|估算 h|
|---|---:|---:|---:|---:|---:|---:|---:|
|LONG_TERM|95|434|67896|65518|156.44|714.69|3.18|
|STATS_ONLY|250|309|41672|39986|134.86|166.69|13.64|

两个窗口试验分别覆盖三个 30 秒周期和两个 120 秒保存周期，含停扫尾窗。未同步时钟不影响按 ID 读取。真实信道数量、状态事件和周边设备会改变负载，未实测保存满上述小时数。

### 集成与隔离恢复

[首次失败](evidence/pr3/close/verify-first-failure.log) 在连续性检查遇到非记录结果。上轮压力、预设与快照已留下大量历史，[复查](evidence/pr3/close/verify-alignment-failure.log) 显示 524288 B 配额中占用 522844 B，实有多个缺口，符合按优先级淘汰的行为。调整试验预算时首次未按 4096 B 对齐，配置被拒绝。最终测试在已有历史向上对齐后另留 512 KiB，保留新记录连续性断言及独立满容量测试。

[最终集成](evidence/pr3/close/verify.log) 使用 bd66b66，ELF 前缀 f651a2b15。测试链接包装器模拟提交前临时拒绝，切换存储实例后过期请求未停扫。再次触发 Flash 满后，前两次拒绝，第三次走真实调度器，ticket 8 为 FINISHED、返回 ESP_OK、无线状态 MON_IDLE。开启和关闭记录各 30 秒，双频、BLE、ED 均有观测。快读零丢弃，阻塞订阅者分别丢弃 931 和 1025 条。94 条统计及信道记录中 85 条跨窗。完整遍历 3539 条，双模拟客户端确认至 34280，软件重启后验证保护、解除、删除与精确缺口。

本轮先备份 16 MiB，确认原历史全 FF。结束时核对同一 C5、254 个非空控制槽的 CRC 和隔离代次，清除隔离测试历史，写回原 4 MiB ota_0 并通过 esptool 哈希验证。未清空 NVS，测试命名空间可能保留状态。未改动 S3。实物断电、冷启动和长期磨损 NOT RUN，独立 802.15.4 MAC 信号源 BLOCKED。见 [校验清单](evidence/pr3/close/SHA256SUMS)。


## Schema 7 最终验收

本轮固件源码 [f6225e5](https://github.com/787x/ESP32-RF-Probe/commit/f6225e5f1ee5ceb6ccab02396a545cd3c51fd812)。后续补充主机测试、Python 解码及验收脚本、API 注释和文档，无固件行为差异。[构建清单](evidence/pr3/final7/images.txt) 中各目录依次给出分区检查、BIN 和 ELF 的 SHA-256。IDF v5.5.4 正式应用 1376784 B，PR1/2 测试 1472000 B，无 CSI 1470320 B，压力 1395504 B，集成 1397280 B。未更改分区或 Kconfig。原 2d88f8f 的 1810 秒压力记录证明此前的日志写入、回收、重放和并发读取表现。本轮只调整信号解释、缓存内设备巡检及配置，未改 HR3/HM3、无线调度和提交协议，未重新执行 1810 秒长测。

### 复现

```powershell
python tests/check_history.py
python tests/check_parsers.py
python tests/check_history_device.py docs/evidence/pr3/close/soak.log --closeout
python tests/check_history_device.py docs/evidence/pr3/final7/verify.log --target
python tests/check_monitor.py docs/evidence/pr3/final7/regression.log --review3
```

[主机 ASan](evidence/pr3/final7/host.txt) 验证所有类型的瞬时信号预期、旧快照、新快照、CSI 三种详细度、0 与 127，以及四种导出。测试用可控时钟和设备表替身驱动与固件共用的 h_snapshots。覆盖单侧和双侧限速、空槽、禁用类型、超期、冲突、元数据淘汰、写入放弃、重试失败不续期、RAM 轮转和删除。保留原故障注入和持久化参考模型。配置文本上界 6349 B（含结束符），PROBE_TEXT_MAX 仍为 8192 B。

[旧日志收尾复验](evidence/pr3/final7/closeout.txt) 固定 2d88f8f 原始日志哈希与 ELF 前缀。旧日志的最终总编程和擦除量只在固件内断言，脚本用归档值 5263304 B 和 2136 页交叉检查，STOP PASS 在固件内已核验实际停扫。新压力固件另打印 totals、result、scanning，且要求 AP 和 BLE 都有样本。9 个反例验证关键字段缺失、零值、终态和写擦计数错误均被对应语义检查拒绝。旧 --reliability 模式继续可用。新日志需附 --build 构建目录和 --source 源码提交，核对串口 ELF 前缀与镜像内 ELF 摘要，源码参数由构建者提供。已归档两份原始日志可按固定哈希离线核验。

### 实机结果

仅使用已备份的 COM6 ESP32-C5HR8 v1.2。启用 PROBE_HISTORY_TEST 和 PROBE_HISTORY_VERIFY，空白隔离分区启动时先执行新测试，已有压力历史仍可运行原集成流程。[实机日志](evidence/pr3/final7/verify.log) 与 [检查结果](evidence/pr3/final7/target.txt) 对应 ELF 0a64a0f08。

- AP/BLE 各限 6 Hz，snapshot_s=2，补偿间隔 1 秒、期限 8 秒，启用 BLE 去重和地址启动期散列。30 秒时两表各完成 9 轮，周期快照分别持久化 20 和 17 条（约 0.67 和 0.57 条/秒）。补偿入池 34 条、提交 31 条、待补偿 12 键、过期 41 次、替换 94 次、延后 1504 次。延后按槽或入池失败计，不能当成丢失设备数。真实环境出现明显冲突，不能保证所有声明都能补回。
- 停止并提交后的分区编程量 79432 B，按 30 秒名义采集期约 2648 B/s，含启动、尾窗和诊断。缓存容量 474，峰值 79488 B，分配 1804544 B，内部堆最低 57156 B、PSRAM 最低 5277508 B、存储栈余量 4112 B。同一集成对照设置下总分配由 1956528 增至 1961352 B（+4824 B），无逐帧分配。短测最低水位不可替代长测。
- 实际 CSI 查询和 Binary 导出经 Python 独立 CRC 解码均为 −46 dBm。关闭补偿、改为隐藏地址、保存并重载后再运行 12 秒，补偿无新增、待处理为零，两表周期进度继续推进。80 KiB NVS 实测剩余 1928/2520 entries。后续 Flash STOP 前两次拒绝后真实完成，双频、BLE、ED 对照快读零丢弃，94 条统计中 85 条跨窗，重启核对双 ACK、保护及 ID 961 的删除缺口。
- [PR1/PR2 原始回归](evidence/pr3/final7/regression.log) 与 [自动检查](evidence/pr3/final7/monitor.txt) 通过至 POWER_CYCLE_REQUIRED，覆盖 5298 B Blob 往返、NVS 故障和回滚、RF Gate、异步控制、CSI 及监测。注入的故障信息保留。未独立制造指定真实设备变化，拒收类型与请求期限边界由确定性主机测试验证。
- 前置 16 MiB 备份确认原 history 全 FF。结束核对同一设备、隔离代次和 5 个非空控制快照 CRC，擦除测试历史后写回原 4 MiB ota_0 并通过哈希校验。未擦 NVS，测试命名空间可能保留状态。物理断电、冷启动和长期磨损 NOT RUN，独立 802.15.4 MAC 信号源 BLOCKED。[校验清单](evidence/pr3/final7/SHA256SUMS)。
