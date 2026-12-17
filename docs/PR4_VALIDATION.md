# ESP32-C5 RF Probe · PR4 验证报告

## 调度专项验收 · 固件源码 `cdf52fd`

基线 `e78eb92`，测试脚本 `8bd62d9`，证据位于 [scheduler](evidence/pr4/scheduler/)。本轮仅调整任务调度及诊断，未改变分区、持久格式、RF Gate、存储和 OTA 实现。

- [构建记录](evidence/pr4/scheduler/builds.txt) 记录完整源码提交、三个 sdkconfig 和镜像 SHA-256。ESP-IDF v5.5.4 增量构建及分区检查通过。正式版 2,009,392 B，单槽剩余 2,184,912 B。无 CSI 版 2,007,456 B。以下 COM6 功能测试使用 2,009,744 B 的隔离管理版，配置与计划使用 pr4_test，历史沿用同一测试数据分区。已在测试前备份 16 MiB Flash。
- [主机 ASan](evidence/pr4/scheduler/host.txt) 运行 `python -B tests/check_pr4.py`，覆盖 200 次重复检查不改变实例与期限、重试耗尽与实际延迟重试、替换、主槽代次与不确定提交重读、25 ms 轮询和驻留切换、无监听、暂停、回绕、跨窗口延迟、掩码切换和未获选资格过期。保留 ACK、MQTT、OTA、NVS 故障替身回归。
- [pr4_final_checks.py](evidence/pr4/scheduler/final_checks.txt) 通过。自动周期主计划失效、日历等待与取消分别验证。A 的设备单调启动完成时间由 `stopAt - 4000` 得到 8829 ms，停止完成记录为 12966 ms，实际持续 4137 ms，要求 4000–4500 ms。9113 ms 观测到租约，停采后仍在租约内且 B 保持原实例。21683 ms 首次观测空闲，B 在 21669 ms 完成启动。租约时间是约 100 ms 加串口往返时间间隔的轮询观测，释放与启动可以落在同一轮询间隔。B 必须是槽 4、代次 15、实例 3，进入 ACTIVE，运行与会话均由 2 变为 3，队列清空且仅执行一次。
- [异步事务](evidence/pr4/scheduler/transactions.txt) 与 [Edge 本地 USB 桥](evidence/pr4/scheduler/web.txt) 通过，含迟到终态、停止失败、Revision、223 个 Schema 字段检查及 12 个手机布局。未切换主机 WLAN。
- 中间版本 `c0dc303` 的计时检查未通过。排查发现 PR2 驻留转换会出现 READY 等中间状态。最终版仅用实际监听增量计入活动，并把日历等待检查与 4 秒验收分开，保留严格的 B 身份与运行态断言。
- [pr4_lease.py](evidence/pr4/scheduler/lease.txt) 重跑通过。在途操作互斥、目标复用、URL OTA 取消和不匹配的 TLS 密钥拒绝均符合预期。首次运行时 PowerShell 展开字符串参数导致保留选项失效，原脚本写入了测试证书。重启前已从本次 Flash 备份恢复原证书和私钥，回读及重启后指纹均与原值一致。脚本现默认保留证书，只有明确指定 `--replace-tls` 才执行替换。
- [pr4_schedule_window.py](evidence/pr4/scheduler/window.txt) 通过。周期主任务自动启动，30 秒离线与 10 秒管理窗口轮换，首次暂停时关闭未来触发并将未来时长改为 12 秒。原任务两次恢复均保持同一会话、运行编号和期限，实测 105110 ms 后停采。51 次状态采样，历史 high 增长 317，flush 成功，写入错误为 0。Wi-Fi、BLE、802.15.4 RX、ED 的有效时间分别为 9066011、17131255、7348356、76571 µs，总计 33.622193 秒，结束时各 lost 均为 0。802.15.4 MAC 接收数为 0。内部堆最低 13268 B，轮询观测最大连续块最小 10240 B，PSRAM 最低 4713756 B，RPC、radio、parser 栈最低余量分别为 880、2172、4472 B。此长度覆盖两次完整暂停恢复和限时结束，不验证长期稳定性。RPC 栈和内部堆余量仍需关注。
- [正式版 USB OTA](evidence/pr4/scheduler/release.json) 已从待验证进入 `ota_1` 已确认状态。与测试前完整备份核对，正式配置导出文本与原选中槽一致，TLS 证书指纹一致，历史 generation 不变，索引完整，high=19747。
- 外部 STA/AP 客户端、真实 HTTPS/MQTTS 归档、独立 802.15.4 MAC 源、受控无线活动信号本轮 NOT RUN。旧版 1816.86 秒长测、Flash 回收和回滚证据仅对应下列各自的源码。

---

## 0. 历史验收（提交 `759c690`）

本轮修复并实机验证以下收敛缺陷：
1. **排队任务遵守 I/O 租约与身份绑定**：`jobs.c` 将单整数 `queued_job_id`/`replacement` 替换为携带 `id`/`plan_gen`/`instance_id`/`trigger`/`manual`/`cal_day`/`expire_at` 的 `pending_job_t` 与 `queueState`；`jobs_complete(STOPPING)` 在活动 I/O 租约期间不再绕过租约启动下一任务，而是保持 `QSTATE_WAITING_RES` 待租约释放后由 `jobs_tick()` 重新验准入再启动；槽位修改/删除/重用、配置重采、`STOP_MONITOR`、用户取消与超时均立即使旧排队请求失效。
2. **日历任务排队与 `reserve_day()` 语义**：`missPolicy=1`（窗口内重试）在任务仅进入队列时不再提前调用 `reserve_day()`，仅在实际启动或上报完成后持久化预留并传播 NVS 错误；明确区分至多一次（`missPolicy=0`）、窗口内重试（`1`）与超时跳过（`2`）。
3. **主目标（槽位 0）与主任务（槽位 0）所有权统一**：`targets.set(id=0)` 仅允许修改扩展字段（`name/ackTopic/token/types/protocol/band/channel`），对全局 `target.*`/`reporting.*` 管理的字段显式返回 `ESP_ERR_NOT_SUPPORTED`（262），消除保存后被 `sync_primary_target()` 静默覆盖的问题；`jobs.set(id=0)` 开放自动启动及主任务扩展重试配置，同时拒绝覆盖 `job.*` 字段；Web UI 同步收口。
4. **主目标预检错误传播与 Revision 复检**：`report_validate_primary()` 传播 `targets_ensure_loaded()` 的实际错误且在 `io_busy()` 且未加载时拒绝放行；`rpc.c` `config()` 在预检后再次比对 `rev != revision`，防止隔离重载递增 Revision 后过期请求通过。
5. **无线活跃度触发（`trigger=5`）统计语义**：按 `mask` 限定对应协议，绑定监测 `session` 与连续 1 秒有效监听窗口（`dlisten > 0`），计数器重置/回绕/暂停均重置基线且不产生虚假触发，仅由优先级胜出任务消费基线。
6. **`maxRetries=0` 与运行期取消语义**：移除 `max_retries ?: 3` 隐式回退，`maxRetries=0` 明确表示首次尝试后 0 次重试；`jobs.cancel` 返回 `persistent: 0` 明确仅当前启动有效，持久禁用使用 `enabled=false`。
7. **Flash 回收旧证据根因定位与完整实机补测**：原 `18185f0` 的 `reclaim.txt` 失败根因为 `history.c:183` 校验 `INTERNAL >= storage.internal_kib (32 KiB)`，在 SoftAP + BLE GATT 或 `mask=7` 全协议扫描后剩余内部堆低于 32 KiB 导致 `history_stage()` 正常返回 `ESP_ERR_NO_MEM`（`phase: 6`）；`reclaim-post.txt` 则是对已取消保护的范围重复 `unprotect` 导致 `ESP_FAIL`。保留两份旧失败日志，并在 `759c690` 上通过关闭非必要 BLE 管理传输（`transport.ble=0`，空闲内部堆 `67,832 B` / 连续块 `51,200 B`）完成从头到尾零错误的实机 Flash 回收与 `STOP_MONITOR` 验证（`reclaim-clean.txt`）。

### 0.1 最终构建与分区检查（`759c690`）

| 构建变体 | 固件体积 | 4 MiB OTA 槽余量 | 镜像 SHA-256 | 分区检查 |
| --- | ---: | ---: | --- | --- |
| `build-p4release`（正式固件，含 CSI/HTTPS） | 2,009,584 B | 2,184,720 B (52%) | `53C3C44232460BB3604325410299FEC1FDDF0AAE8360FE1BEC5FBF77E0E3E8E0` | **PASS** |
| `build-p4nocsi`（无 CSI） | 2,007,648 B | 2,186,656 B (52%) | `86857DDA0BAC5EB208D5787A5A9103F8F9D1F0A8867F202D051FD1D028E01AA5` | **PASS** |
| `build-mgmt`（隔离管理测试） | 2,009,920 B | 2,184,384 B (52%) | `2CBCBED5FFFF4CC53A185460A834B96D3ADE7CCA37F6F43FC9596BDBFC36C7D2` | **PASS** |

### 0.2 主机回归测试（`759c690`，ASan）

- 证据：`docs/evidence/pr4/final/host-v2.txt`
- `python -B tests/check_pr4.py`（`pr4_host.c` + 新增 `pr4_jobs_host.c`）：**PASS** — 覆盖排队任务在活动 I/O 租约期间等待并在租约释放后启动、槽位删除/重用/修改/`plan_gen` 失效、高优先级替换、过期淘汰、日历重试排队不提前预留、`reserve_day` NVS 写错报告、`maxRetries=0`、`trigger=5` 会话重置/暂停/优先级保留、`report_validate_primary` 加载错误传播与隔离重载递增 Revision、URL OTA 跨短块镜像头流式校验、MQTT 分片与归档确认。
- `python -B tests/check_history.py` & `python -B tests/pr4_archive.py`：**PASS** — 10,020 条参考账本、SQLite 回滚、4 种 C 导出格式、`verify-prefix` 迁移与 9 项反向测试全部通过。

### 0.3 实机验证（`759c690`，ESP32-C5-N16R8 on `COM6`）

| 测试项 | 证据文件 | 结果与实测数据 |
| --- | --- | --- |
| 针对性最终收敛验证 (`pr4_final_checks.py`) | `docs/evidence/pr4/final/targeted-fixes-v2.txt` | **PASS**：(1) AP 在线区域切换 `00→US→00` 与 `driverCountry` 同步；(2) 主目标未设 `ackTopic` 拒保存、`targets.set(id=0)` 拒绝全局字段（`262`）并放行扩展字段与脱敏；(3) 槽位 0 重试配置与 `maxRetries=0` 保留、`jobs.cancel` 返回 `persistent=0`；(4) 从发起 I/O 到检测到停采为 2.34 秒，该值无法证明 4 秒任务持续时间，旧断言也不足以证明实际启动的 B 身份。计时和身份以本轮专项验收为准。 |
| 延迟终态、故障恢复、Web UI 与 I/O 租约 | `transactions-v2.txt`、`recovery-v2.txt`、`web-v2.txt`、`lease-v2.txt` | **PASS**：延迟 `start/pause/resume/APPLY`、`SAVE_DIVERGED` 与两任务抢占、223/223 Schema 字段与 12 移动端页面、在途修改拒绝/URL OTA 取消/TLS 密钥替换全部通过 |
| **端到端真实 Flash 回收与 `STOP_MONITOR` (`pr4_reclaim.py`)** | `docs/evidence/pr4/final/reclaim-clean.txt` | **PASS（全程零错误）**：初始 `used=2,591,756 B, high=12,936, protected=808 B, internal=67,832 B`；保护 `12933..12936`（`1,032 B`）后紧缩配额+`order=5` 触发真实物理擦除 **`erased=28,672 B`**（7 个 4 KiB 扇区，`used 2,591,756 → 2,569,956 B`，`high 12,936 → 12,964`，`writeErrors=0`）；受保护记录 `id=12933` 回收后**逐字节内容一致**；精确返回 `H_GAP`（`code=1`，缺失区间 `498..716`）；`storage.overflow=2` 触发 `STOP_MONITOR` 干净停采（`phase=0`）；重启后 `index=3, oldest=717, high=12,969` 且受保护记录内容一致；恢复原配置并 `unprotect` 清理回 `protected=808 B, writeErrors=0` |
| **最终版本 1815 秒综合实机长测 (`pr4_soak.py`)** | `docs/evidence/pr4/final/soak-v2.jsonl`、`soak-summary-v2.txt` | **PASS**：实际设备运行 **1816.86 s**、344 次采样、0 重启、22 次管理窗口（`pausedMs=448,751`）、双频 Wi-Fi（1/6/11/36/44，274 轮 / 9,074 帧 / **0 丢**）+ BLE（274 轮 / 28,153 帧 / **0 丢**）+ 802.15.4 RX（15/20/25，274 轮）+ ED（274 轮 / 1,096 样本 / **0 丢**），历史新增 **5,225 条**（写入 862,626 B，0 写错，`ackUnchanged=true`），最低内部堆 **12,348 B**、最小连续块 **10,240 B**、最低 PSRAM **4,247,848 B**，`rpcStack=2448 / radioStack=2164 / parserStack=4436 / historyStack=4108 / usbStack=1072 / ioStack=5832`，`subscriberDrops=24`，USB/GATT 传输丢包均为 0 |
| 最终正式固件 USB OTA 恢复与首启确认 (`build-p4release`) | `docs/evidence/pr4/final/release-status-v2.txt` | **PASS**：`759c690` `build-p4release` 安装至 `ota_0` 并完成首启确认（`verified=1, otaPhase=4, otaState=2, bootMode=0, internal=122,072 B, minInternal=121,920 B, internalLargest=102,400 B, index=3, high=19,201, writeErrors=0`） |

---

## 0-prev. 上一轮合并验收归档（提交 `18185f0b09e8d061f8d864af66d863b7ba71e6c1`）

本轮最终收尾修复并验证：
1. **I/O 租约与任务期限解耦**：新增 `jobs_urgent_tick()` 在 `ioBusy` 期间（非 `survey`）继续执行限时/轮数停止、PR3 `STOP_MONITOR` 同步、`RF_HOME` 断网暂停、管理窗口到期协作取消（`io_request_cancel()`）及 USB/BLE 本地周期推送；新增 `deadlineOverruns`/`lastOverrunMs`/`windowDefers`/`lastDeferReason` 诊断。
2. **NVS 不确定提交隔离与 Revision 恢复**：`plans.h` 新增 `PLAN_UNLOADED`/`PLAN_LOADED`/`PLAN_QUARANTINED` 与 `reload_plan()`，仅当恢复重读的 Flash 内容实际异于上次采用快照时精确递增一次 `rev`，重复读或无变化恢复不递增；`dispatch()` 在校验 `rev` 前调用 `ensure_loaded()`，防止过期客户端覆盖已变化计划。
3. **部署区域与驱动一致**：`network_region_mismatch()` 与 `network_region_changed()` 跟踪驱动实际区域并在 `MON_IDLE` 自动重载 Wi-Fi 区域；未对齐期间 `regionPending=1`、`needs_restart()` 置位并拒绝不一致的 `RF_HOME`/`survey` 操作。
4. **URL OTA 流式镜像头收集**：`update.c` 在 RAM 收集完整 288 B 镜像头+应用描述符并校验通过后再写入 Flash，允许合法镜像头跨任意短网络分块传输。
5. **主目标槽位 0 统一配置与可验证归档迁移**：支持 `targets.set(id=0)` 配置独立 `ackTopic`/`token`/过滤，`report_validate_primary()` 在保存前即拒绝不支持的可靠归档组合；新增 `targets.migrate`（`mode:"verify"` 经 HTTPS `X-Probe-Action: verify-prefix` 或 MQTTS `RP1-VERIFY` 核验接收端连续完整前缀返回 `MIGRATE PREFIX` 后更新绑定，或 `mode:"new_client"` 切换空闲逻辑客户端）。
6. **增强多任务调度与前端同步**：`JOB1 -> JOB2` 无损迁移，支持 `missPolicy`、`graceMin`、`maxRetries`、`retryS`、`priority` 择优、`conflict=2` 排队、`trigger=5` 有效无线活跃度触发与 `jobs.cancel`，并在内置 Web UI 提供操作入口。

全部原始日志保存于 `docs/evidence/pr4/final/`。

### 0.1 最终构建与分区检查（`18185f0`）

| 构建变体 | 固件体积 | 4 MiB OTA 槽余量 | 镜像 SHA-256 | 分区检查 |
| --- | ---: | ---: | --- | --- |
| `build-p4release`（正式固件，含 CSI/HTTPS） | 2,004,192 B | 2,190,112 B (52%) | `A33E1BF28FCF9AF9604A99046096E039914184217E0DB3EEF28366CBFA49DF7C` | **PASS** |
| `build-p4nocsi`（无 CSI） | 2,002,256 B | 2,192,048 B (52%) | `74F41117F2F44A56E4C376163C7A8B3D08D2499A66615E1765F1110AB1E64578` | **PASS** |
| `build-mgmt`（隔离管理测试） | 2,004,528 B | 2,189,776 B (52%) | `CA6EB6409B85DEEE02F5D1D3B89069B7F398EB9D971CC2678154580667C0DA10` | **PASS** |
| `build-reviewloop`（HTTP/WS/HTTPS 回环） | 2,007,984 B | 2,186,320 B (52%) | `5BD336C89FE38813EA7884CC78B44DE2CE98A3A70F3780D9C52BFD6999942058` | **PASS** |
| `build-reviewforce`（强制回滚） | 2,004,464 B | 2,189,840 B (52%) | `438398D4B4122BCF4E272ED6382A08A95B2A76B29F49086C7C0BB4804B4E424F` | **PASS** |
| `build-p4test`（PR1/PR2 测试） | 1,503,264 B | 2,691,040 B (64%) | `1ABF7F1F930E7742B9E9355A51DA40DE8864E5A6FD875E0E4C19CC2E4AAEE54F` | **PASS** |
| `build-p4history`（PR3 历史验证） | 1,427,872 B | 2,766,432 B (66%) | `566A1F6C86D5FDAF77F8F7BAE3DB17023DE16E54967BBB4C61EAD74AB7DAC630` | **PASS** |

### 0.2 主机回归测试（`18185f0`，ASan）

- 证据：`docs/evidence/pr4/final/host.txt`
- `python -B tests/check_pr4.py`：**PASS** — 覆盖 NVS 写入/提交模糊失败、隔离重读精确递增一次 Revision、重复读无增量、损坏 CRC 拒绝；MQTT 分片与 SUBACK；**URL OTA 镜像头跨短块（17/31/64/190 B）流式接收、截断头拒绝、错误芯片 ID 零写入拒绝**；可靠归档重试/ACK 失败/目的地绑定/`parse_migrate_json` 迁移校验/协作 I/O 取消。
- `python -B tests/check_history.py`（含 `PR4_MQTT_PYTHON` 本机真实 MQTT broker）：**PASS** — Schema 最大合法编码 7946 B ≤ 8192 B（`cfg=4036 B`），10,020 条参考账本、SQLite 事务回滚、4 种 C 导出格式、HTTP/MQTT `verify-prefix` 归档迁移校验（完整前缀通过、缺口/超界拒绝）、本机 MQTT broker 断线重放与 9 项反向测试全部通过。

### 0.3 实机验证（`18185f0`，ESP32-C5-N16R8 on `COM6`）

| 测试项 | 证据文件 | 结果与实测数据 |
| --- | --- | --- |
| 延迟终态与持久化失败注入 (`pr4_transactions.py`) | `docs/evidence/pr4/final/transactions.txt` | **PASS**：任务/目标分配写删故障与过期 `rev` 拒绝；延迟 `start`/`pause`/`resume`/`APPLY`、失败 `stop` 与自动限时停止 |
| USB RP1 全功能与参数校验 (`pr4_device.py`) | `docs/evidence/pr4/final/device.txt` | **PASS**：脱敏、严格过滤/频段、坏帧/拆粘包/重放、4 格式历史零自动 ACK、`streamGen`/`stale=1` |
| `SAVE_DIVERGED`、显式 `reload` 与多任务抢占 (`pr4_recovery.py`) | `docs/evidence/pr4/final/recovery.txt` | **PASS**：`SAVE_DIVERGED` 阻断与 `reload` 恢复；两任务手动抢占（包括禁用态手动运行）、活跃删除拒绝、过期票据取消拒绝 |
| Web UI 全字段、多目标表单与移动端 (`pr4_web.py`) | `docs/evidence/pr4/final/web.txt` | **PASS**：223/223 Schema v9 字段、目标表单回读与版本化删除、12 行历史、12 个 390×844 移动端页面零溢出 |
| I/O 租约、URL OTA 取消与 TLS 替换 (`pr4_lease.py`) | `docs/evidence/pr4/final/lease.txt` | **PASS**：在途修改/删除拒绝、槽位复用清零进度、URL OTA 协作取消、TLS 密钥对校验与 `probe.test` 替换（`95a2a5b8...`） |
| 针对性收尾修复实机验证 (`pr4_final_checks.py`) | `docs/evidence/pr4/final/targeted-fixes.txt` | **PASS**：(1) AP 在线切换部署区域 `00→US→00`，`driverCountry` 同步 `01→US→01` 且 `regionPending=0`；(2) 主目标未设 `ackTopic` 启用可靠 MQTTS 保存前即拒（`262`），`targets.set(id=0)` 配置后放行且令牌脱敏；(3) `missPolicy`/`graceMin`/`maxRetries`/`retryS`/`priority`/`conflict=2` 与 `jobs.cancel` 持久化生效；(4) **4 秒限时 `RF_HOME` 扫描在 12 秒慢速 HTTP I/O 租约期间于 4.35 秒准时停止（`ioBusy=1`）** |
| HTTP/WS 与 HTTPS 实机回环 (`build-reviewloop`) | `docs/evidence/pr4/final/ota-loopback.txt`、`https-loopback.txt` | **PASS**：HTTP/WS `loopback=15, loopFailure=0`；禁用非必要 BLE 后 HTTPS 回环 **`loopback=112, loopFailure=0`**（`httpsRunning=1, minInternal=49,324 B, internalLargest=34,816 B`） |
| USB OTA 正常升级与强制回滚 (`pr4_ota.py`) | `docs/evidence/pr4/final/ota-loopback.txt`、`ota-rollback.txt` | **PASS**：非法头/芯片/会话拒绝、重复分块幂等、正常升级与强制回滚保持配置/历史/`tlsSHA256` |
| **实际 Flash 空间回收与 `STOP_MONITOR`（旧中断日志，保留供溯源）** | `docs/evidence/pr4/final/reclaim.txt`、`reclaim-post.txt` | **INCOMPLETE / FAILED**（见上方 `759c690` 根因分析：高堆占用下触发 `storage.internal_kib=32 KiB` 正常准入拒绝 `ESP_ERR_NO_MEM`，随后脚本重复 `unprotect` 报错；已由 `759c690` 的完整零错误日志 `reclaim-clean.txt` 替代验收） |
| **最终版本 1815 秒综合实机长测 (`pr4_soak.py`)** | `docs/evidence/pr4/final/soak.jsonl`、`soak-summary.txt` | **PASS**：实际设备运行 **1816.34 s**、346 次采样、0 重启、22 次管理窗口（`pausedMs=448,775`）、双频 Wi-Fi（1/6/11/36/44，228 轮 / 7,860 帧 / 19 丢）+ BLE（229 轮 / 25,352 帧 / 0 丢）+ 802.15.4 RX（15/20/25，228 轮）+ ED（228 轮 / 913 样本），历史新增 **4,708 条**（写入 788,394 B，0 写入错误，`ackUnchanged=true`），最低内部堆 **13,136 B**（较 `c27b7dd` 提升 1.3 KiB）、最小连续块 **10,240 B**、最低 PSRAM **4,234,500 B**，`rpcStack=2456 B / radioStack=2176 B / parserStack=4432 B / historyStack=4104 B / usbStack=1080 B / ioStack=5824 B`，`subscriberDrops=5`（较 `c27b7dd` 的 55 显著下降），USB/GATT 传输丢包均为 0 |
| 最终正式固件 USB OTA 恢复与首启确认 (`build-p4release`) | `docs/evidence/pr4/final/release-status.txt` | **PASS**：`18185f0` `build-p4release` 安装至 `ota_0` 并完成首启确认（`verified=1, otaPhase=4, otaState=2, bootMode=0, internal=126,156 B, minInternal=121,636 B, internalLargest=102,400 B, index=3, high=12699, writeErrors=0`） |

#### 长测关键指标解读（`18185f0` 对比 `c27b7dd`）
- **`minInternal = 13,136 B` / `internalLargest = 10,240 B`**：全协议（Wi-Fi + BLE + 802.15.4）+ SoftAP + NimBLE GATT + HTTP 共存时，ESP-IDF 无线协议栈占用了大部分内部 RAM；在 1816 秒运行及 22 次分时切换中，内部堆稳定维持在 13.1 KiB 以上且最大连续块 ≥ 10 KiB，未出现 OOM 或崩溃。若同时启用 HTTPS，需按文档关闭非必要 BLE（实测 `minInternal = 49,324 B`）。
- **`missed = 25,123` vs `subscriberDrops = 5`**：`missed` 是 `pr4_soak.py` 每 5 秒轮询一次 `live`（默认每次最多读 16 条）时，主实时环形缓冲（128 条）在高频 BLE/Wi-Fi 帧流入下被新事件覆盖的**轮询侧环形覆盖计数**，**不等于无线采集或 Flash 历史丢包**（无线 `lost` 仅 Wi-Fi 19 / BLE 0 / ED 0，Flash `writeErrors = 0`，`subscriberDrops` 仅 5）。

---

## 1. 上一轮集成验证归档（`c27b7dd` / `199a0d5` / `439eac2`）

本轮修复涵盖：I/O 单在途租约与冲突拒绝、调度器真实异步票据收敛、配置/任务/目标持久化先写后读验证、接收端设备身份/代次/耐久前缀确认、MQTT 分片与独立接收、OTA 会话与独立 60 秒首启监督任务、USB 独立导入 TLS 证书及私钥、以及实机复现并修复的 `load_snapshot`/`management_start`（4096 B → 32 B）与 `run_one_target`（2032 B → 144 B）栈溢出缺陷和 Web UI 表格按钮/移动端指纹换行问题。

原始日志全部保存于 `docs/evidence/pr4/review/`。

### 1.1 最终构建与分区检查（提交 `439eac2ec45ee99199697133a79336e9a835c7dc`）

- 工具链：ESP-IDF `v5.5.4`，目标芯片 `esp32c5`（ESP32-C5-N16R8，16 MiB Flash / 8 MiB PSRAM），分区表 `partitions.csv`（`ota_0` 4 MiB、`ota_1` 4 MiB、`history` 8064 KiB）。

| 构建变体 | 固件体积 | 4 MiB OTA 槽余量 | 镜像 SHA-256 | 分区检查 |
| --- | ---: | ---: | --- | --- |
| `build-p4release`（正式固件，含 CSI/HTTPS） | 1,990,944 B | 2,203,360 B (53%) | `91F11D7BC0A301BCEEC4674AF21B02E6A65F015D395EBA35BECA292E83C53A1B` | **PASS** |
| `build-p4nocsi`（无 CSI） | 1,988,992 B | 2,205,312 B (53%) | `A96966693ED3566C4C2649BFB12619130C582C15D9ADE3BB2D4940C2A0BEB02E` | **PASS** |
| `build-p4test`（PR1/PR2 测试） | 1,503,264 B | 2,691,040 B (64%) | `1ABF7F1F930E7742B9E9355A51DA40DE8864E5A6FD875E0E4C19CC2E4AAEE54F` | **PASS** |
| `build-p4history`（PR3 历史验证） | 1,427,872 B | 2,766,432 B (66%) | `566A1F6C86D5FDAF77F8F7BAE3DB17023DE16E54967BBB4C61EAD74AB7DAC630` | **PASS** |
| `build-mgmt`（隔离管理测试） | 1,991,280 B | 2,203,024 B (53%) | `4E83D53314C62C528F550A0B613135A80D1E06D8F0230BC823E9FB8E601C66A5` | **PASS** |
| `build-reviewloop`（HTTP/WS/HTTPS 回环） | 1,994,736 B | 2,199,568 B (52%) | `67727C767D7C6FEAD0DB3B1728C7CD34F80A083C5DCA78FCFE97A2D139B0436D` | **PASS** |
| `build-reviewforce`（强制回滚） | 1,991,216 B | 2,203,088 B (53%) | `9FDEFDC5DC04CC6A4690AAD1C64F959440069049580C758007D70B84F4FF91D4` | **PASS** |
| `build-reviewpr1`（USB 控制台 PR1/PR2） | 1,492,416 B | 2,701,888 B (64%) | `F53CF89998BB3DF0A25DAE8BF7E2579BAF32E9744D19DC3AD047AD95A2444BFE` | **PASS** |

另保留 `c27b7dd` 的构建清单于 `docs/evidence/pr4/review/builds.txt`（含 PR3 `1670b85` → PR4 `c27b7dd` 隔离迁移固件 `build-mig7/schema7` 与 `build-mig7/schema9`）。

### 1.2 主机单元测试与协议回归

| 测试项 | 源码提交 | 证据文件 | 结果 |
| --- | --- | --- | --- |
| PR3 历史 ASan、v1–v9 迁移、10,020 条参考账本、SQLite/HTTP/MQTT 归档与 9 项反向测试 | `439eac2` | `python tests/check_history.py` & `docs/evidence/pr4/review/host.txt` | **PASS**（最大编码 7946 B ≤ 8192 B，`cfg=4036 B`） |
| 无线帧解析器 ASan 边界测试（每类 100,000 输入） | `199a0d5` | `docs/evidence/pr4/review/host.txt` | **PASS** |
| 固件 C 同步循环、ACK、MQTT 分片、NVS 不确定提交、本机 MQTT broker/SUBACK、主机 HTTPS 证书与身份拒绝 | `199a0d5` | `docs/evidence/pr4/review/host.txt` | **PASS** |

### 1.3 实机验证（ESP32-C5-N16R8 on `COM6`）

| 测试项 | 对应固件提交 | 证据文件 | 结果与实测数据 |
| --- | --- | --- | --- |
| 1815 秒综合实机长测（隔离 `pr4_test`） | `c27b7dd`（`build-mgmt`，修复栈溢出前） | `docs/evidence/pr4/review/soak.jsonl`、`soak-summary.txt`、`ble-window.txt` | **PASS**：实际设备运行 **1816.64 s**、347 次采样、22 次管理窗口（`pausedMs=448748`）、双频 Wi-Fi（1/6/11/36/44，228 轮 / 7316 帧）+ BLE（229 轮 / 22720 帧）+ 802.15.4（15/20/25，228 轮）+ ED（228 轮 / 915 样本），历史新增 **4688 条**（写入 780,733 B，0 写入错误，`erased=0`，`ackUnchanged=true`），最低内部堆 **11,848 B**、最小连续块 **10,240 B**、最低 PSRAM **4,247,832 B**，USB/GATT 传输丢弃均为 0；长测期间完成一次 Windows 配对 BLE GATT 管理窗口认证与状态读取（`ble-window.txt`）。*注：后续 `439eac2` 仅做栈帧缩减与前端修复，未在 `439eac2` 上重复 1815 秒长测。* |
| 延迟终态与持久化失败注入 | `c27b7dd` | `docs/evidence/pr4/review/transactions.txt` | **PASS**：真实延迟 `start`/`pause`/`resume`/`APPLY`、失败 `stop`、自动限时停止 |
| `SAVE_DIVERGED`、显式 `reload` 与多任务抢占 | `439eac2`（`build-mgmt`） | `docs/evidence/pr4/review/recovery.txt` | **PASS**：`APPLY` 注入失败进入 `SAVE_DIVERGED` 阻断执行 → 显式 `reload` 恢复（`rpcStack=2468 B`）并递进 `rev`；双任务抢占、活跃计划删除拒绝、过期票据取消拒绝 |
| USB RP1 全功能与参数校验 | `439eac2`（`build-mgmt`） | `docs/evidence/pr4/review/device.txt` | **PASS**：脱敏、过期 `rev`、非法 `band=12` / 反转区间 / 非布尔 `cache` / 过滤 `ack` / `limits.live=257` 拒绝；噪声/坏 CRC/拆包/粘包/重放/ID 冲突；4 格式历史解码与零自动 ACK；暂停态修改计划不丢失 `pauseReason`；`streamGen`/`stale=1` 与 PR2 元数据 |
| Web UI 全字段、多目标表单与移动端测试 | `439eac2`（`build-mgmt` + `local_ui.py`） | `docs/evidence/pr4/review/web.txt` | **PASS**：223/223 可写已实现 Schema v9 字段（缺失 0）；非法值拒绝、合法保存回读；多目标表单持久化保存、读回与版本化删除；历史分页 12 行；12 个移动端页面（390×844）零横向溢出、零 `pageerror` |
| Windows 配对 BLE GATT 与 USB 交叉验证 | `439eac2`（`build-mgmt`） | `docs/evidence/pr4/review/ble.txt` | **PASS**：`status`/`config`/`schema`/`history` USB 与 BLE 一致；BLE 提交配置 `patch` 并由 USB 读回确认（公开日志不含蓝牙 MAC 地址） |
| 后台 I/O 租约、URL OTA 取消与 TLS 证书替换 | `439eac2`（`build-mgmt`） | `docs/evidence/pr4/review/lease.txt` | **PASS**：破坏性参数严格范围拒绝；在途目标修改/删除/`patch`/`survey`/`ota.begin` 全部拒绝；目标槽位复用清零进度；URL OTA 独占与协作取消释放资源；不匹配 TLS 密钥拒绝、合法 `probe.test` 替换（`ae4b02d0...`）且私钥全接口脱敏 |
| HTTP/WS 与 HTTPS 实机回环测试 | `439eac2`（`build-reviewloop`） | `docs/evidence/pr4/review/ota-loopback.txt`、`https-loopback.txt` | **PASS**：HTTP/WS 回环 `loopback=15, loopFailure=0`；关闭非必要 BLE 后启用 `net.https=1` 并授时，HTTPS 回环 **`loopback=112, loopFailure=0`**（`httpsRunning=1, minInternal=49,900 B, internalLargest=32,768 B`，错误 CN 拒绝、`probe.test` 请求与轮询通过，未静默降级 HTTP） |
| USB OTA 正常升级与强制回滚 | `439eac2`（`build-reviewloop` / `build-reviewforce`） | `docs/evidence/pr4/review/ota-loopback.txt`、`ota-rollback.txt` | **PASS**：超大/损坏头/芯片 ID/错误或过期会话/重复分块校验通过；正常升级 `ota_0` → `ota_1`（`otaPhase 3→4, otaState 1→2`）；强制回滚 `ota_1` → `ota_0` → 回滚至 `ota_1`（`rollbackCandidate=0`）；配置、历史与 `tlsSHA256` 完整保持 |
| PR3（Schema v7）→ PR4（Schema v9）跨版本实机自动回滚 | PR3 `1670b85` + PR4 `c27b7dd`（`mig7_c27b7dd`） | `docs/evidence/pr4/review/migration-before.txt`、`migration-rollback.txt` | **PASS**：PR3 v7 在 `ota_0`（`state=2, health=77, crc=1883d92c, high=7558, read=7558`）选槽启动 `ota_1` PR4 v9（`state=1`, `management_start` 注入 `ESP_ERR_NO_MEM`）→ 独立验证监督任务等待 60 秒（`ms=59107`）触发真实 bootloader 回滚 → PR3 v7 回到 `ota_0` 完整读回同一配置 CRC 与历史记录。*注：若旧设备仍使用未开启 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` 的 PR3 bootloader，则无法自动回滚，普通应用 OTA 不更新 bootloader。* |
| 最终正式固件 USB OTA 恢复与首启确认 | `439eac2`（`build-p4release`） | `docs/evidence/pr4/review/release-status.txt` | **PASS**：通过 USB OTA 安装至 `ota_1` 并确认（`verified=1, otaPhase=4, otaState=2, internal=127,092 B, minInternal=122,528 B, index=3, high=7559, writeErrors=0`），原正式 `probe` 配置命名空间保持未污染 |

---

## 2. 尚未验证项目与已知限制（NOT RUN / BLOCKED）

1. **真实外部 STA 联网与外部电脑接入 SoftAP（BLOCKED）**：受用户保持主机当前 WLAN 连接的约束，未切换主机 Wi-Fi 接入设备 SoftAP，也未在独立外部路由器上测试跨主机 STA HTTP/HTTPS/WS 与断网重连恢复。
2. **真实外部 MQTTS / HTTPS 接收端与设备端自动归档 ACK（NOT RUN）**：已在主机完成 SQLite/HTTP/本机 MQTT broker/HTTPS 接收端、前缀迁移校验及 C 同步循环测试，但未在独立外部网络服务器上进行真实空口端到端归档闭环。回环与本机 broker 测试不能替代外部联网实测。
3. **独立 802.15.4 MAC 信号源与物理断电测试（NOT RUN）**：实机长测中 802.15.4 ED 采集到 913 条能量样本，但周围无 802.15.4 数据帧发射源（`rx=0`）；未执行自动化物理断电故障测试。
4. **未实现或延后项**：`mDNS`（ESP-IDF v5.5.4 核心无 `mdns` 组件，`cap.mdns=0`）、Beacon 发射与 Country IE 运行测试（按路线留至 PR5）、按任务切换独立完整存储配置尚未实现。

---

## 3. 历史归档证据（旧提交 `8de5fdb` 与 `910cc2b`，仅供参考对照）

- **`8de5fdb` / `902ed3f`**：`docs/evidence/pr4/soak_v9.jsonl`（120 秒实机长测，最低内部堆 25,936 B，883 条历史记录，0 写入错误），正式固件 `build-p4release` SHA-256 `5e53d037d2ec84742eadbada51a3ea0464d6b0c7223174477bb04629695f67a9`。
- **`910cc2b`**：`docs/evidence/pr4/` 根目录保留旧基线测试记录（`ble.txt`、`device.txt`、`gatt.txt`、`loopback.json`、`rollback.txt`、`soak.jsonl`、`upgrade.txt`、`web.txt`），其中旧 `soak.jsonl` 为 1814 秒长测（最低内部堆 19,396 B、`gotIP=0`、`bleConnected=0`）。
