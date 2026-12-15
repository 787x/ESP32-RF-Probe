# PR2 无线监测架构

适用目标为 ESP32-C5、ESP-IDF v5.5.4。三个协议共用射频前端。应用保留 CONFIG_ESP_COEX_SW_COEXIST_ENABLE，另用一个调度任务串行控制接收窗口。整个系统只允许一个窗口拥有射频。切换时会漏掉其他频段或协议上的流量。

## 启动和调用

`probe_start` 先完成 PR1 硬件、NVS、控制事件、时区和日志初始化。出厂 NETWORK_STANDBY 不创建采集任务或无线驱动。MANUAL 建立管理器和队列。MONITOR_AUTO 启动启用项的交集，空计划返回 ESP_ERR_INVALID_STATE。SCHEDULED、BEACON_AUTO 仍为 MODE_UNAVAILABLE。配置失败不会触发自动擦除。

以下示例供成功进入 MANUAL 后的固件调用方使用。管理命令、持久化记录和网络服务不在 PR2 内。

```c
#include "probe.h"

esp_err_t start_session(monitor_subscription_t *reader)
{
    probe_config_t c;
    esp_err_t err = probe_get(&c);
    if (err) return err;
    c.wifi_monitor.enabled = c.wifi_monitor.management = 1;
    c.wifi_monitor.band24 = c.wifi_monitor.band5 = 1;
    c.ble_monitor.enabled = 1;
    c.ieee802154.enabled = c.ieee802154.receive_enabled = c.ieee802154.energy = 1;
    c.privacy.address = 2;
    if ((err = monitor_apply(&c))) return err;
    if ((err = monitor_init())) return err;
    if ((err = monitor_subscribe(reader))) return err;
    err = monitor_start(MON_ALL);
    if (err) monitor_unsubscribe(*reader);
    return err;
}
```

- `monitor_start` 从已提交配置选择 MON_WIFI、MON_BLE、MON_154 的位或组合。运行中用 `monitor_set_mask` 替换选择，0 取消。可用 `monitor_pause`、`monitor_resume`、`monitor_stop` 控制。空闲时保留任务和驱动实例，避免每次切换反复分配内存。
- `probe_info` 的 state 是启动结果。MONITOR_READY 表示调度计划建立。当前活动看 running 和 `monitor_status`，只有 MON_ACTIVE 才表示已成功开启窗口。RF_ED 是独立调度项，与 RF_154 共用硬件。BLE 的 channel=0 表示控制器不报告单一当前信道。
- `probe_capability` 提供按配置启用、关闭、硬件缺失、未编入和暂不可用状态。FEATURE_WIFI 兼容原 FEATURE_WIFI_24。检查 FEATURE_WIFI_5、FEATURE_CSI、FEATURE_EXT_SCAN、FEATURE_ED 获取细分能力。存储、传输和 Beacon 保留 CAP_NO_BUILD。
- 管理调用在任务上下文同步等待。调度任务独占驱动，调用方通过深度 1 的命令队列和完成信号量串行提交。驱动调用期间不持有状态快照锁。配置锁可等待调度任务，调度任务不回调配置管理器。禁止从驱动回调调用控制 API。

## 调度和故障处理

`scheduler.c` 负责完整周期、切片、信道游标和命令，`radio.c` 负责仲裁。四种候选窗口依次为 Wi-Fi、BLE、802.15.4 接收和 ED。每个调度项维护自己的下一轮目标起点，完整一轮是走完配置的全部信道或完成一次 BLE 持续时间。超期时记录 overruns，从当前时刻重新排队，不补发并行轮次。stats_s 仅控制聚合。

公平轮询跳过尚未到期的项。加权轮询按每次轮到该项时允许的连续切片数分配权重。超出 max_wait_ms 的最早等待者优先，不能中断正在停止的驱动。积压超过普通队列 18 项或短帧队列 12 项时推迟下一个窗口。FreeRTOS 100 Hz，驱动切换及任务调度带来约一个 tick 或更大的偏差。ED 用独立完成回调，等待上限为请求时长加 100 ms。

申请先置 MON_STARTING 并记录所有者，启动成功才置 MON_ACTIVE。释放经过 MON_STOPPING。Wi-Fi 关闭 CSI、关闭混杂接收并回读开关，BLE 同步取消并查询 discovery 状态，802.15.4 关闭空闲接收并查询睡眠状态。启动失败也要确认清理。停止失败保留所有者并置 MON_FAULT，间隔约 100 ms 重试，成功前不授权其他模块。停止请求失败后保留取消意图。SDK 同步调用超过一秒时 transition_overdue 可见，调用返回后计入超时；若 SDK 本身永不返回，应用不会强行移交所有权。

每项分别统计 planned_us、actual_us、wait_us、startup_us、shutdown_us、延迟、跳过、切换、启动和停止失败、超时及超期。actual_us 从驱动成功返回开始，到请求停止或 ED 回调为止，仅累计结束的窗口。它包含 BLE 间隔内的空闲时间，不代表精确物理空口占用。电平平均值由 sum 除以有效样本数得到，零样本时没有测量值。

## 驱动与解析

| 路径 | 回调动作 | 解析及约束 |
|---|---|---|
| Wi-Fi | WIFI_MODE_NULL，混杂接收，复制限长头部、管理帧和接收元数据 | 按 DS 位选择地址，解析管理子类型、SSID、速率、Beacon 间隔、能力、RSN 首组套件、Country 前 3 字节及首个 Vendor IE 前 16 字节。重复 SSID 取首个。管理帧去 FCS 后大于 768 字节计无效，Control/Data 只复制地址所需的头部。PHY 和 rate 保留 C5 驱动原始字段 |
| CSI | 单独回调、独立队列，检查 rx_channel_estimate_info_vld、指针、长度和限频 | 只接受不超过 1024 字节的非空偶数长度。first_word_invalid 为真时跳过前四字节，保留标记、有效长度、源地址、PHY、信道、RSSI、时间。无效、限频和队列丢失分别统计 |
| BLE | 单一 NimBLE Host，按同步状态启动扫描。时间单位按 (ms × 8 + 2) / 5 取最近 0.625 ms | 使用扩展扫描 API，默认仅接收 Legacy，开启 extended_scan 时增加 coded PHY 并接纳扩展报告。保留地址类型、SID、属性、扫描响应、Flags、TX、名称、最多 8 个 UUID、厂商和服务数据。名称及各数据段最多 64 字节。部分或截断报告保留状态，不跨报告拼接或解析不完整 AD |
| 802.15.4 | ISR 复制至内部 RAM 短帧队列，失败也调用 receive_handle_done | 混杂模式关闭自动 ACK。长度字节不含自身，解析时去掉 2 字节 FCS。处理短地址、扩展地址、序号抑制、PAN 压缩、辅助安全头、MIC 与头部 IE 边界。拒绝保留模式、特殊多用途帧及不支持的旧安全头。无解密、发射或协议栈 |
| ED | ISR 记录能量、信道和完成时刻 | ed_us / 16 个 symbol。每信道记录离散 dBm 样本的数量、总和、最小和最大值，不能换算为精确占用率 |

`release.lf` 将 v5.5.4 的释放包装函数及底层实现映射到 IRAM。短帧队列使用 FreeRTOS 内部 RAM，ISR 只调用 ISR 安全的复制、时间戳、原子计数和入队路径。所有驱动缓冲区都只在回调内借用。无线数据不经过 PR1 的 16 项控制事件队列。

## 数据订阅和内存

普通包、短帧、CSI 队列分别为 24、16、4 项，队满丢新包。解析任务按队列轮转，每批至多 64 轮后让出 CPU。过滤先于去重和隐私处理。非时序敏感的聚合表和订阅环形队列启动时一次性分配在 PSRAM，断电丢失。每包不分配堆内存。

`monitor_event_t` 中 meta.schema=1 是事件模式版本。meta.id=0 保留给 PR3，sequence 为运行期发布顺序。meta.timestamp_us 是接收回调或状态发布的单调时刻，各输入队列互相独立，时间戳可能跨队列乱序。没有可靠授时来源，wall_time_valid 保持 false。联合体按 meta.type 读取 OBS_WIFI、OBS_AP、OBS_CSI、OBS_BLE、OBS_154、OBS_ED、OBS_STATS 或 OBS_STATE。Beacon 和 Probe Response 另发 AP 事件，帧统计只计一次。内部结构含对齐填充，持久化或传输前应显式编码。

最多 4 个订阅者，每个有 16 项独立队列。使用 `monitor_read(id,&event)` 复制一个事件，队列为空立即返回 ESP_ERR_TIMEOUT。建议在独立任务中复用一个事件缓冲区，空队列时让出 CPU。读取不会删除其他订阅者的数据。消费者不在生产者中执行代码，短互斥区只保护内部状态和拷贝。队满只丢该订阅者的新事件。`monitor_queue` 返回容量、占用和丢弃数。`monitor_unsubscribe` 使旧句柄失效，已复制的数据仍归调用方。

OBS_STATS 是窗口值，monitor_status.counts 是累计值。窗口按解析任务处理时间划分，驱动接收与丢弃按回调计数增量，边界处可能有在途帧。重配会结算旧窗口并清空去重表。Wi-Fi 按解析元数据和信道去重，最多 256 项。唯一 SSID 和 BSSID 分别用 256 个 64 位指纹计数，存在哈希碰撞，满表后记录 overflow。BLE 使用地址类型、当前地址、SID、扫描响应标记分组，比较 AD 数据变化。重复仍更新次数、时间和 RSSI，满表淘汰最早观测的项。可用 `monitor_ble_record(index,&record)` 查询当前窗口，随机地址仅代表一次观察到的地址，不能推断永久身份。

## 配置 v3

`probe_schema_field` 枚举默认值、单位、范围和列表格式。保持 3072 字节 LF 文本上限。v1 补 health_s=60 后按 v2 处理，v2 补 v3 默认值，不擦除 NVS，保存时写 v3。运行时 monitor_apply 与 probe_save 走同一条路径。完整验证后写入并提交 NVS，活动计划先停稳，准备新参数，最后发布新快照。准备失败恢复旧计划并走 PR1 NVS 回滚。恢复失败时报告故障，持久化状态另查 probe_persistence_status。掉电原子性仍受 NVS 限制。启动模式、时区、日志和健康周期继续在重启生效。RF Gate 语义不变。

| 组 | 键和约束 |
|---|---|
| wifi_monitor | enabled 需选择 band24 或 band5，并至少选 management、control、data 之一。subtypes 为 16 位位图。dwell_ms 10–1000，csi 默认关，csi_hz 1–1000，deduplicate 默认关 |
| ble_monitor | interval_ms 和 window_ms 3–10240，窗口不大于间隔。scan_duration_ms 10–60000。active_scan、extended_scan、controller_dedup 默认关，deduplicate 默认开，records 1–256 |
| ieee802154 | enabled 需至少选择 receive_enabled 或 energy。channel 11–26，dwell_ms 10–1000，ed_us 16–64000 且为 16 的倍数，frame_types 为 8 位位图 |
| 三个监测组 | rssi_floor 使用负 dBm 的绝对值，70 表示最低 −70 dBm。scan_s 为 0 继承 scheduler.scan_s，否则 1–86400 秒。ED 单独使用 ed_s，规则相同 |
| scheduler | policy 0 公平轮询，1 加权。wifi_weight、ble_weight、ieee_weight 1–8。slice_ms 10–60000，max_wait_ms 10–120000，scan_s 1–86400，stats_s 1–3600 |
| privacy | address 0 原始、1 本次启动随机盐 SHA-256 截断到原地址长度、2 隐藏。重启后哈希变化。仅处理结构化地址，名称、SSID、厂商和服务字段仍可能含标识信息 |

列表使用逗号分隔，不含空项。空过滤表为不限。Wi-Fi channels 最多 96 字节，空表按频段、监管区域和驱动选择，手动表按顺序，不接受重复、DFS 或未启用频段。00 映射到 SDK 的 01，候选只取 1–11 和 36、40、44、48。驱动实际国家通过 esp_wifi_get_country 核对，并检查 2.4 GHz 范围和 5 GHz 掩码。掩码为零时仍由驱动限制选台，切换时检查设置结果和信道回读。测试 Country IE 不参与选台。802.15.4 channels 和 ed_channels 最多各 47 字节，空表分别回退到 channel 和接收列表。

SSID 列表 ssids 最多 65 字节，单项 1–32 字节，区分大小写。其余过滤表为十六进制常规显示顺序，不带冒号或 0x。bssids 和 BLE addresses 每项 12 位，总上限各 51 字节。uuids 支持 4、8、32 位共 65 字节。manufacturers 和 pans 每项 4 位，总上限各 19 字节。802.15.4 addresses 每项 4 或 16 位，总上限 33 字节。不同过滤条件取交集，单表内取并集。
