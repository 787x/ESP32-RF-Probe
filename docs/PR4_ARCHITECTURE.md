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

后台操作只允许一份未释放授权。控制任务在发送队列消息前设置 ioBusy，固定 effective、目标集合及射频模式，复制进度到独立工作数组。从排队到接收完成通知，冲突修改、第二个后台操作和自动切换都会被拒绝或推迟。调用方应等待完成并重新读取版本。已发送的内容不可撤回。后台仅能执行 report、survey、net.test、ota.url、targets.migrate，出队重新检查准入。在途上报不支持中途换目标，完成后控制任务通过原子完成标志接收工作数组、释放授权并发布结果。具有时间约束的控制维护（`jobs_urgent_tick()`：限时扫描停止、轮数上限停止、PR3 `STOP_MONITOR` 空闲同步、`RF_HOME` 断网暂停、管理窗口到期协作取消慢速 I/O 以及 USB/BLE 本地周期推送）与普通后台调度分离，在 `ioBusy` 期间（非 `survey`）仍可及时执行，防止慢速服务器造成扫描无界延期；超期与窗口顺延原因通过 `deadlineOverruns`/`lastOverrunMs`/`windowDefers`/`lastDeferReason` 暴露。

### 3.2 异步事务

调度器识别已绑定的控制任务，在视图锁内记录真实票号并立即返回。其他 C 调用者及存储 STOP_MONITOR 保持原契约。控制任务每轮检查唯一未完成票据，其他冲突操作无法创建覆盖它的新实例。底层命令结束后才提交会话、运行号、轮数基线、暂停原因与运行期限。期限从调度器 finished_us 起算，包含暂停时间。预占先等停止完成，再接续新启动。失败的停止保留运行状态。存储独立停止后观察到空闲即清理旧授权。

同步与分离 APPLY 共享 adopt。成功采用时读取管理器正式快照、按需清空隐私缓存和更新计划、增加一次 rev，包括同值保存和 reload。SAVE_COMMITTED 尚未生效。SAVE_DIVERGED、配置失效或无法读取正式快照时停止新任务及网络操作，保留 USB 修复和诊断。CONFIG_SAVED 仅用于通知。新事务不能依赖查询来完成。服务重启参数仍取 startup。

任务和目标保留原数组、magic 和 CRC 布局（`jobs` 由 `JOB1` 升级为 `JOB2` 时自动无损迁移）。`plans.h` 在外部内存创建候选副本，写入、提交、重开只读并逐字节核对，成功才更新运行数组、记录 `adopted_crc`、清除对应运行进度并递增公共 rev。若提交报错且读回与原配置一致，保持 `PLAN_LOADED` 且不改变 rev；若读回不同于旧值或读取失败，标记为 `PLAN_QUARANTINED` 隔离态并在重读前禁止调度。后续 `reload_plan()` 读入临时缓冲并比对 `adopted_crc`：若实际 Flash 内容发生变化，采用新配置并**精确递增一次** rev；重复读取或无变化恢复不递增 rev。所有 `jobs.set/delete`、`targets.set/delete/migrate` 在执行 `rev` 校验前先调用 `ensure_loaded()`，确保持有过期 rev 的客户端必然收到 `ESP_ERR_INVALID_VERSION`。管理测试构建使用 `pr4_test` 的计划表，生产仍用 `pr4`。

## 4. 网络管理与统一射频授权

复用 `RadioArbiter` 的五种授权状态：`RF_MONITOR`、`RF_MANAGEMENT`、`RF_HOME`、`RF_SURVEY`、`RF_UPGRADE`。

| `net.policy` | 含义 | 行为与限制 |
| --- | --- | --- |
| `0` (`network-first`) | 联网优先 | 在线且仅监测 Wi-Fi 时进入 `RF_HOME` 监听当前工作信道；若启用 BLE/802.15.4 返回 `ESP_ERR_NOT_SUPPORTED` |
| `1` (`scan-first`) | 扫描优先 | 启动监测时关闭网络进入 `RF_MONITOR`，支持全协议/全信道跳频 |
| `2` (`time-slice`) | 分时轮换 | 按 `net.offline_s` 与 `net.window_s` 自动暂停监测进入管理窗口后恢复 |
| `3` (`fixed`) | 固定信道 | 在线且 `wifi_monitor.order=2`、仅 Wi-Fi 时进入 `RF_HOME` 保持管理连接并监听固定信道；离线时走 `RF_MONITOR` |
| `4` (`offline`) | 纯离线 | 不启动 Wi-Fi 网络管理，仅使用 USB/BLE |

- `status` 独立报告 `wifiStarted`、`staAssociated`、`gotIP`、`apReady`、`web`、`httpsRunning`、`recoveryAp`、`recoveryOffline`、`targetReachable`，以及区域一致性字段 `effectiveCountry`、`startupCountry`、`driverCountry`、`regionPending`、`driverCh24Start`、`driverCh24Count`、`driverMask5g`，不使用单一 `online` 掩盖状态。
- 部署区域（`region.country`）变更时，若 Wi-Fi 网络管理在线，控制面延迟 1.5 秒待响应发送后在 `MON_IDLE` 边界自动重初始化 Wi-Fi 驱动区域；在驱动区域与已采用区域未对齐期间（`regionPending=1`），`needs_restart()` 置位且 `network_grant()`/`survey_scan()` 拒绝启动不一致的射频操作。
- `survey` 支持 `active`、`hidden`、`channel`、`band`、`dwell`、`max`、`ssid`、`bssid`，并明确返回 `total`、`returned`、`truncated`。

## 5. 多目标上报、端到端归档确认与实时流

- `report.c` 支持 4 个有界网络目标：槽位 0 的基础发送字段（`enabled/url/topic/port/timeoutMs/periodS/retryS/batch/format/source/client/ackMode`）由全局 `target.*`/`reporting.*` 独占管理，`targets.set(id=0)` 仅允许修改扩展字段（`name/ackTopic/token/types/protocol/band/channel`），对全局字段返回 `ESP_ERR_NOT_SUPPORTED` 以防静默覆盖；槽位 1–3 经 `targets.list/set/delete` 持久化至 NVS `pr4/targets` + CRC32。主目标可靠归档配置保存前经 `report_validate_primary()` 严格加载扩展表并传播加载错误，若重载隔离配置导致 Revision 变化则拒绝过期修订号。
- 所有慢速 HTTP/HTTPS/MQTT/MQTTS/UDP 上报及归档迁移核验均在 `io-rpc` 任务异步执行，不阻塞 `rpc` 控制面；管理窗口到期时可通过原子取消标志协作中止在途批量同步。
- 可靠历史以设备端已持久化 ACK 为唯一重试起点，支持通过 `targets.migrate` 在验证新接收端持久完整前缀（`MIGRATE PREFIX`）后安全迁移绑定，或切换至未使用逻辑客户端建立独立新归档，不伪造确认、不自动擦除历史。
- `streams.c` 实时管线按 `limits.live` 在 PSRAM 分配主环形缓冲，并单独维护 32 条高优先级统计环（`OBS_STATS`/`OBS_CHANNEL`/`OBS_ED`，通过 `live` 参数 `priority: true` 读取），防止高频帧/CSI 挤掉信道统计；隐私配置变更时自动清空实时缓存与已完成 RPC 应答缓存。

## 6. 多任务调度与 OTA 兼容语义

- `jobs.c` 支持 8 个有界持久化任务（槽位 0 基础计划字段由 `job.*` 独占，`jobs.set(id=0)` 仅修改扩展重试/冲突/优先级字段；槽位 1–7 经 `jobs.list/set/delete/run/cancel` 持久化至 NVS `pr4/jobs` + CRC32，`JOB1 -> JOB2` 自动迁移）。
- 排队任务（`queued_job`）与抢占替换任务（`replace_job`）绑定槽位 ID、`plan_gen`、实例序号、触发源、日历日期及过期期限；`jobs_urgent_tick()` 在 I/O 租约期间仍可执行限时停止，但停止完成后绝不绕过活动 I/O 租约启动下一任务，而是保持 `QSTATE_WAITING_RES` 待租约释放后由 `jobs_tick()` 重新验准入再启动；槽位修改/删除/重用、相关计划变更、`STOP_MONITOR` 与用户取消均立即使旧排队请求失效。
- 日历任务 `missPolicy=1`（窗口内重试）在排队或异步提交期间不提前持久化预留日期，仅在实际启动、上报成功或重试耗尽后调用 `reserve_day()` 并传播 NVS 写入错误；`maxRetries=0` 明确表示首次尝试后 0 次重试（不回退为默认值）；`jobs.cancel` 为运行期取消（返回 `persistent: 0`，重启不保留），持久禁用使用 `enabled=false`。
- 自动调度按槽位与当前计划代次排除已有排队、替换、启动和上报实例。日期与过期时刻随实例保留，重复检查不续期。高优先级替换和启动失败由持有实例的路径结算一次。日历补执行仅在成功或重试耗尽后写入日期。
- 主任务运行期代次由扩展计划持久代次加本次启动内的全局 `job.*` 采用次数组成。采用时撤销旧等待项并重置未来触发状态，当前运行编号、限时与暂停恢复权独立保留。重新读入扩展计划不会覆盖全局采用次数。日期校验仍基于合并后的配置内容，持久格式不变。
- 无线活跃度触发按协议逐项保存接收与实际监听计数。满一秒才结算一次，未满时保留上次结果。间隔达到两秒、暂停恢复、会话或掩码改变、计数倒退均重建基线。未获选的资格在下一次窗口结算时重新判定。
- `update.c` 支持上传会话 ID（`otaSession`）、重复分块幂等重试、流式镜像头收集（`OTA_HDR_NEED = 288 B`，允许合法镜像头跨任意短网络读取块传输，校验通过后才写入 Flash）、异步 `ota.url` + 实时 `ota.cancel` 信号。
- 客户端上传由控制任务独占，URL 升级由后台独占。句柄、SHA-256 上下文、写入偏移和清理属于同一个执行者。取消与校验提交通过原子阶段转换竞争。URL 取消仅发出请求，阻塞读返回后由下载任务检查取消和期限，提交后拒绝取消。分块上传在 90 秒无进展后由控制任务主动释放。
- 待验证启动在 probe_start 之前创建临时 ota-verify 任务（4096 B）。观察初始化结果、控制心跳、配置持久化同步、历史索引不再扫描、内部堆至少 16 KiB、连续块至少 8 KiB。10 秒后允许确认，60 秒仍不健康则调用一次回滚 API。路由器与远端服务不参与判断。回滚调用失败时记录 verifyFailed 和 otaError。缺少可用管理任务时需使用本地串口日志及刷写恢复。
- HTTPS 身份保存在独立 NVS Blob pr4/tls1，约 5 KiB。USB 导入检查 PEM、密钥配对、提交及回读，启动时加载固定快照。旧仓库私钥按已泄露处理。无有效身份时拒绝启动 HTTPS，禁止回退到 HTTP。未启用 Flash 加密的设备不能抵御本地物理读取。

- **跨版本限制**：普通应用 OTA 不会更新 bootloader；PR3（Schema v7）升级到 PR4（Schema v9）时，未确认前不主动改写 NVS，旧固件回滚后仍可读取原 v7 配置与 HR3/HM3 历史；一旦在 PR4 上提交新配置写入 Schema v9，降级回旧固件将因 Schema 版本不兼容而拒绝加载（需保留 USB 恢复入口）。

## 7. PR5 接入接口

PR5（Country IE Beacon 测试）可直接复用：
1. `radio_grant()`：扩展 `RF_BEACON` 授权，在 `MON_IDLE` 边界切换，与网络/监测/OTA 互斥；
2. `rpc.c` `dispatch()`：新增 `beacon.*` 命令并更新 `cap.beacon = 1`；
3. `probe_gate_required()` / `probe_gate_confirm()`：沿用已有 RF Gate 持久化语义，无需新增额外解锁层。
