# PR3 离线记录与历史服务

目标 ESP32-C5，ESP-IDF v5.5.4。公共 API 见 [history.h](../components/probe/include/history.h)，测量口径沿用 [PR2](PR2_ARCHITECTURE.md)。验证数据见 [PR3_VALIDATION](PR3_VALIDATION.md)。

## 数据路径

1. probe_start 加载 NVS 后在启动监测之前挂载 history。待命和手动模式同样可查历史。首次挂载顺序读取全部 8064 KiB，空白时先生成临时随机代次，首次写入才提交。存储失败保留诊断，不用它替代无线驱动状态。FEATURE_STORAGE 表示记录路径，FEATURE_HISTORY_READ、FEATURE_HISTORY_SYNC 和 FEATURE_HISTORY_EXPORT 单独查询。FEATURE_RAW_FRAMES 为 CAP_NO_BUILD。
2. history.c 使用 readers.c 的共享订阅实现。统计、信道和状态单独使用 DROP_LOW，容量取 min(256, 16 + monitor_estimate.records × (1 + ceil(stall_ms / 统计周期毫秒)))。详细流 DROP_NEW，仅订阅已选类型，容量为 min(256, 8 + floor(各类限速之和 × stall_ms / 1000))，不限速类型按 256 Hz 估算。每路按 monitor_event_t 大小给字节上限，PR2 以所选最大类型对齐分配。硬上限、状态洪峰和超预算停顿均可导致丢失。
3. 内部栈 5120 B、优先级 3 的任务每次休眠一 tick，再通过 monitor_read 先处理至多 256 条统计流和 32 条详细流。统计和原始事件不会进入 Flash 回调。monitor_queue 读投递计数。快照每轮最多读四个 monitor_snapshot 的 AP 或 BLE 槽，只读隐私处理后的内容。快照以最近观测时间为准，reader、sequence、capture 为 0，不能当作新接收。AP 变化依赖 128 个直接映射的声明指纹槽，比较 SSID、信道、带宽、PHY 和主要安全声明，碰撞会影响去重。隐藏地址时保守保留。BLE 按隐私过滤后的地址、地址类型、SID 和响应类别比较声明，排除次数、RSSI 和时间。两者仅在入池成功时更新指纹，限速或满池拒绝允许后续重试。待写项淘汰或放弃时仅使相应最新 token 的基线失效。变化补偿与定期快照共享类型限速，繁忙时会推迟。每条独立解码。
4. history_cache.c 使用 PSRAM 固定记录池，容量 min(records, floor(cache_kib × 1024 / sizeof(history_record_t)))，cache、pending、peak 按槽占用计。RAM 模式读取 token，永远不分配持久 ID。混合模式可同时放 RAM 项和待提交项。仅 Flash 模式下一轮即尝试写入。其他模式依照最早待写时间、待写槽字节数或记录高水位启动排空。容量触发时允许在低水位且低于批量阈值后暂停，超时继续排空。每轮最多 writes 条，维护最多 maintenance 次尝试。队列与缓存均无逐事件堆分配。
5. 单个服务互斥量串行化索引、缓存和 Flash 操作。调用使用内部栈，普通入口最多等锁 500 ms，持锁期间不调用客户端 sink。只有明确的 stop-monitor 策略在释放锁后提交 STOP。请求带产生时的调度计划代次。调度器在同一临界区比较代次、检查忙状态并发布命令。成功完成计划命令才推进代次。忙时在同一计划内退避重试，旧请求不向新计划重发。stop_result 表示命令结果，提交后未完成时保留 stop_ticket，任务轮询终态。超时取消和未完成均不能证明已停扫，实际状态查询 monitor_status。Flash 分区操作经 512 B 内部缓冲分段，未修改 SPI1 或 PSRAM 配置。单核共享缓存下写擦仍可能暂停执行。吞吐受实际介质及无线负载影响。
6. history_flush 在进入时固定待提交 token 上界，按预算释放锁让出运行时间，新到记录不扩大承诺范围。成功代表范围内所有 Flash 项已提交并读回，RAM 项仍然易失。PR2 队列中尚未被读取的事件不属于本次 flush。需完整尾窗时先 monitor_stop，再等待订阅排空。停止、暂停和恢复由 PR2 结窗，消费者仍然运行。未提交数据可能因配置切换、溢出或断电消失。RAM 满触发 stopped 时仍读取订阅并结算拒收，已有 Flash 项可后台排空或手动提交。Flash 停止策略、限写、I/O 失败会保留未完成项并使 flush 报错。满载丢新策略下后台放弃的项计入 write_loss。停止状态可通过切换存储策略或关闭再启用复位。

### 事务和隐私

v1–v5 沿用旧迁移，保留显式 storage.enabled、mode、quota_bytes、batch_s、retention_days、overflow 和 compression。缺省记录关闭。v6 的全部存储配置照旧读取，v1–v6 均补齐新增的三项 v7 默认值，保存时写入 v7。新字段不能写入低版本文本。旧固件不支持直接读取 v7。普通导出沿用字段白名单，历史另行读取。默认 NETWORK_STANDBY 无扫描。RF Gate、OTA、网络和 Beacon 行为未变。

运行中保存先验证并申请候选缓存和订阅，再写 NVS 双槽及选择键。候选读者暂停收件，旧读者保留至提交。替换时复用原有读者位置，可与两个外部订阅者共存。调度器在旧尾窗与新 revision 间切换已准备的队列。存储任务在事务中暂停消费，使用新策略要等 manager.c 真正采用配置。失败释放候选，恢复旧路径。加载共用此流程，跳过 NVS 写入。ESP_ERR_NOT_FINISHED 时立即取 probe_apply_ticket()，SAVE_COMMITTED 期间 probe_get 仍为旧值。查询 monitor_command 及 SAVE_EFFECTIVE、SAVE_DIVERGED 和 synchronized。CONFIG_SAVED 仅作通知。沿用 PR2 的断电限制，选择键提交后运行采用前复位可能加载候选。

存储策略、隐私、统计订阅容量与 AP/BLE 容量不变时复用原实例，配置回滚也保留原缓存和 epoch。修改设备名、日志等级、reporting.period_s 或重新加载同一配置无需重建缓存。reporting.period_s 允许配置并持久保存 1–86400 秒，默认 60，Schema 标记 config-only，不启动上报。

切换实例时更新 epoch。继续启用且隐私一致时，在正式采用边界消费有限的旧队列，按原槽序迁移目的地和详细度仍兼容的记录，最多填到新容量。有迁移项时原有 token 和待提交属性随记录迁移，无迁移项的新 epoch 从 token 1 开始，新策略负责后续写入。过滤变更只影响新收件。关闭类型、改变详细度、实际目的地变化、容量不足时丢弃不兼容或多余项。关闭记录、隐私改变、运行快照失效时清空旧实例。purged 统计丢弃缓存和撤销队列，缓存另按类型计入 cache_loss。继续启用且有空槽时尽力记录切换损失。需保留不兼容的待提交数据应先 flush。隐私修改不追溯既有 Flash 记录。已返回的副本归调用者管理。历史内容可能有标识符和设备声明，PR4 需独立鉴权。逻辑删除、回收和整区格式化均不承诺取证级安全擦除。

## 配置 Schema 7

以下键均以 storage. 开头，由 probe_schema_field 枚举。数值为十进制，布尔为 0 或 1。除申请资源失败外，保存并采用后生效。KiB 为 1024 B。原始统计周期 scheduler.stats_s、保存周期、批量提交周期和未来 reporting.period_s 分别独立。

|键|默认|范围及含义|
|---|---|---|
|enabled / mode|0 / 0|开关。模式 0 混合按类型，1 全部已选类型仅 RAM，2 全部已选类型写 Flash。类型目的地 0 始终关闭|
|cache_kib / records|768 / 512|16–3072 KiB，8–2048 槽，取更小约束|
|batch_s / batch_kib|30 / 64|1–3600 秒，1–3072 KiB 且不大于 cache_kib|
|high / low|80 / 40|2–100%、0–99%，low < high|
|internal_kib / reserve_kib|24 / 2048|内部 8–128、PSRAM 256–6144 KiB，申请后检查，cache_kib + reserve_kib ≤ 8192。驱动以后仍可分配|
|writes / maintenance / stall_ms|8 / 2 / 1500|每轮 1–64 条、1–16 次，订阅估算停顿 1–60000 ms|
|ram_full|2|0 丢新，1 替换最旧，2 选不高于来件的最低优先级再选最旧，3 停记录，4 请求停扫描。手动 flush 保护期间满则丢新|
|quota_bytes / free_kib|8257536 / 0|4096–8257536 B，4096 步长。保留 0–7900 KiB 逻辑余量。有效上限还受控制区和备用扇区约束|
|retention_days / cleanup|30 / 1|0–3650 天，0 不限时。后台自动维护开关。容量压力下的 order 独立|
|overflow / order|0 / 1235|0 依序执行，1 丢新，2 停记录，3 请求停扫描。0–5 个不重复的策略数字，耗尽后丢新|
|soft_mask|0|0–4095，按类型位允许超出非零 maxKiB 借用，压力下优先返还|
|stats_s / snapshot_s|0 / 0|各 0–86400 秒。0 分别为不跨窗合并、关闭定期快照|
|changes|1|开启 AP、BLE 变化筛选。周期快照独立|
|compensate|1|布尔，需启用记录、changes 和对应 AP 或 BLE 类型|
|retry_s|5|1–3600 秒，补偿巡检完成到下一轮的最短间隔|
|retry_ttl_s|60|1–86400 秒，从首次拒收或失去待提交项开始，必须 ≥ retry_s|
|protocols / bands / channel|0 / 0 / 0|0 全部。协议位 1 Wi-Fi、2 BLE、4 MAC、8 ED，合计 0–15。频段位 1 低频、2 高频，合计 0–3。信道 1–177 精确相等。总表全局，状态不按信道排除|
|compression|1|开启零游程压缩，仅缩小时采用|
|age_s / rollup_s|0 / 0|0–315360000 秒和 0–86400 秒，均零关闭或均正。源段最新记录最小年龄和一次合并最大跨度|
|ack_mask|1|1–15，位 0–3 对应四个逻辑客户端，所有选中客户端均确认才算已归档|
|warn_kib / limit_kib|0 / 0|本次启动分区编程量 0–10000000 KiB，0 关闭，启用限额时告警不高于限额。擦除另计|
|query_budget / export_chunk|16 / 512|每次调用最多检查 1–128 个逻辑候选 ID，单次回调 1–4096 B 上限，调用者可再收窄|

rule[0] 至 rule[11] 各为 13–34 字节的七项 CSV，顺序为目的地、详细度、优先级、最大 Hz、天数、最大 KiB、最低 KiB。目的地 0 关闭、1 RAM、2 Flash。详细度 0 元数据，1 解析值或 CSI 摘要，2 仅 CSI IQ。统计、状态和系统记录固定 1。CSI 仍依赖 PR2 的 csi_summary、csi_raw 及硬件。优先级 0–9 越大越高。限速 0–1000 Hz，0 不限制，按类型单独限速，故障状态绕过，统计与系统记录填 0。天数 0 继承、1–3650 指定、3651 不限时。空间各 0–8064 KiB，最大为 0 不设额外上限，否则不得小于最低值及超过全局配额。仅实际写入 Flash 的类型参与最低保留及预留计算，最低之和加 free_kib 不得超过有效上限。仅 Flash 模式下所有非零目的地均计入。

|下标|类型|默认七项|
|---|---|---|
|0|Wi-Fi 帧|0,1,1,0,0,0,0|
|1|AP|2,1,3,5,0,0,0|
|2|CSI|0,1,1,0,0,0,0|
|3|BLE|2,1,2,5,0,0,0|
|4|802.15.4|0,1,1,0,0,0,0|
|5|ED 单样本|0,1,2,0,0,0,0|
|6|综合统计|2,1,8,0,0,0,0|
|7|状态|2,1,8,1,0,0,0|
|8|信道统计含 ED|2,1,7,0,0,0,0|
|9、10|损失、归档|2,1,9,0,0,0,0|
|11|诊断|2,1,8,0,0,0,0|

probe_preset 输出完整配置。LONG_TERM 启用上述策略，STORAGE_BALANCED 另开 ED 与 300 秒快照，DETAIL 开启 0–5 的解析详情并各限 50 Hz，关闭变化筛选，仍需源端实际生成事件。RAM_ONLY 仅易失，STORAGE_OFF 关闭。旧 BALANCED 不自动启用存储。预设不自动切换启动模式。

## Flash 格式、恢复和容量

history 位于 [0x820000, 0x1000000)，数据 subtype 0x40。2016 个 4096 B 扇区中，前 16 个用于循环控制日志，至少保留一个空扇区给替换，理论记录区上限 7996 KiB。每扇区最多 32 条，按类型和启动分组，信道统计还按协议、信道分组，合并结果单独放置。依据最新位置循环找空段。单一类型的半满段、保护、坏尾和预留都会进一步降低有效容量。

* HR3 v1 采用小端。32 B 头按偏移列出，0 为 HR3 加版本字节 1，4 为 64 位 generation，12 为 64 位 ID，20 和 22 为 16 位编码体长和原体长，24 为类型，25 为压缩编号，26–27 保留为零，28 为 CRC32。CRC 字段置零后对头及编码体计算，与 zlib.crc32 一致。整条最多 2048 B。编码 0 为原文，1 为零游程，非零逐字节复制，00 后接 1–255 个零的计数。
* 字段顺序见 [对称编解码](../components/probe/history_codec.c) 和 [独立解码器](../tools/history_decode.py)。体以 16 位 Schema 开始，PR2 事件为 3，系统事件为 1。仅写有效成员，数组有界，payload_bytes 描述来源事件内的提供长度，不能用于切分 HR3。指标采用有效字节和可选 IEEE 754 binary32，缺失解码为 NaN 或 JSON null。detail=0 只有元数据，partial 为来源截断。未知版本、长度溢出、CRC 失败均拒绝。
* 分区内 HR3 向上补齐 4 B，再写 4 B COM1 提交标志，另留 4 B 删除字，初始全 FF，显式清理写零。读回校验后发布索引。新段首条使用相同边界。部分写入只保留可验证的记录，未提交尾封存，边界不确定时停止该段扫描。损坏时只读已验证部分。I/O 失败停止写入，重启重新检查。空白以外的未知布局不会自动格式化。
* HM3 v2 控制快照固定 256 B，含代次、快照序号、ID 高水位、四个 ACK 和八个保护区间，248 为 CRC，252 为 COM1。轮换时先保留最近已提交槽。启动取有效快照并遍历记录重建索引，包含墓碑的最大 ID。删除或回收最高 ID 前先保证高水位已提交。索引仅在 PSRAM，近期 8192 个槽提示必须再次核对 ID。格式化重新分配随机代次。
* history_status 中 quota 是全局逻辑上限，live 为有效记录含对齐和标记，occupied 包含段内已用前缀，reclaimable 为其中非活跃空间。blank_bytes 为空扇区总字节，writable 为扣除备用扇区并计入可追加尾部的物理估计，具体类型未必能利用全部尾部。overhead 包含控制区和不可用尾部。written 记录成功分区编程请求字节，erased 为擦除字节。两者不包含芯片内部写放大。forecast_s 为按启动以来原记录产生的已提交字节速率估算，零代表尚不可估算或不足一秒。受丢失、配额、混合类型和负载变化影响。

### 回收事务和恢复顺序

1. 读取所有有效控制快照，选最大序号。兼容原 HM3 v1，无回收意图。新快照写 v2，偏移 188 存 32 位目标数据页号，零表示无回收。CRC 覆盖前 248 字节。旧 PR3 无法理解 v2 和扩展提交字，升级后不支持直接降级。HR3 和分区不变。
2. 控制页轮换前，在上一个有效快照的 COM1 字中清 bit 1，读回后才可擦相邻下一页。核验全 FF 后清 bit 6 并读回。已有空白页直接使用。仅当最新快照具有未完成轮换标志且其后没有可用同页槽时，恢复才重擦该目标。未完成的快照不参与 ACK、保护和高水位选择。无法解释的控制损坏停止写入。
3. 普通淘汰、空页回收和替换源页都先持久化包含目标及高水位的快照。此时淘汰已获授权。启动先完成最新未结回收，再扫描数据。已空白直接完成，部分擦除可重试。若检查到已提交的更新页则拒绝擦除。核验全 FF 后清该快照提交字的 bit 0，读回后才允许复用。每次回收编程 260 B，非空控制页轮换另需 8 B。恢复必需的事务收尾发生在加载运行限额之前。
4. HR3 正文后单独编程 COM1。可识别的头部前缀、尾部半写、未完成提交字只封存该页，读回失败时持久化结果以重挂载为准。完整提交仍须通过 CRC 和代次校验。显式删除仅全零删除字生效，部分删除保持有效，可重试。未知损坏不按普通垃圾回收。此协议针对顺序编程前缀中断及独立 NOR 位清零，任意介质损坏不保证自动修复。
5. 替代 HR3 完整提交后即具有替换效力。若重启时尚未创建回收快照，按源页号、首尾 ID 和类型核对后补做回收，复用后的页不会匹配。处理完成前不接受后续删除。已处理的源页不会因删除替代项而重新出现。

### 淘汰和降采样

order 从左到右尝试。1 过期，2 所有必要客户端确认，3 严格低于来件优先级，4 旧统计合并，5 最旧段。优先级相同按首个有效 ID，软配额超额者优先归还。硬配额冲突仅考虑同类型段。自动过期及合并另由 cleanup 每秒尝试。封存段禁止追加，有效前缀与普通页遵守同一淘汰规则。无有效项的页在物理空间紧张时优先回收，即使 cleanup 关闭或丢新也可执行。含保护项或会跌破最低空间的段跳过。降采样失败后按原顺序搜索其他候选，维护预算耗尽时挂起本次提交，下轮继续。写入限额与 I/O 失败不缓存为合并不兼容。保护可使同段其他项暂时不能回收。history_preview 按类型给出当前候选及原因，物理紧张时原因 0 表示纯垃圾页。预览不含来件编码大小，也不预执行统计合并，实际入库会复核配额、合并和预算。首末 ID 之间可能有其他段的记录。显式 history_clear 按过滤逐条清理，跳过保护，可先 preview。非原子多条清理失败后检查 removed。保护按完全相同区间解除，重叠区间仍有效。

按单调时间判龄，仅处理当前同一 boot 的整段。无可信跨启动时间时旧启动数据只能通过容量策略或显式操作清理。UTC 仅在来源明确有效时存在，PR2 当前未提供自动校时。ID 始终按提交顺序，不随墙钟变化。统计合并要求同来源、会话、revision、订阅、时间基准和连续边界，信道及口径一致。溢出拒绝合并。计数、直方图、样本总和与样本数分别累加，最值只取有样本的窗口。分母用实际监听时间，存在 uncertain_us 时相关速率缺失。唯一数不可合并，编码 UINT32_MAX。bss_by_ap 为各窗 AP 等权样本池，bss_load 仍按逐样本，ED、传统 PHY 估算均不能当作物理信道占用。

保存周期合并在缓存中完成，强制提交或窗口中断可产生短记录。历史降采样支持一级可配置时间跨度，限同一完整源段。rolled 记录另获新 ID，value 和 end 给源段首末 ID，subject 指源段号。先提交并核验替代项再擦原段，复位按源段及 ID 核对完成未结束的替换。同步客户端应用替代项时须按来源、信道及 first_window 到 window_id 替换原统计，不能把 ID 间隔内所有类型一起删除。

## PR4 接入

每位读取者自行保存 history_cursor_t。零初始化获取快照，续读保持过滤器和游标。from、to 为含端点 ID，since_us 到 until_us 左闭右开，utc 只选有效绝对时间。types 为位图，protocol 使用 RF_*，band 为 24 或 5。boot、session、revision、channel 为精确匹配，零不限制。reverse 返回最新优先。cache 单独查询易失区，使用 token 和 epoch，pending 标明等待写入。RAM 的非零 token 与持久 ID 分属两个空间，RAM 项 ID 为零，所有 token 都视作临时内容，解码器标为 provisional。聚合可在同一 token 下变化，客户端要重新查询获取最新副本，不能用来 ACK。连续缺失的 token 一次返回整个区间，遇到已存在但被筛选掉的项即截断。提交后 RAM 续读可见缺口，请到 Flash 流独立同步。写入、回收不等待读者。跨传输不要复制 C 结构体内存，分别传递字段，64 位 ID 推荐十进制字符串。

```c
// PR4 按次调用，row 和 cursor 由调用者持有。
history_result_t page(history_cursor_t *cursor, history_record_t *row,
                      history_range_t *gap) {
    const history_filter_t all = {0};
    return history_next(&all, cursor, row, gap);
}
// 新增量请求以已知 generation 和 after 初始化，started=false。
// history_cursor_t c = {.generation = generation, .after = last_seen};
```

* 正向 after 为排他下界，反向为包含该值的上界并受 to 限制。非零 after 必须带 generation，RAM 还要原 epoch。保持整个已启动游标，修改筛选或跨实例使用会失效。H_END 重读仍结束，需新建游标看新增项。
* H_RECORD 为一条，H_MORE 表示过滤工作预算已用尽，可继续。H_GAP 提供缺失范围，原因未知，游标越过缺口。H_END 结束当前上界，后续用新游标增量读。H_STALE 需重新协商，H_ERROR 保留错误。查询结果以快照上界限制新增数据，记录本身不被锁定。
* 无线质量看 sample state、incomplete、partial、归属不确定和覆盖字段。订阅按 reader、delivery_window、batch_index、batch_count、generated 和排空后的 windows_expected 检查。delivery_missing 只计本条发现的新增批内缺口，跨窗相加。部分批和整批的通知是独立核对依据，尾缺在下一批或空队列结算，不重复叠加通知、批内缺数与投递计数。撤销订阅时无法精确结算的边界计入 unsettled_batches，数量代表未知边界次数。storage_missing 在合并前取本次启动该类型缓存和写入丢失累计快照，合并取最大值。损失诊断饱和于 UINT32_MAX，重启重置。旧 HR3 的缺数按旧版记录原样读取，无法追溯恢复旧版本漏记项。系统损失 reason 1 部分批，2 整批区间，3 订阅丢弃，4 重配清理，5 写入异常，6 导出 ID 缺口。系统事件本身也受配额影响。无记录不表示安静。
* history_ack(generation, client, through) 明确确认该客户端已持久保存整个前缀，包含全部类型。读取、发送、过滤和回调成功均不更新 ACK。存在未解决缺口时不要推进。旧值和重复值幂等，超出高水位拒绝。每次进度前进提交控制快照，客户端应合并确认。history_protect 和 history_clear 均核对代次。
* history_export 每次导出一条或一个缺口，按 chunk 分片。sink 返回 false 为取消，丢弃本次部分输出并重试原游标。二进制为 HR3 拼接，缺口使用 ID 0 的损失事件。CBOR 序列元素为 [1, gap, protected, archived, HR3 字节串]。JSON Lines 和 CSV 带无损 hr3 十六进制列。CSV 无表头，CRLF 换行，字段仅数值和十六进制，不直接插入用户文本，无需引号转义。

CSV 顺序为 `version,gap,generation,id,token,pending,type,schema,boot,session,revision,mono_us,utc_valid,utc_us,sequence,window,capture,protocol,band,channel,detail,partial,uncertain,delivery_missing,storage_missing,windows,rolled,protected,archived,snapshot,snapshot_us,source_valid,rssi_valid,rssi,a,b,c,hr3`。utc_valid=0 时忽略 utc_us。detail=0 忽略观测摘要列。a/b/c 依次为 Wi-Fi 与 AP 的类型/子类型/SSID 长度，CSI 的 IQ 长度/平方和/摘要存在，BLE 的次数/名称长度/变化，MAC 的类型/LQI/安全，ED 的 dBm/保留/保留，总表的起止时间/不完整标志，状态的阶段/所有者/错误，信道的监听微秒/帧数/采样状态，系统的原因/值/终点。完整测量质量和明细见 HR3。


## PR4 接入补充

### 挂载与查询

读取 history_status 后先检查 index_state。NONE 表示未建立可信索引，SCANNING 表示正在恢复（启动同步挂载，外部通常看不到中间态）。只有 COMPLETE 能分页、同步和解释 H_GAP。控制快照 CRC 异常、未知格式、读取失败或回收重放失败时，不依据零条目或 high_id 推断历史为空。此时不得使用诊断里的 ACK、保护范围和容量值进行同步决策。挂载失败不会触发格式化。

PARTIAL 仅供只读抢救。控制可信、数据区完成扫描但有局部损坏且已处理可验证替换关系时，允许以全新游标和 from=to=非零 ID 读取 CRC 和代次均通过的单条记录。不能证明存在时返回 H_ERROR，普通分页和导出不可用。不能据此推断缺失范围或更新归档。Flash 查询 H_ERROR 保持原游标，客户端应丢弃本次输出、保存原同步点，待重新挂载成功后再次核对 generation。只有连续、未筛选且客户端已持久化的范围才可显式 ACK。RAM 查询仍按独立 epoch 处理。

### 满容量停止

ram_full=4 或 overflow=3 锁存停止接收和当前 stop_plan。stop_state 从 PENDING 到 SUBMITTING，释放存储锁后由调度器在命令锁内核对计划。忙、暂时资源不足、无票据超时进入 RETRY。带票据的提交超时或异步返回进入 RUNNING，轮询 monitor_command，取消确认后才进入 CANCELLED 等待重试。同一请求最多 12 次尝试，间隔从 250 ms 倍增到 4 s，独立于采集周期。计划变化、条件解除或替换实例使待重试请求 EXPIRED。终态为 DONE 或 FAILED，结合 stop_ticket、stop_result、stop_attempts 查询，失败时记录仍停止，检查 monitor_status 确认当前无线状态。STOP_RECORDING 不提交无线命令。即使停止接收，仍可 flush 可写的待提交项。

### 来源、快照与导出

monitor_snapshot 在 PR2 同一个互斥区读取已过滤设备缓存、boot_id、session 和 revision，切换时 pipeline_begin 同锁清空两表。BLE 另用 256 B 保存各槽最近接收 RSSI，127 表示不可用。AP 使用最近 RSSI、信道与合并声明，保留信道归属不确定性。BLE 的统计最值、总和及次数仍为缓存统计。payload_bytes 表示解析结构的大小，元数据模式下为零。快照没有原始包长、墙钟、投递窗口、capture_id 或新接收序号，不能计为新增帧。

HR3 v1 字节布局不变。AP/BLE 的 reader 和 sequence 同为零表示快照，timestamp_us 为最近观测，原未使用的 first_window 槽通过 snapshot_us 别名存放生成时的单调微秒。旧快照该值为零，来源与 RSSI 均按未验证处理，不能用于来源筛选。固件使用 history_snapshot、history_source_valid、history_rssi_valid，不能直接将零初始化的旧信号当作 0 dBm。Binary 与 CBOR 携带 HR3，tools/history_decode.py 输出同名标记。JSONL 以 null、CSV 以空列表示无效 RSSI。CSV 现为 38 列，旧 33 列读者须按列数区分，最后一列仍为 HR3。

### 信号字段

|事件|瞬时 RSSI|其他物理量|
|---|---|---|
|OBS_WIFI、OBS_AP、OBS_CSI、OBS_BLE、OBS_154|可信来源且值非 127 时使用有符号 dBm，包含零值|CSI 元数据、摘要、IQ 共享此规则，BLE 最值与累加值单独保留|
|OBS_ED|无|能量检测使用 event.dbm|
|OBS_CHANNEL、OBS_STATS|无|按对应负载解读统计、噪声和能量，不用统计平均值补瞬时值|
|OBS_STATE、HIST_LOSS、HIST_ARCHIVE、HIST_DIAGNOSTIC|无|不提供瞬时信号|

历史查询、Binary、CBOR 均保留 HR3 公共字段。旧 AP/BLE 快照即使 RSSI 字节为零也须先检查来源有效性。JSONL、CSV 和 Python 的标记与固件一致。

### 周期快照和补偿

AP、BLE 各有周期和补偿两个进度。每次工作任务最多检查四个设备槽，每路至多一个。成功后下次优先另一种巡检。每种设备的实时、周期和补偿记录共用同一 Hz 限制，空槽或限速时前移，不阻塞另一表。下一轮起点轮转。首次周期巡检等待 snapshot_s 秒，每轮完成后重新等待该间隔，过载时跳过受限槽，不排队追赶。一次巡检不能保证每台设备都有快照。snapshot_s=0 只关闭周期巡检。

changes 控制设备声明去重。changes 和 compensate 都开时，针对可识别的拒收变化或未提交变化执行补偿。首次有请求即可巡检，完成一轮后至少间隔 retry_s。关闭任一开关不影响已配置的完整快照。关闭变化筛选时，实时记录仍受类型限速。STATS_ONLY 默认关闭设备记录，不读设备槽。

补偿键和已接受指纹各 128 个直接映射槽，按已隐私处理的身份和来源计算，重试匹配还核对类型、会话和 revision。仅保存摘要、token、期限等，不复制原始地址。元数据模式下，待写项的 token 仍可定位最新基线。限速、拒收、缓存淘汰和明确放弃写入可触发补偿。临时不可写仍持有待写项时不重复入池。同一请求失败或补偿后再被淘汰不延长期限。已过期请求不能命中，每次后台最多另清理四个过期键，pending 可能短暂包含尚未清扫的项。进入停止状态暂停巡检。正常 RAM 轮转、Flash 淘汰、归档和显式删除不触发补偿。补偿不会撤销原损失。

补偿只能恢复当前设备表中的最新声明。地址隐藏、直接映射冲突、设备离表、上一会话、过期或连续限速均可能无法补偿。成功切换实例时清除旧请求和指纹，兼容迁移的旧记录不跨实例重建补偿身份。申请失败仍沿用原策略与缓存。隐私切换不迁移旧缓存。修改示例（保留其他设置）：

```c
esp_err_t configure_recovery(probe_config_t *cfg)
{
    esp_err_t err = probe_get(cfg);
    if (err) return err;
    cfg->storage.changes = cfg->storage.compensate = 1;
    cfg->storage.snapshot_s = 0;
    cfg->storage.retry_s = 3;
    cfg->storage.retry_ttl_s = 90;
    return probe_save(cfg);
}
```

调用者仍需处理异步 APPLY。history_status 的 retry_pending 为当前键数，retry_accepted 为补偿入池次数，retry_committed 为其中完成 Flash 提交的次数。retry_expired、retry_replaced、retry_cancelled 分别统计到期、冲突替换、实例切换取消。retry_missed 是没有命中且未遇限速的完整补偿轮数，不证明设备永久消失。retry_deferred 统计限速槽和入池失败次数。snapshot_accepted、snapshot_committed、snapshot_skipped、snapshot_rounds、snapshot_overruns 与 snapshot_position 按 [AP, BLE] 返回周期入池、提交、限速跳过、完成轮次、耗时达到间隔的轮次和当前进度。除瞬时量外均为启动期饱和计数，不额外写 Flash。compensated 只供 RAM 记账，不属于 HR3 持久字段。

### 低数据量与磨损

STATS_ONLY 追加在原预设枚举尾部，既有预设编号不变。默认关闭 0–5 类详情，保留综合、信道、状态、损失、归档和诊断。storage.stats_s=120，age_s=3600，rollup_s=900，order=12345。仅合并兼容连续窗口。可修改 protocols、bands 和 channel 限定信道统计，总表仍按 PR2 全局口径。仅切换记录策略时先 probe_get 取当前配置，再从 probe_preset(STATS_ONLY, &preset) 复制 storage 组并 probe_save，不改变无线计划或开机模式。

history_status 的 control_program/data_program 为自本次挂载以来成功的分区编程字节，control_erases/data_erases 为成功擦除扇区数。显式格式化重挂载后重新计数。retirement_program 与 rotation_program 是控制编程的子集，普通回收 256 B 意图和 4 B 完成标记，非空控制页轮换另需 8 B。ACK 前进、保护变更通常各 256 B，显式删除 4 B 数据区标记。logical 统计已验证 HR3 长度，generated 计原记录对齐和标记占用，written 为两区编程之和，仍用于限额。失败调用中可能已改变的字节未知。未计芯片内部写放大，不写 NVS，不提供寿命承诺。
