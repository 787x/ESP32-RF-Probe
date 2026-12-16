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
- 管理调用在任务上下文同步等待。调度任务独占驱动，调用方通过深度 1 的命令队列和完成信号量串行提交。驱动调用期间不持有状态快照锁。配置锁可等待调度任务，仅已脱离同步等待的 APPLY 会在释放状态锁后回调配置管理器。禁止从驱动回调调用控制 API。

## 调度和故障处理

`scheduler.c` 负责完整周期、切片、信道游标和命令，`radio.c` 负责仲裁。四种候选窗口依次为 Wi-Fi、BLE、802.15.4 接收和 ED。每个调度项维护自己的下一轮目标起点，完整一轮是走完配置的全部信道或完成一次 BLE 持续时间。超期时记录 overruns，从当前时刻重新排队，不补发并行轮次。stats_s 仅控制聚合。

公平轮询跳过尚未到期的项。加权轮询以可连续获得的切片数表示权重，等待超过 max_wait_ms 时优先选择最早的等待者。这是告警和公平调度目标，驱动调用和停止确认可能延长等待。普通队列达到 backlog 或短帧队列超过 12 条时推迟授权。FreeRTOS 为 100 Hz，短窗口可有约 10 ms 或更大的调度误差。固定信道且仅选择 Wi-Fi 时续约期间保持混杂接收，其他协议参与时仍要让出射频。

MON_STARTING 先占有资源。驱动返回成功后转入 MON_ACTIVE，到请求停止或 ED 完成回调为止计入 actual_us。按已完成时长扣减驻留，暂停保留余量，恢复时平移调度基准。驱动提前退出或启动失败时按 retries 重试，超过上限跳过。停止失败保留 owner 和 MON_FAULT，按 recovery_ms 重试，确认停稳后才切换。不通过删除任务或重置所有者来清理挂起的 SDK 调用。

Wi-Fi 关闭 CSI、关闭混杂并读回，BLE 取消后检查 discovery 状态，802.15.4 关闭空闲接收并确认睡眠。ED 请求不可切片，默认等待请求时长加 100 ms。正常暂停优先等本次 ED 结束。SDK 回调没有请求编号，超时后撤销通道并隔离未完成的 ED，迟到回调只解除隔离。若没有迟到回调，重新启动设备才可重新检测。其他协议在确认睡眠后可继续。

### 命令和事务

- 调用者在 100 ms 内取得提交权。只有一个请求槽，前一请求未完成时拒绝复用。命令默认等待 4 秒，`monitor_command(0,&cmd)` 读最近命令，传具体 ID 查询最近八项。使用 `monitor_cancel(id)` 请求取消。已越过提交点的请求不能取消。超时后仍可能看到 CMD_CANCEL_REQUESTED，等待 worker 清理完毕后查询 CMD_CANCELLED 或 CMD_FINISHED 及 result。已受理但未完成的停止可返回 ESP_ERR_NOT_FINISHED。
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

事件 Schema 3。meta.boot_id 是启动期随机数，session 每次成功 START 增加，revision 在 START 或提交新配置时增加。掩码变更、暂停及恢复切窗，保留会话。停止结算尾窗。meta.timestamp_us 为单调观测时间或窗口结束时间，wall_time_valid 为 false 时不得使用 wall_us。sequence 表示发布顺序，meta.id 保持 0 等待 PR3 分配。应用必须显式序列化联合体的有效成员，不直接写入带填充或 NaN 的内存镜像。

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

最多四个读者，容量 1–256。旧接口默认 96 条。types 使用事件位图，protocols 为 MON_* 组合，bands 低两位选择 2.4 和 5 GHz。零掩码不限制，聚合总表和无协议状态为全局。metadata_only 省略逐条观测体。每个读者在 PSRAM 按所选最大类型对齐分配，推送按实际类型复制。budget 为环形数据区字节上限，0 仅受容量限制。读取返回副本，取消后旧句柄失效。无消费者回调，所有读写均为有界复制。

摘要和错误优先于信道统计，随后为普通状态和逐帧事件。DROP_NEW 无条件拒收新记录，DROP_OLD 无条件替换最旧，默认 DROP_LOW 优先淘汰更低级的记录且仅允许非原始记录替换同级。丢弃进入 by_type 和 dropped。隐私配置改变时清理未读记录并计 privacy_purged，清空设备缓存。调用方已取出的副本不会被追溯清理。

PSRAM 保存池、24 项普通队列、按需创建的 CSI 队列和订阅数据。入口满时丢新。ISR 所用 16 项短帧队列、32 项丢弃通知、原子量及任务栈使用内部 RAM。调度和解析任务栈分别 8192、5120 字节。停止后保留驱动以避免高频重建。可从 probe_info 查询两种堆的当前、最低、最大连续块，从 monitor_status 读取任务水位、队列容量及采样峰值、池和读者字节数。

## 配置 Schema v5

`probe_schema_field` 提供类型、默认值、范围、单位、选项、格式、依赖提示和应用方式。v1 先补 health_s，v1–v3 保留原 stats_s，旧版稀疏文本缺省仍取 10 秒。原有 CSI 构建迁移时保留 IQ 输出。v4 保留已保存值。下次保存写 v5，未迁移时保留旧字符串。PROBE_TEXT_MAX 为 8192 字节，含 NUL。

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

## Schema 5 事务与事件 Schema 3

### 持久化和命令

NVS 同一命名空间内 snapshot 仍是字符串。旧值是完整配置，保留 3950 字节的旧读取边界。新值为 cfgA1 或 cfgB1，选择同名 Blob。Blob 包含完整 UTF-8 配置文本（含 version 和结尾 NUL）和对上述全部字节计算的 esp_rom_crc32_le(0, …) 四字节小端值。禁止嵌入 NUL。CRC 只检查损坏，不提供认证。解码成功再替换调用方输出。当前字段均为非秘密参数，未来凭据必须独立保存，禁止直接加入可导出字段表。

先写非活动槽，再设置选择键和 commit。ESP-IDF 的 set 操作就可能持久化。断电后仅采纳选择键指向且通过 NVS、CRC、版本和业务验证的值。未选中的候选即使完整也不自动提升。若仍选中旧槽则使用旧值，若已选中新槽则按新值启动，包括尚未完成 RAM 切换时。选择键存在但目标缺失或损坏时报告错误并禁用自动启动，不猜测另一个槽是否已提交。选择键完全缺失沿用 PR1 首次初始化逻辑。回滚优先重选已知同步旧槽，旧格式回滚从 RAM 重新编码。第一次成功迁移会替换旧字符串，降级前需先导出并转换，旧固件不能直接读新格式。80 KiB NVS 共享给其他用户，两个槽各最多 8196 B，还要留更新临时副本、页索引、GC 和 SDK 空间。空间不足按 NVS 错误处理，禁止擦除整个分区。

管理端应串行提交，读取 probe_save_phase() 区分 SAVE_VALIDATED、SAVE_WRITING、SAVE_APPLYING、SAVE_COMMITTED（已不可取消但调用者已超时）、SAVE_EFFECTIVE、SAVE_ROLLBACK、SAVE_FAILED、SAVE_DIVERGED。它是最近加载或保存进度，参数在编码阶段被拒绝不会产生新事务。probe_get 只读已采用值。ESP_ERR_NOT_FINISHED 时等待已接受的命令，禁止将候选回滚。异步 APPLY 用 probe_apply_ticket() 取得 ID，其他命令通过 monitor_command(0,&cmd) 取得最近 ID 后按 ID 查终态，结合 monitor_status 的 revision、plan_error 和 restore_error 以及 probe_persistence_status 判断。历史仅保留八项，PR4 必须集中管理提交者并立即记录 ID。没有跨重启的命令历史。接收的 START 需要空闲，SELECT_MASK 需要已有计划，PAUSE 和 RESUME 各自要求运行和暂停。STOP 被接受后保持执行直到驱动确认，按 recovery_ms 重试。提交前超时请求取消，可能仍在清理。提交后不能取消，真正完成后才返回成功。若底层永远不返回，保留持有者并由维护人员复位。

| scheduler 字段 | 默认 | 范围及用途 |
|---|---:|---|
| command_ms | 4000 | 100–30000 ms，成功 START/APPLY 后用于后续命令 |
| ed_grace_ms | 100 | 10–2000 ms，ED 计划时间以外的等待 |
| ap_slots | 128 | 0–256，零关闭 AP 查询缓存 |
| ap_ttl_s | 600 | 1–86400 s，按最近观测淘汰 |
| fragment_slots | 8 | 1–8，扩展广播并行链数 |
| fragment_bytes | 1650 | 31–1650 B，单链上限 |

上述配置均经停稳重排生效。普通入口 24、ISR 短包 16、损失通知 32、去重 256、每信道 BSSID 128 和读者 4 为构建上限。AP 和分片在 PSRAM 池内预留最大空间，修改逻辑上限不会动态缩小池。BSSID 列表最多 96 个 12 位十六进制地址。手动列表先验证语法、频段和顺序，排除项不执行，剩余每一项都必须符合区域及 DFS 开关。固定模式只接受一个未排除信道。自动模式保留排除原因。monitor_estimate 给出全启用计划候选耗时、各协议微秒数、统计条数、单窗队列保守字节数、池大小和周期风险，忽略切换、重试与驱动拒绝。固定监听耗时仅算一次驻留。

### 记录与批次

PR3 建议独立订阅 OBS_CHANNEL | OBS_STATS 的类型位图。每条记录的主键依据 boot_id、session、revision、window_id 与协议和信道。全局 sequence 用于运行期增量游标，重启后按 boot_id 分段。持久化 ID 仍由 PR3 分配。显式按字段编码，整数建议小端、浮点缺失值转为有效位，不能持久化 sizeof 联合体。拒绝未知事件 Schema。Schema 2 旧日志无投递清单，完整性只能标记未知。

- generated 包含所有生成的信道记录和一条总表。batch_count 只算该读者筛选后的条数，batch_index 从 1 开始，在丢弃前分配。只订阅信道也有最后一项。delivery_window 是该句柄有匹配项的连续批号，重订阅从头开始。全被筛掉的窗口不分配投递批号。
- 消费者按 delivery_window 建位图。收到 1 到 batch_count 全部索引才算送达。下一个批号到达时封存有缺口的前批，跳过的批号记为整批丢失。队列读空后查询 monitor_queue，确认 queued 仍为零，再用 windows_expected 封存末批并补记缺失尾批。closed_window 给出最近匹配的生产窗口，lost_window 给出最近一次丢失涉及的生产窗口。没有任何记录幸存的中间批只能确认投递批号，无法重建其全部计划字段。未结束的生产窗口不会提前交付。undersized 计数单批超过容量的次数。
- 传输无缺口仍要读取 stats.incomplete、stale_callbacks、unassigned、各信道 incomplete、unavailable、failures、listen_us 和 dropped。零监听时间不支持推断空闲。payload_bytes 是当前 ABI 提供的成员范围，不是空中长度。detail 为 0 省略、1 解析、2 摘要、3 含 IQ，partial 标记已知截断。字段仍需检查 has_*、size、summary、raw 和有效位。
- capture_id 在申请窗口时增加。入口保存软件代号，已经退役的队列项及早于当前窗起点的项不进入新窗，损失在发现窗报告。四路按队首时间合并，不追溯改写已发记录。同一路乱序且跨过已关闭边界也按迟到处理。无 SDK 实例标识的 Wi-Fi、CSI、MAC 以回调时间为准，attribution_uncertain 表示同信道重开前在硬件中排队的帧仍可能迟到。不能据此推断硬件接收时刻。
- 按左闭右开区间结算。活动接收跨边界时只计至最后成功轮询，剩余区间在对应窗口计入 uncertain_us，速率和 airtime_fraction 为 NaN。正常封口以停止请求为界，提前停止以最后确认和发现时刻分割。每段只结算一次，即使下一次轮询确认正常，也不追补已发窗口。故各窗 listen_us 合计可能小于调度器最终 actual_us，coverage 只计确认部分。ED 完成使用 ISR 时间。v5.5.4 的 esp_ieee802154_ed_failed 为驱动弱钩子，失败不产生能量样本。没有终结通知时跳过隔离 ED，直到迟到终结通知或设备重启。
- esp_wifi_he_types.h 的 sig_len 表示 MPDU 长度，dump_len 排除 FCS。length、dumped、copied 分别保留三种长度。仅解析 min(sig_len−4, dump_len, 应用上限)，错误帧不复制。estimated_bytes / bytes 仅在有字节时定义。HT/VHT/HE 缺少可靠逐包聚合边界和共享开销信息，保留 unknown_bytes。
- monitor_ap_record(i,&ap) 按槽读取过滤和隐私处理后的缓存，按启动期 BSSID 指纹定位，去重前更新。保留已发现名称，load_us 为最近声明时间，signal.sum / samples 为均值。配置切换清空。monitor_ble_record 同样按槽查询。分片超时或槽耗尽后保守放弃该扫描实例剩余扩展链，下一实例恢复。bss_load 逐样本统计，bss_by_ap 每窗每信道按 BSSID 最后有效样本等权，samples 为零时不可用。
- 官方 AP 扫描需要 STA 或 APSTA 生命周期、异步扫描完成事件以及结果列表清理。PR4 统一接管联网状态后再接入仲裁并独立标记来源。当前只被动监听，独立主动和被动 AP 扫描均为 CAP_NO_BUILD。

### 接入示例

管理方在单一提交队列中执行以下操作。大对象由调用方在 PSRAM 分配。生产代码还需检查历史过期并向客户端返回错误。

```c
esp_err_t submit_plan(probe_config_t *edit, monitor_estimate_t *estimate,
                      monitor_command_t *ticket)
{
    esp_err_t rc = monitor_estimate(edit, estimate);
    if (rc) return rc;
    rc = probe_save(edit);
    if (rc == ESP_ERR_NOT_FINISHED || rc == ESP_ERR_TIMEOUT) {
        uint32_t id = rc == ESP_ERR_NOT_FINISHED ? probe_apply_ticket() : 0;
        esp_err_t query = monitor_command(id, ticket);
        if (query) return query;
    }
    return rc;
}
```

储存消费者可以用如下配置保留两批候选统计。即使有足够容量，也要按上述批号和索引检查实际交付。取消订阅前应先结算残缺批次。

```c
monitor_options_t opts = {
    .types = (1u << OBS_CHANNEL) | (1u << OBS_STATS),
    .capacity = 192, .overflow = DROP_LOW, .budget = 384 * 1024
};
monitor_subscription_t stream;
esp_err_t rc = monitor_subscribe_ex(&opts, &stream);
```

## 第三轮修订的事务和质量契约

加载和写入共用配置锁与同一条 APPLY 通道。保存、导入、恢复默认值先校验再写候选，加载只读。同步等待超时发生在提交点之前时请求取消并返回 ESP_ERR_TIMEOUT。提交点之后返回 ESP_ERR_NOT_FINISHED，调用者应立即保留 probe_apply_ticket() 返回的非零 ID。此时 SAVE_COMMITTED，probe_get 仍返回上一个已采用值，synchronized 为假。其他合法加载、保存、导入、恢复请求返回 ESP_ERR_INVALID_STATE，不排队，也不改选择键。PR4 应在同一管理队列中串行提交并保存 ID，不能把后来的忙错误当成自己的异步成功。

提交点前完成驱动准备、资源申请及取消检查。提交点后发布预备好的计划和新 revision，空闲路径的 pipeline_prepare(mask=0) 只释放资源。调度器在命令仍占用期间释放 view 锁，再由管理器核对未完成 ID 和最终结果。配置锁保护候选副本，重复或错误 ID 不会更新 RAM。只有成功写入并采用后才尝试发布一次 CONFIG_SAVED，单纯加载不发布。事件队列有限，事件不作为提交凭据。用 monitor_command(id, &cmd) 确认 CMD_FINISHED 和 ESP_OK，结合 SAVE_EFFECTIVE、synchronized 以及 monitor_status 的 revision 和计划核实。monitor_cancel(id) 只在提交前可接受。错误、回滚和故障恢复分别查 save_error、rollback_error 和 restore_error。

有效快照加载失败于运行时准备时，保留旧 RAM 值，报告 SAVE_DIVERGED，不改磁盘。恢复旧计划失败时以 MON_FAULT 为准。提交后的防御性错误路径同样保留旧 RAM 并报告分歧。损坏、缺失或不兼容快照沿用原来的失效和停止路径。磁盘选择键和断电恢复规则不变。

### PR3 消费规则

- 活动采集的零 capture ID 无效。四路 FIFO 对零、已退役或早于当前窗口的记录和损失通知都拒收，在发现窗记录 unassigned 和 stale。二者可能描述同一异常，不能相加计算包数。状态和统计事件仍可用零表示不属于单次采集。没有硬件实例标识时继续保留 attribution_uncertain。
- 局部丢包、BLE 分片损失、截断和未确认尾段在各自信道结算。无法归属的损失或全局故障保守标记全窗。所有信道结算后才汇总 OBS_STATS.incomplete。SAMPLE_INCOMPLETE 仍可有有效 frames 或 ed.samples。先检查 unavailable、failures、listen_us 和活动计数，再解读质量。SAMPLE_NONE 没有有效监听，SAMPLE_QUIET 表示有监听且未观察到活动。invalid 描述解析失败，unknown 描述无法估算 airtime 的帧。指标为 NaN 时存为缺失并保留原因，实际零值单独保存。
- 边界例子中最后确认 29.98 s，在 30 s 发布，30.02 s 才发现提前停止，两窗各有 20000 us 不确定时间。分母不可靠的速率和接收空口占比不可用。没有事后修正事件。调度器不会等待统计锁来更新轮询时间，竞争时可能采用更早的确认点。
- monitor_ap_record 的 changed_us 只跟踪已知名称、安全和声明的 PHY、信道与带宽变化。缺失声明沿用已知值，能力位按缓存期内正向发现累积，撤销可能直到 TTL、淘汰或重配才体现。load_us 单独跟踪最近 BSS Load，last_us 跟踪接收，RSSI、噪声、重试与接收速率不触发静态变化。
- 用 monitor_estimate 的 records 和 stats_queue_bytes 估计单个完整统计批次，按消费者最长停顿跨越的批次数留余量。96 条默认容量没有无损保证，混合原始流量时应独立订阅统计。按订阅实例和 delivery_window 检查 batch_index 的 1..batch_count，结合排空后的 windows_expected、last_expected、lost_window 检测整批和尾部丢失。中途重订阅建立新基线，不能拼接不同读者序号。存储键保留 boot_id、session、revision、window_id。筛选后的批数按该读者计算，投递缺口与采集质量独立保存。metadata_only 的省略体按 payload_bytes=0 和 detail=0 处理，partial 只描述提供的数据是否截断。
