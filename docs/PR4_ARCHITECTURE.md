# ESP32-C5 RF Probe · PR4 架构与接口说明

## 1. 模块划分与任务所有权

PR4 在 PR1–PR3（配置、无线监测调度、HR3/HM3 离线存储）之上建立统一管理控制平面，通过 USB Serial/JTAG、BLE GATT、HTTP/HTTPS 与 WebSocket 共用同一套 RP1 协议与业务逻辑。

### 1.1 任务与栈预算（ESP-IDF v5.5.4 / ESP32-C5）

| 任务 | 栈大小 | 优先级 | 职责 | 关键缓冲归属 |
| --- | --- | --- | --- | --- |
| `usb-rpc` (`links.c`) | 3584 B | 4 | 原生 USB Serial/JTAG 帧收发、CRC32 校验、本地推送出队、触发 `gatt_tick()` | `serial_in/out` 位于 PSRAM |
| `rpc` (`links.c`) | 9216 B | 3 | 快速控制面命令执行（状态、配置、启停、实时、历史查询、多任务/目标管理）、周期 `ota_tick`/`network_tick`/`jobs_tick`/`report_tick`/`live_tick` | 12 槽 RP1 请求/应答缓冲、cJSON 钩子均位于 PSRAM |
| `io-rpc` (`links.c`) | 6144 B | 2 | 慢速阻塞 I/O（`ota.url`、`report`、`survey`、`net.test` 及后台定时上报），避免阻塞控制平面 | HTTP/MQTT 缓冲按需在 PSRAM 分配 |
| `httpd` / `httpsd` | 5120 B / 7168 B | IDF 默认 | 静态 Web UI（嵌入式 `index.html`）、`POST /rpc`、`GET /ws` | `http_in/out` 位于 PSRAM |
| `radio` / `parser` / `history` | PR2–PR3 既有 | PR2–PR3 | 射频时间片、帧解析、PSRAM 缓存与 Flash 批量写入 | 遵守 PR2/PR3 内存边界 |

> [!NOTE]
> `main/main.c` 即使在 `probe_start()` 返回降级或配置错误时仍会启动 `management_start()`。若 `probe_get()` 失败，管理层回退到安全的 `probe_defaults()`（Wi-Fi/BLE 关闭），保留原生 USB 诊断与配置恢复通道；绝不自动擦除 NVS 或 history 分区。`management_start()` 任一阶段失败时通过 `cleanup_management()` 释放全部任务、队列、互斥锁、缓冲与 USB 驱动。

## 2. 内存准入与资源边界

- `memory_available(extra)` 同时检查：
  1. 内部 8-bit 堆剩余 `> limits.internal_kib * 1024 + extra`；
  2. 内部 8-bit 最大连续块 `>= max(8192, extra)`；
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
  - `net.recovery`（boot，`retry|ap|offline`）、`net.https`（boot，启用 ECDSA P-256 HTTPS，绝不静默降级为 HTTP）、`net.connect_s`（boot，5–120 s）
  - `limits.survey`（live，8–128 条 AP 扫描上限）
- 区分 `startup`（本次启动生效快照）、`effective`（当前已提交运行快照）与 `pendingRestart`；`import` 支持 `keepSecrets: true` 在回导脱敏配置时保留现有网络密码。
- `finish_command()` 具备有界等待预算（`min(max(command_ms, 1000), 8000)` ms）；超预算时返回 `ESP_ERR_NOT_FINISHED` 与底层 `ticket`，不假报失败，客户端可通过 `{"cmd":"task","ticket":N}` 查询终态。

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

- `report.c` 支持 4 个有界网络目标（槽位 0 与 `target.*`/`reporting.*` 双向同步，槽位 1–3 经 `targets.list/set/delete` 持久化至 NVS `pr4/targets` + CRC32）。
- 所有慢速 HTTP/HTTPS/MQTT/MQTTS/UDP 上报均在 `io-rpc` 任务异步执行，不阻塞 `rpc` 控制面。
- **应用层归档确认协议**：
  - HTTP 2xx / MQTT PUBACK / UDP 发送成功仅推进 `sentThrough`，**绝不**推进 `history_ack`。
  - 仅当未加过滤条件且 `ack_mode=1`、接收端在 SQLite `WAL + synchronous=FULL` 持久化并核验连续完整前缀后返回：
    `{"ack":{"generation":"...","client":0,"through":"...","confirm":"DURABLE PREFIX"}}`
    设备才在批次结束时合并调用 `history_ack()` 并更新 `ackedThrough`。
- `streams.c` 实时管线按 `limits.live` 在 PSRAM 分配主环形缓冲，并单独维护 32 条高优先级统计环（`OBS_STATS`/`OBS_CHANNEL`/`OBS_ED`，通过 `live` 参数 `priority: true` 读取），防止高频帧/CSI 挤掉信道统计；隐私配置变更时自动清空实时缓存与已完成 RPC 应答缓存。

## 6. 多任务调度与 OTA 兼容语义

- `jobs.c` 支持 8 个有界持久化任务（槽位 0 与 `job.*` 同步，槽位 1–7 经 `jobs.list/set/delete/run` 持久化至 NVS `pr4/jobs` + CRC32），支持周期、日历（含每日时间窗与按任务+计划代次隔离的持久化触发标记）、低空间与写错误触发，支持 `skip`/`preempt`/`reject` 冲突策略。日历任务仅在真正启动成功（或策略为 `skip`）时消费当日触发机会。
- `update.c` 支持上传会话 ID（`otaSession`）、重复分块幂等重试、异步 `ota.url` + 实时 `ota.cancel` 信号。
- 首次启动验证窗口（`ota_tick`）：10 秒后检查 `CONFIG_READY`、history 非扫描态、内部堆 `>= 16 KiB` 且最大连续块 `>= 8 KiB` 后确认有效；若 60 秒仍不健康则自动触发回滚。待验证期间禁止修改配置、任务和上报目标，防止破坏旧版本兼容性。
- **跨版本限制**：普通应用 OTA 不会更新 bootloader；PR3（Schema v7）升级到 PR4（Schema v9）时，未确认前不主动改写 NVS，旧固件回滚后仍可读取原 v7 配置与 HR3/HM3 历史；一旦在 PR4 上提交新配置写入 Schema v9，降级回旧固件将因 Schema 版本不兼容而拒绝加载（需保留 USB 恢复入口）。

## 7. PR5 接入接口

PR5（Country IE Beacon 测试）可直接复用：
1. `radio_grant()`：扩展 `RF_BEACON` 授权，在 `MON_IDLE` 边界切换，与网络/监测/OTA 互斥；
2. `rpc.c` `dispatch()`：新增 `beacon.*` 命令并更新 `cap.beacon = 1`；
3. `probe_gate_required()` / `probe_gate_confirm()`：沿用已有 RF Gate 持久化语义，无需新增额外解锁层。
