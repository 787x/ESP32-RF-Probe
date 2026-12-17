# ESP32-C5 RF Probe · PR4 架构与接口说明

## 1. 模块划分与任务所有权

PR4 在 PR1–PR3（配置、无线监测调度、HR3/HM3 离线存储）之上建立统一管理控制平面，通过 USB Serial/JTAG、BLE GATT、HTTP/HTTPS 与 WebSocket 共用同一套 RP1 协议与业务逻辑。

### 1.1 任务与栈预算（ESP-IDF v5.5.4 / ESP32-C5）

| 任务 | 栈大小 | 优先级 | 职责 | 关键缓冲归属 |
| --- | --- | --- | --- | --- |
| `usb-rpc` (`links.c`) | 3584 B | 4 | 原生 USB Serial/JTAG 帧收发、CRC32 校验、本地推送出队 | `serial_in/out` 位于 PSRAM |
| `rpc` (`links.c`) | 9216 B | 3 | 快速控制面命令执行（状态、配置、启停、实时、历史查询、多任务/目标管理）、GATT 维护与周期 `ota_tick`/`network_tick`/`jobs_tick`/`report_tick`/`live_tick` | 12 槽 RP1 请求/应答缓冲、cJSON 钩子均位于 PSRAM |
| `io-rpc` (`links.c`) | 6144 B | 2 | 慢速阻塞 I/O（`ota.url`、`report`、`survey`、`net.test` 及后台定时上报），避免阻塞控制平面 | HTTP/MQTT 缓冲按需在 PSRAM 分配 |
| `httpd` / `httpsd` | 5120 B / 7168 B | IDF 默认 | 静态 Web UI（嵌入式 `index.html`）、`POST /rpc`、`GET /ws` | `http_in/out` 位于 PSRAM |
| `radio` / `parser` / `history` | PR2–PR3 既有 | PR2–PR3 | 射频时间片、帧解析、PSRAM 缓存与 Flash 批量写入 | 遵守 PR2/PR3 内存边界 |

> [!NOTE]
> `main/main.c` 即使在 `probe_start()` 返回降级或配置错误时仍会启动 `management_start()`。若 `probe_get()` 失败，管理层回退到安全的 `probe_defaults()`（Wi-Fi/BLE 关闭），保留原生 USB 诊断与配置恢复通道；绝不自动擦除 NVS 或 history 分区。`management_start()` 任一阶段失败时通过 `cleanup_management()` 释放全部任务、队列、互斥锁、缓冲与 USB 驱动。

## 2. 内存准入与资源边界

- `memory_available(extra)` 同时检查：
  1. 内部 8-bit 堆剩余 `> limits.internal_kib * 1024 + extra`；
  2. 内部 8-bit 最大连续块 `>= (extra >= 18000 ? 9216 : 8192)`；
  3. PSRAM 剩余 `> limits.external_kib * 1024`。
- 低内存状态下不再使用字符串匹配判断 `status`，而是解析 JSON 顶层 `"cmd"`，仅放行 USB 本地通道或关键控制命令（`status`、`cap`、`task`、`stop`、`cancel`、`ota.cancel`、`reboot`）。
- cJSON 使用 PSRAM 分配器，且 `rpc_run()` 校验关键字段写入与 `cJSON_PrintPreallocated()` 返回值，避免分配失败时返回缺字段的伪成功 JSON。

## 3. 配置系统（Schema v9）与生效语义

- 保持双槽 NVS Blob（`cfgA1`/`cfgB1` + `snapshot` 选择键 + CRC32）和 `PROBE_TEXT_MAX = 8192` 布局，兼容 v1–v8 到 v9 的无损迁移：
  - `v1–v8 -> v9`：自动补齐 v9 新增字段默认值；原先预留的 `reporting.pull`（默认 1）、`reporting.format`（默认 2=JSONL）在迁移时赋新默认值。
  - `transport.usb` 仍保持保留位以兼容 PR1 回归契约（USB 本地恢复不可关闭）。
- v9 启用/新增字段：
  - `reporting.pull`（live，关闭后禁止非 USB 远程拉取 `history`/`live`/`table`）
  - `reporting.format`（live，`binary|cbor|jsonl|csv`）
  - `reporting.usb_mode` / `reporting.ble_mode`（live，`status|summary|stats`）
  - `reporting.ack_mode`（live，`manual|auto` 决定是否接收端归档确认后自动调用 `history_ack`）
  - `transport.usb_chunk`（boot，64–4096 B）、`transport.ble_chunk`（live，20–512 B）
  - `net.recovery`（boot，`retry|ap|offline`）、`net.https`（boot，启用已配置身份的 HTTPS，绝不静默降级为 HTTP）、`net.connect_s`（boot，5–120 s）
  - `limits.survey`（live，8–128 条 AP 扫描上限）
- 区分 `startup`（本次启动生效快照）、`effective`（当前已提交运行快照）与 `pendingRestart`；`import` 支持 `keepSecrets: true` 在回导脱敏配置时保留现有网络密码。
### 3.1 控制任务与后台操作

控制任务独占运行配置、任务实例、目标表、业务票据与 RP1 完成发布。USB、GATT 和 HTTP 经同一请求表接入。请求表互斥量保护受理、发布和读取，网络调用期间不持有该锁。

后台操作只允许一份未释放授权。控制任务在发送队列消息前设置 ioBusy，固定 effective、目标集合及射频模式，复制进度到独立工作数组。从排队到接收完成通知，冲突修改、第二个后台操作和自动切换都会被拒绝或推迟。调用方应等待完成并重新读取版本。已发送的内容不可撤回。后台仅能执行 report、survey、net.test、ota.url，出队重新检查准入。在途上报不支持中途换目标，完成后控制任务通过原子完成标志接收工作数组、释放授权并发布结果。用户停止监测与上报完成分别跟踪，调查期间不允许停启竞争。长传输可能推迟周期维护及定时任务，用户仍可查询状态。

### 3.2 异步事务

调度器识别已绑定的控制任务，在视图锁内记录真实票号并立即返回。其他 C 调用者及存储 STOP_MONITOR 保持原契约。控制任务每轮检查唯一未完成票据，其他冲突操作无法创建覆盖它的新实例。底层命令结束后才提交会话、运行号、轮数基线、暂停原因与运行期限。期限从调度器 finished_us 起算，包含暂停时间。预占先等停止完成，再接续新启动。失败的停止保留运行状态。存储独立停止后观察到空闲即清理旧授权。

同步与分离 APPLY 共享 adopt。成功采用时读取管理器正式快照、按需清空隐私缓存和更新计划、增加一次 rev，包括同值保存和 reload。SAVE_COMMITTED 尚未生效。SAVE_DIVERGED、配置失效或无法读取正式快照时停止新任务及网络操作，保留 USB 修复和诊断。CONFIG_SAVED 仅用于通知。新事务不能依赖查询来完成。服务重启参数仍取 startup。

任务和目标保留原数组、magic 和 CRC 布局。plans.h 在外部内存创建候选副本，写入、提交、重开只读并逐字节核对，成功才更新运行数组、清除对应运行进度并递增公共 rev。若提交报错但读回不同于旧值，标记未加载并在重读前禁止调度。重读以实际 Flash 为准，应用需重新列举。缺键才表示空表，损坏和暂时错误保留错误码并限频重试。管理测试构建使用 pr4_test 的计划表，生产仍用 pr4。

## 4. 网络管理与统一射频授权

复用 `RadioArbiter` 的五种授权状态：`RF_MONITOR`、`RF_MANAGEMENT`、`RF_HOME`、`RF_SURVEY`、`RF_UPGRADE`。

| `net.policy` | 含义 | 行为与限制 |
| --- | --- | --- |
| `0` (`network-first`) | 联网优先 | 在线且仅监测 Wi-Fi 时进入 `RF_HOME` 监听当前工作信道；若启用 BLE/802.15.4 返回 `ESP_ERR_NOT_SUPPORTED` |
| `1` (`scan-first`) | 扫描优先 | 启动监测时关闭网络进入 `RF_MONITOR`，支持全协议/全信道跳频 |
| `2` (`time-slice`) | 分时轮换 | 按 `net.offline_s` 与 `net.window_s` 自动暂停监测进入管理窗口后恢复 |
| `3` (`fixed`) | 固定信道 | 在线且 `wifi_monitor.order=2`、仅 Wi-Fi 时进入 `RF_HOME` 保持管理连接并监听固定信道；离线时走 `RF_MONITOR` |
| `4` (`offline`) | 纯离线 | 不启动 Wi-Fi 网络管理，仅使用 USB/BLE |

- `status` 独立报告 `wifiStarted`、`staAssociated`、`gotIP`、`apReady`、`web`、`httpsRunning`、`recoveryAp`、`recoveryOffline`、`targetReachable`，不使用单一 `online` 掩盖状态。
- `survey` 支持 `active`、`hidden`、`channel`、`band`、`dwell`、`max`、`ssid`、`bssid`，并明确返回 `total`、`returned`、`truncated`。

## 5. 多目标上报、端到端归档确认与实时流

- `report.c` 支持 4 个有界网络目标（槽位 0 与 `target.*`/`reporting.*` 同步，槽位 1–3 经 `targets.list/set/delete` 持久化至 NVS `pr4/targets` + CRC32）。
- 所有慢速 HTTP/HTTPS/MQTT/MQTTS/UDP 上报均在 `io-rpc` 任务异步执行，不阻塞 `rpc` 控制面。
- 可靠历史以设备端已持久化 ACK 为唯一重试起点。传输、接收端确认、设备持久化三条进度独立。接收端按设备硬件 ID、generation、客户端及记录 ID 幂等保存。仅完整前缀可确认，缺口阻断同步。跨代清空目标进度，单个客户端只能绑定一个可靠目标。HTTPS 和 MQTTS 的确认要求见协议文档。尽力发送只更新本次启动的查询位置。
- `streams.c` 实时管线按 `limits.live` 在 PSRAM 分配主环形缓冲，并单独维护 32 条高优先级统计环（`OBS_STATS`/`OBS_CHANNEL`/`OBS_ED`，通过 `live` 参数 `priority: true` 读取），防止高频帧/CSI 挤掉信道统计；隐私配置变更时自动清空实时缓存与已完成 RPC 应答缓存。

## 6. 多任务调度与 OTA 兼容语义

- `jobs.c` 支持 8 个有界持久化任务（槽位 0 与 `job.*` 同步，槽位 1–7 经 `jobs.list/set/delete/run` 持久化至 NVS `pr4/jobs` + CRC32），支持周期、日历（含每日时间窗与按任务+计划代次隔离的持久化触发标记）、低空间与写错误触发，支持 `skip`/`preempt`/`reject` 冲突策略。日历按计划指纹和本地日号在执行前持久化预留。写入失败时不启动。预留后断电或执行失败会跳过这次机会，避免重复。
- `update.c` 支持上传会话 ID（`otaSession`）、重复分块幂等重试、异步 `ota.url` + 实时 `ota.cancel` 信号。
- 客户端上传由控制任务独占，URL 升级由后台独占。句柄、SHA-256 上下文、写入偏移和清理属于同一个执行者。取消与校验提交通过原子阶段转换竞争。URL 取消仅发出请求，阻塞读返回后由下载任务检查取消和期限，提交后拒绝取消。分块上传在 90 秒无进展后由控制任务主动释放。
- 待验证启动在 probe_start 之前创建临时 ota-verify 任务（4096 B）。观察初始化结果、控制心跳、配置持久化同步、历史索引不再扫描、内部堆至少 16 KiB、连续块至少 8 KiB。10 秒后允许确认，60 秒仍不健康则调用一次回滚 API。路由器与远端服务不参与判断。回滚调用失败时记录 verifyFailed 和 otaError。缺少可用管理任务时需使用本地串口日志及刷写恢复。
- HTTPS 身份保存在独立 NVS Blob pr4/tls1，约 5 KiB。USB 导入检查 PEM、密钥配对、提交及回读，启动时加载固定快照。旧仓库私钥按已泄露处理。无有效身份时拒绝启动 HTTPS，禁止回退到 HTTP。未启用 Flash 加密的设备不能抵御本地物理读取。

- **跨版本限制**：普通应用 OTA 不会更新 bootloader；PR3（Schema v7）升级到 PR4（Schema v9）时，未确认前不主动改写 NVS，旧固件回滚后仍可读取原 v7 配置与 HR3/HM3 历史；一旦在 PR4 上提交新配置写入 Schema v9，降级回旧固件将因 Schema 版本不兼容而拒绝加载（需保留 USB 恢复入口）。

## 7. PR5 接入接口

PR5（Country IE Beacon 测试）可直接复用：
1. `radio_grant()`：扩展 `RF_BEACON` 授权，在 `MON_IDLE` 边界切换，与网络/监测/OTA 互斥；
2. `rpc.c` `dispatch()`：新增 `beacon.*` 命令并更新 `cap.beacon = 1`；
3. `probe_gate_required()` / `probe_gate_confirm()`：沿用已有 RF Gate 持久化语义，无需新增额外解锁层。
