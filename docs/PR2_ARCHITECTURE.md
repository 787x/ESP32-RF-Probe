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

公平轮询跳过尚未到期的项。加权轮询以可连续获得的切片数表示权重，等待超过 max_wait_ms 时优先选择最早的等待者。这是告警和公平调度目标，驱动调用和停止确认可能延长等待。普通队列达到 backlog 或短帧队列超过 12 条时推迟授权。FreeRTOS 为 100 Hz，短窗口可有约 10 ms 或更大的调度误差。固定信道且仅选择 Wi-Fi 时续约期间保持混杂接收，其他协议参与时仍要让出射频。

MON_STARTING 先占有资源。驱动返回成功后转入 MON_ACTIVE，到请求停止或 ED 完成回调为止计入 actual_us。按已完成时长扣减驻留，暂停保留余量，恢复时平移调度基准。驱动提前退出或启动失败时按 retries 重试，超过上限跳过。停止失败保留 owner 和 MON_FAULT，按 recovery_ms 重试，确认停稳后才切换。不通过删除任务或重置所有者来清理挂起的 SDK 调用。

Wi-Fi 关闭 CSI、关闭混杂并读回，BLE 取消后检查 discovery 状态，802.15.4 关闭空闲接收并确认睡眠。ED 请求不可切片，等待请求时长加 100 ms。正常暂停优先等本次 ED 结束。SDK 回调没有请求编号，超时后撤销通道并隔离未完成的 ED，迟到回调只解除隔离。若没有迟到回调，重新启动设备才可重新检测。其他协议在确认睡眠后可继续。

### 命令和事务

- 调用者在 100 ms 内取得提交权。只有一个请求槽，前一请求未完成时拒绝复用。命令等待 4 秒，`monitor_command(0,&cmd)` 读最近命令，传具体 ID 查询最近八项。使用 `monitor_cancel(id)` 请求取消。已越过提交点的请求不能取消。超时后仍可能看到 CMD_CANCEL_REQUESTED，等待 worker 清理完毕后查询 CMD_CANCELLED 或 CMD_FINISHED 及 result。已受理但未完成的停止可返回 ESP_ERR_NOT_FINISHED。
- transition_overdue 报告超过一秒的启动、停止或命令。监测配置提交在所有可能失败的驱动准备和资源分配之后决定，越过该点仅余本地发布。SDK 永久挂起时保留原持有者，状态查询可用。应由设备管理方排查并重启。配置锁在有界命令等待内可能延迟其他配置读取。
- `probe_save` 和 `monitor_apply` 先验证并持久化候选，再通知调度器停稳、准备和提交。失败时恢复旧计划，管理器回写已知同步的旧快照。查看 plan_error、failed_driver、restore_error 和 `probe_persistence_status()` 的 synchronized、save_error、rollback_error 区分运行故障和磁盘故障。恢复失败时停止调度。普通错误回滚无法保证意外断电时仍选中旧值，NVS 写入与驱动应用之间断电可能在下次启动加载候选。
- initialized_mask 表示曾初始化的无线模块，mask 是选中且启用的组，phase、owner、channel 描述本次窗口。FEATURE_154 仅表示 MAC RX，FEATURE_ED 独立。FEATURE_DFS 在本计划尚未成功调谐 DFS 时为 CAP_UNAVAILABLE。FEATURE_ACTIVE_AP 和 FEATURE_PASSIVE_AP 是 CAP_NO_BUILD。

## 信道与驱动边界

`monitor_preview(&cfg,ch,&entry)` 在待命时只做静态验证。可通过 `python tests/regulatory.py` 从本地 v5.5.4 的 esp_wifi/regulatory/esp_wifi_regulatory.c 再生成 [监管表](../components/probe/regulatory.inc)。该表用于收窄候选，未链接私有驱动符号。选台还要匹配 esp_wifi_set_country_code、esp_wifi_get_country 返回的区域、schan/nchan、5 GHz 掩码和用户选择。掩码为零时由 SDK 继续按当地规则决定。设备区域独立于测试 Country IE。00 映射为世界安全区域 01，允许 1–11、36–48，以及显式开启 DFS 时的 52–64。不得为扩大覆盖而更换实际国家。

`monitor_channel(ch,&entry)` 读取最近提交计划。requested 是频段自动选择或显式请求，allowed 表示驱动范围或调谐已确认，scheduled 是候选是否列入计划。CH_DISABLED、CH_EXCLUDED、CH_REGULATORY、CH_DFS_OFF 表示排除原因。CH_PENDING 尚未调谐。CH_TUNED 要求设置频段、设置信道、回读一致以及混杂启动成功。CH_FAILED 附最近驱动错误。success_us、failure_us 在重新建计划后重新累计。成功调谐不保证周围有发射源。

[ESP-IDF v5.5.4 Wi-Fi 指南](https://docs.espressif.com/projects/esp-idf/en/v5.5.4/esp32c5/api-guides/wifi.html) 说明 C5 的 DFS 雷达检测限于被动方式。52–64 和 100–144 按 4 递增并与监管表相交。实际收帧证据见验证记录。监测只用 WIFI_MODE_NULL 混杂模式，无 Probe Request。官方 AP 扫描需切换到 STA 类模式、单独管理扫描完成事件及结果内存。它提供 AP 列表，不能补全逐帧时间线。当前不运行独立主动或被动 AP 扫描。

### 协议数据

- Wi-Fi 只复制管理帧前 768 字节或 Control/Data 地址头。管理帧去掉 FCS 后超长会标记 truncated 并保留可解析前缀。无效长度、错误帧头单独计数。信道、PHY、rate、noise、secondary 和 SIG 字段来自驱动。SSID、Country、Vendor、BSS Load、HT/VHT/HE、主信道和中心信道来自 IE。宽度 0 表示未推导，Multiple BSSID 只保留指示值。RSN 保留最多八个 pairwise 和八个 AKM，标记裁剪、SAE、OWE 和 PMF。WPA 标志来自厂商 IE。不能据此认定已协商的安全等级或本机支持 AP 声明的所有带宽。
- CSI 检查 rx_channel_estimate_info_vld、指针、偶数长度、1024 字节上限。first_word_invalid 表示采集端已移除首四字节。length 是有效字节数，size 是实际输出的 IQ 字节数，sum_squares 为有符号分量的平方和。CSI 采用独立回调和队列，只使用来源、信道、RSSI、PHY，不应用 SSID 或 BSSID。上报总数为 valid + invalid，有效样本再分为 filtered、limited、dropped、待处理和已发布，summary_only 会关闭详细事件。
- NimBLE 单一 Host 不建立连接。扫描参数按 (ms × 8 + 2) / 5 取最近 0.625 ms。Legacy 使用 1M，接受扩展报告时可加 Coded。SDK 的 ble_hs_hci_evt.c 分发 HCI data_status。按扫描实例、地址类型、地址、SID 和属性区分八个重组槽，每槽 1650 字节。超时、无可靠身份、溢出或截断时丢弃受影响链。已知入口丢失时保守放弃该轮后续扩展报告。续片不作为独立 AD，完整结果按末片时间归属。链路本身没有可验证的全局序号，不能发现所有控制器上游丢失。
- BLE 保存最多八个 UUID、四项各 64 字节 Service Data，按地址类型、地址、SID 和响应位分组。匿名报告不建立身份，随机地址不跨地址关联。重复报告更新首次及最近出现时间、次数、RSSI 和变化标志。满表淘汰最近观测时间最早的项。可用 monitor_ble_record 查询。
- IEEE 802.15.4 仅 RX 与 ED。SDK esp_ieee802154_set_promiscuous(true) 同时关闭两个自动 ACK 标志，启动前回读混杂状态。ISR 复制最多 127 字节，用 xQueueSendFromISR 投递，无论溢出、长度错误或不在当前通道都调用 receive_handle_done。MAC 解析在任务中检查帧版本、地址、PAN 压缩、序号、安全辅助头、MIC 及头部 IE 边界。不解密。ED 以 ed_us / 16 个 symbol 提交。

## 统计与时间契约

事件 Schema 2。meta.boot_id 是启动期随机数，session 每次成功 START 增加，revision 在 START 或提交新配置时增加。掩码变更、暂停及恢复切窗，保留会话。停止结算尾窗。meta.timestamp_us 为单调观测时间或窗口结束时间，wall_time_valid 为 false 时不得使用 wall_us。sequence 表示发布顺序，meta.id 保持 0 等待 PR3 分配。应用必须显式序列化联合体的有效成员，不直接写入带填充或 NaN 的内存镜像。

四路 FIFO 分别缓存一个队首，取最早时间戳归入左闭右开窗口。丢包通知也带时间和通道。跨队列已在途的记录先按观测时间归属。已关闭窗口不回写，迟到记录进入 stale 和窗口 unassigned，丢包通知队列也满时计入累计 unassigned 并在下次结算标记不完整。停稳后先排空再替换过滤器。OBS_STATS 为周期值，monitor_status.counts 为启动累计值，后者可含在途数据。正常窗口 received = parsed + invalid + dropped + fragments。accepted 含通过过滤的重复数据。

OBS_CHANNEL 每条包含一个协议和信道。Wi-Fi band 为 24 或 5，MAC RX 和 ED 独立计数，BLE 用 channel=0 表示整个 discovery 窗口。planned_us 按授权时刻记入，跨窗时 listen_us 按成功启动至停止请求或 ED 完成的时间交集切分。actual_us 包含 BLE 扫描间隔内的空隙，无法剔除硬件共存让渡。每轮有测量时也报告计划内未采样项。默认不持续输出空窗口。

| 指标 | 算法与边界 |
|---|---|
| state | SAMPLE_NONE 未采样，QUIET 已采样零帧，ACTIVITY 收到帧或 ED 样本，FAILED 失败，UNAVAILABLE 被排除，INCOMPLETE 缺失或截断。ED 有样本不等于检测到发射 |
| coverage | listen_us / (to_us − from_us)。frames_s 和 bytes_s 使用实际秒数作分母。无有效时间时速率为 NaN |
| 范围 | scope 位 0/1/2 为管理、控制、数据。入口后先更新基础帧数、字节、类型、子类型、重试、PHY、速率码及电平，然后过滤和去重。长度含驱动报告的 FCS。丢弃的帧不补算字节。OBS_STATS.wifi_channel 保持原有过滤后口径 |
| 分布 | 电平使用 samples、sum、min、max，样本非零才有均值。16 桶为 max(0, −RSSI) / histogram_db 向下取整，超过 15 归末桶。每信道最多 128 个 BSSID 指纹，总表各 256 个 SSID 和 BSSID，可能碰撞，超限标记 incomplete 或 overflow |
| 传统空口估算 | 11b 长或短前导 192/96 μs，加 ceil(8 × 字节数 / Mbps)。11a/g 按 L-SIG 码查每符号数据位 N，20 + 4 × ceil((16 + 8L + 6) / N) μs，2.4 GHz 再加 6 μs。无 ACK、退避和帧间隔 |
| 估算限制 | HT/VHT/HE 无法仅凭 L-SIG 确认 MCS、GI 和聚合共享开销，连同未知速率及无效帧计 unknown。estimate_coverage = estimated / frames。airtime_fraction = airtime_us / listen_us，无估算样本时为 NaN。未观察到的发送不补估 |
| 独立测量 | bss_load 为 AP 声明的 0–255 利用率样本，除以 255 得比例。ed 为离散能量检测，lqi 为链路质量。以上均不提供物理 CCA Busy Time |

## 订阅与资源

```c
monitor_options_t opts = {
    .types = (1u << OBS_STATS) | (1u << OBS_CHANNEL) | (1u << OBS_STATE),
    .capacity = 96, .budget = 160 * 1024, .overflow = DROP_LOW
};
monitor_subscription_t id;
ESP_ERROR_CHECK(monitor_subscribe_ex(&opts, &id));
// 消费任务调用 monitor_read(id, &event)，无数据返回 ESP_ERR_TIMEOUT。
// monitor_queue(id, &queue) 查询峰值、字节预算和按类型丢弃数。
// 消费结束后调用 monitor_unsubscribe(id)。
```

最多四个读者，容量 1–256。旧接口默认 16 条。types 使用事件位图，protocols 为 MON_* 组合，bands 低两位选择 2.4 和 5 GHz。零掩码不限制，聚合总表和无协议状态为全局。metadata_only 省略逐条观测体。每个读者在 PSRAM 按所选最大类型对齐分配，推送按实际类型复制。budget 为环形数据区字节上限，0 仅受容量限制。读取返回副本，取消后旧句柄失效。无消费者回调，所有读写均为有界复制。

摘要和错误优先于信道统计，随后为普通状态和逐帧事件。满队列优先淘汰更低级的记录。同级 DROP_NEW 拒收，DROP_OLD 替换最旧，DROP_LOW 仅允许非原始记录替换同级。丢弃进入 by_type 和 dropped。隐私配置改变时清理未读记录并计 privacy_purged，清空设备缓存。调用方已取出的副本不会被追溯清理。

PSRAM 保存池、24 项普通队列、按需创建的 CSI 队列和订阅数据。入口满时丢新。ISR 所用 16 项短帧队列、32 项丢弃通知、原子量及任务栈使用内部 RAM。调度和解析任务栈分别 8192、5120 字节。停止后保留驱动以避免高频重建。可从 probe_info 查询两种堆的当前、最低、最大连续块，从 monitor_status 读取任务水位、队列容量及采样峰值、池和读者字节数。

## 配置 Schema v4

`probe_schema_field` 提供类型、默认值、范围、单位、选项、格式、依赖提示和应用方式。v1 先补 health_s，v1–v3 保留原 stats_s，旧版稀疏文本缺省仍取 10 秒。原有 CSI 构建迁移时保留 IQ 输出。下次保存写 v4，不擦除 NVS。所有字段最大宽度合计 3704 字节（含终止符），PROBE_TEXT_MAX 为 3950，低于 NVS 每个字符串 4000 字节限制。NVS 仍需足够连续空间。

| 组 | 键和约束 |
|---|---|
| wifi_monitor | enabled 需选择 band24 或 band5，并至少选 management、control、data 之一。subtypes 为 16 位位图。dwell_ms 10–1000，csi 默认关，csi_hz 1–1000，deduplicate 默认关 |
| ble_monitor | interval_ms 和 window_ms 3–10240，窗口不大于间隔。scan_duration_ms 10–60000。active_scan、extended_scan、controller_dedup 默认关，deduplicate 默认开，records 1–256 |
| ieee802154 | enabled 需至少选择 receive_enabled 或 energy。channel 11–26，dwell_ms 10–1000，ed_us 16–64000 且为 16 的倍数，frame_types 为 8 位位图 |
| 三个监测组 | rssi_floor 使用负 dBm 的绝对值，70 表示最低 −70 dBm。scan_s 为 0 继承 scheduler.scan_s，否则 1–86400 秒。ED 单独使用 ed_s，规则相同 |
| scheduler | policy 0 公平轮询，1 加权。wifi_weight、ble_weight、ieee_weight 1–8。slice_ms 10–60000，max_wait_ms 10–120000，scan_s 1–86400，stats_s 1–3600 |
| privacy | address 0 原始、1 本次启动随机盐 SHA-256 截断到原地址长度、2 隐藏。重启后哈希变化。仅处理结构化地址，名称、SSID、厂商和服务字段仍可能含标识信息 |
| wifi_monitor | channels 空为自动，手动 144 字节。exclude 79 字节。order 0 按表、1 每轮洗牌、2 单信道固定。dfs 默认关。dwell24_ms 和 dwell5_ms 为 0 继承全局 100 ms，非零 10–1000。dwell 最多 96 字节，例 6:300,36:500，优先于频段。airtime 默认开 |
| wifi_monitor.csi_* | floor 0–127 默认 127，phy 1–65535 默认全选，channels 63 字节、sources 51 字节。hz 默认 10，channel_hz 0–1000 默认 0 不另限。raw 默认关，summary 默认开，启用时至少选择一种。depth 1–16 默认 4 |
| ble_monitor | coded 默认 1，仅扩展扫描生效。fragment_ms 10–10000 默认 500。retain_s 0–86400 默认 0 每窗清空。duplicate_ms 0–86400000 默认 0 持续去重到记录失效 |
| scheduler | stats_s 新默认 30，scan_s 默认 60。retries 0–8 默认 1，recovery_ms 10–5000 默认 100。histogram_db 1–32 默认 8。empty 和 summary_only 默认关闭。batch 1–128 默认 64。backlog 1–24 默认 18 |
| privacy | ssid、name、manufacturer、service 独立输出开关，默认开启。关闭 Service Data 仍保留 UUID。Vendor IE、UUID 及筛选配置仍可能含标识，地址隐藏不等于匿名化 |

信道列表不接受重复项。802.15.4 channels 与 ed_channels 最多各 47 字节，空表分别回退至 channel 和接收列表。预设 `probe_preset` 支持 BALANCED、WIFI_5GHZ、WIFI_DEEP、BLE_FOCUS、IEEE_FOCUS、LOW_DATA。输出完整普通配置，可修改、校验和导出，默认启动模式仍为待命。驱动支持与内存上限取决于构建，运行中修改监测组会停稳后重排。启动、时区、日志与健康周期仍在重启时生效。

SSID 列表 ssids 最多 65 字节，单项 1–32 字节，区分大小写。其余过滤表为十六进制常规显示顺序，不带冒号或 0x。bssids 和 BLE addresses 每项 12 位，总上限各 51 字节。uuids 支持 4、8、32 位共 65 字节。manufacturers 和 pans 每项 4 位，总上限各 19 字节。802.15.4 addresses 每项 4 或 16 位，总上限 33 字节。不同过滤条件取交集，单表内取并集。
