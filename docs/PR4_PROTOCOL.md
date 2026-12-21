# RP1 管理协议

## 传输

请求为 UTF-8 单行 `RP1 id key body`，各段以一个 ASCII 空格分隔。总长上限 12288 B，不含串口帧头和 LF。id 为 1–32 位字母数字、下划线或短横线，建议使用随机 96 位。key 为设备密钥的 32 个小写十六进制字符，原生 USB 使用减号。body 为包含 cmd 的 JSON 对象，参数平铺，单行且嵌套不超过四层。查询同一任务用原 id 和问号替换 body。

```text
RP1 ab01 - {"cmd":"status"}
{"v":1,"id":"ab01","state":"accepted"}
RP1 ab01 - ?
{"v":1,"id":"ab01","state":"done","result":{"error":0,"message":"ESP_OK","rev":123}}
```

例子省略了状态数据。accepted 表示进入队列，running 表示执行中，done 必须检查 result.error。busy 未受理，conflict 指同一 ID 的请求内容不同，unknown 指没有可靠结果。错误帧可能仅含 error。断开不撤销已受理命令。最近 12 个任务按 USB 和远程权限域隔离，使用 SHA-256 比较原始请求。缓存淘汰、隐私切换、重启后不保证去重，结果未知时查询实际状态，禁止盲目重发副作用操作。输出上限 24576 B，序列化超限会报错。

- USB 每帧为 !、8 位十六进制正文长度、冒号、8 位 IEEE CRC32、冒号、正文、LF。CRC 仅覆盖正文字节，兼容 zlib.crc32。可丢弃噪声至 LF。推送对象 event=status 无请求 ID。
- BLE 服务 50520001-42e2-4002-9f2b-769180e155aa，特征将前 8 位换成 50520002。配对并启用通知，Write With Response 分片，正文加 LF。同一连接一次处理一个消息，超时 10 秒，默认客户端每片 20 B。设备通知上限为协商 MTU 减 3 与 limits.mtu 的较小值。断开舍弃半包，重连按原任务 ID 查询。
- HTTP POST /rpc 使用 application/octet-stream，不加 LF。WebSocket /ws 使用完整文本帧，实时客户端按自己的游标重复请求 live。浏览器 Origin 必须与 Host 一致。GET / 仅返回自包含页面。GET /bootstrap 为受控免密直连引导端点（仅在启用 `CONFIG_PROBE_QUICKSTART_AP` 且非 HTTPS 时生效，按持久化模式 `0=关闭`、`1=仅纯 SoftAP 192.168.4.0/24`、`2=RFC1918 私有局域网` 放行，否则返回 403）。net.https 启用后仅服务 HTTPS/WSS，需要预先导入证书。上报和 URL 升级的 HTTPS/MQTTS 使用 IDF 证书包且不降级。

## 命令表

所有十进制 64 位值都使用字符串。rev 是启动时随机初始化的 32 位配置版本。字段默认值、可写性、类型、范围和单位由 schema 提供。

|命令|参数及语义|
|---|---|
|status / cap|实际运行、资源、协议、应用槽、支持情况。cap 数字后缀对应 probe_feature_t|
|key / key.rotate / bonds.clear|仅 USB。轮换要求 confirm=ROTATE，清绑定要求 BLE 断开|
|ap.bootstrap|设置网页免密直连策略 `mode`（0=关闭 / 1=仅热点 / 2=局域网全局），持久化至 NVS `pr4/ap_boot` 并立即生效；`status` 暴露 `apBootstrapSupported` 与 `apBootstrap`|
|schema / config|offset 从 0 开始，每次最多 24 个字段，返回 count。config 返回脱敏 text|
|preset / plan|preset 数字 0–11 返回预设文本，plan 估算当前配置周期与内存|
|patch / validate|rev 和局部 key=value LF 文本 text，禁止 version 和重复字段。仅 patch 保存|
|import / validateImport|rev 和含 version 的整份 text。缺省字段恢复默认，密码需另行提供|
|reload / defaults|需 rev。defaults 保留 Beacon 组，历史不清除。网络和系统选项重启生效|
|start / pause / resume / stop|mask 位 1、2、4 对应 Wi-Fi、BLE、802.15.4。duration 秒，rounds 轮，0 不限。缺省使用 job 参数|
|cancel|ticket 为调度器票号，已过提交点不可取消。控制任务可在底层执行期间处理取消请求，最终状态仍读原请求|
|survey|active、hidden 布尔，ssid、bssid 可选，BSSID 为连续 12 位十六进制。默认由 limits.survey 决定，max 最大 128|
|table|type 1 为 AP（含 `ssid`/`bssid`/`country`/`primary`/`center0`/`width`/`gen`/`sec`/`hidden`/`bssLoad`/`stations`），3 为 BLE（含 `address`/`name`），offset 从 0 开始，next 为零表示结束|
|live|after 是实时环形缓存位置，types 是事件位图，channel 为可选筛选。必须随 after 回传相同环的 streamGen。默认 16 条，返回至多 32 条、missing 和 drops；出厂默认 `limits.live = 256`|
|channels|只读快照接口，返回最近一次完整统计窗口的 `window`、`ts`、`events`（含 `frames`/`listen`/`airtime`/`uniqueBssid`/`bssLoad`/`quality`）以及 42 个 Wi-Fi 信道的调度状态 `plan`（0 未启用 / 1 已排除 / 2 监管限制 / 3 DFS 关闭 / 4 待采样 / 5 已调谐 / 6 失败）|
|time|utc 为 Unix 秒字符串。设备时间有效性以 trusted 为准|
|report|立即按当前目标发送状态或历史，网络不可用时报错|
|history|见下节|
|flush / format|format 要求 confirm=ERASE HISTORY 且监测空闲（若记录开启将自动挂起、格式化并重新挂载）|
|protect / unprotect|generation、from、to，仅允许持久化 ID 闭区间，任何其他参数都会拒绝|
|preview / clear|generation 加过滤器，clear 额外要求 confirm=DELETE RANGE，执行时重新匹配|
|ack|generation、client 数值 0–3、through 字符串、confirm=DURABLE PREFIX。仅完整持久前缀|
|ota.begin / ota.url|size 数字、sha256 小写十六进制、confirm=INSTALL。后者另需 url，自动下载并校验|
|ota.write / ota.end / ota.cancel|三者必须提供 otaSession。write 的 offset 为字节偏移，data 为 Base64，每块至多 6144 B；镜像头支持流式跨块收集（288 B 完整后校验并写入）。end 校验并选择下一次启动槽|
|reboot|停止监测并 flush，约 2.5 秒后重启|

## 历史游标

过滤参数 from、to、boot、since、until 为十进制字符串。ID 闭区间，时间为微秒左闭右开。utc、reverse、cache 为布尔值。types 位图，protocol 数值 1–4，band 为 24 或 5，channel、session、revision 为数字。零表示不限。format 0–3 依次为 Binary、CBOR、JSONL、CSV。data 为一条完整 PR3 记录的 Base64。保持原始 HR3 CRC。其中 JSONL（`format=2`）在保留 `hr3` 载荷的同时，对 AP/Wi-Fi、BLE、信道与窗口统计直接展开可读摘要字段（`ssid`/`bssid`/`country`/`width`/`primary`/`center0`/`gen`/`sec`/`bssLoad`/`stations`/`address`/`name`/`uniqueBssid`/`airtime`/`bssids`/`ssids`）。跨天聚合见下文 `history.summary`。

首次查询省略游标。后续原样带回 generation、epoch、limit、after 四个字符串和数字 hash，保留原过滤条件。新一轮 Flash 正向增量从 generation、after 启动。RAM 还要带 epoch，其 token 不能归档。code 0 为记录，1 为缺口，2 为结束，3 为过期需重新协商，4 为错误不得推进，5 为预算耗尽可继续。done 表示快照完成。部分索引仅可指定相同且非零的 from、to 抢救。断线时丢弃不完整消息。下游未解决缺口、过滤遗漏、索引不完整、只收到 HTTP 2xx、PUBACK 或 UDP 发送成功均不能自行推进归档。


## RP1 扩展与升级注意事项（Schema v9）

- **异步与任务查询**：
  - `{"cmd":"task"}`：返回当前 12 个 RP1 槽位状态（`id`/`cmd`/`state`/`usb`/`accepted`/`started`/`completed`）与 `ioBusy`。
  - `{"cmd":"task","ticket":N}`：查询调度器底层票据终态（`id`/`commandState`/`result`/`submitted`/`finished`）。
  - 监测或 APPLY 执行期间原 RP1 请求保持 running，设备自己消费终态。status.pendingTicket 是当前底层票号。task 查询成功只代表查到了命令，commandState 4/5 为完成或取消，还需检查 result。RP1 请求 ID 与底层票号分开使用。
- **慢速 I/O 隔离与期限优先**：`ota.url`、`report`、`survey`、`net.test`、`targets.migrate` 在独立 `io-rpc` 任务执行，不阻塞 `status`、`stop`、`cancel`、`ota.cancel` 及限时/轮数停止、断网恢复、USB/BLE 周期本地推送。管理窗口到期遇到慢速 I/O 时发出协作取消信号并记录 `windowDefers`。
- **多目标上报（4 槽）与归档迁移**：`targets.list`（附 `bound`/`bindMatch`/`bindConflict`）、`targets.set`（`id` 0–3；槽位 0 同步 `target.*`/`reporting.*` 并支持独立设置 `ackTopic`/`token`/过滤）、`targets.delete`（`id` 1–3）、`targets.migrate`（需 `rev`、`id`、`confirm:"MIGRATE"` 及 `mode:"verify"` 或 `mode:"new_client"` + `newClient`）。
- **多任务调度（8 槽）**：`jobs.list`、`jobs.set`（`id` 1–7，支持 `trigger` 0–5、`conflict` 0–2、`priority` 0–3、`missPolicy` 0–2、`graceMin` 1–1440、`maxRetries` 0–12、`retryS` 5–3600）、`jobs.delete`（`id` 1–7）、`jobs.run`（`id` 0–7）、`jobs.cancel`（`id` 0–7，取消等待/重试/排队实例）。槽位 0 与 `job.*` 同步。
- **网络测试与扫描**：
  - `{"cmd":"net.test","url":"http://...","timeout":3000}`：返回 `reachable`、`httpCode`、`latencyMs`、`testError`。
  - `survey` 新增 `channel`、`band`、`dwell`、`max` 参数，并在返回中明确报告 `total`、`returned`、`truncated`。
- **实时流优先级与 CSI IQ**：`live` 新增 `priority: true`（读取独立 32 条高优先级统计环 `OBS_STATS`/`OBS_CHANNEL`/`OBS_ED`）、`limit`（1–32）与 `iq: true`（按配置附带 CSI IQ Base64）。
- **脱敏配置回导**：`import` / `validateImport` 支持 `keepSecrets: true`，在回导脱敏导出文本时保留现有 `net.key`/`net.key2`/`net.apkey`。
- jobs.set/delete 与 targets.set/delete 要求携带最近读取的 rev，与主配置共用。旧版本参数或版本冲突会返回 ESP_ERR_INVALID_VERSION。更新后重新读取任务与目标。忙时拒绝冲突修改，返回 ESP_ERR_INVALID_STATE。报告任务的 queued、runs、skipped、failures、completed 分开表示入队、成功启动、跳过、失败和结束。
- streamGen 是环标识及本次订阅代次，不能在 priority 两种取值之间共用。收到 stale=1 后丢弃旧游标并以新代次继续。missing 仅代表环覆盖，subDrops、lostWindow、deliveryWindow、batch、index 和测量质量独立判断，不能据空列表推断零活动。

## 可靠归档

目标 source=2 时按历史增量发送。ackMode=0 为尽力传输，新建扩展目标默认使用该模式。ackMode=1 为可靠归档，要求 HTTPS 或 MQTTS、无过滤、完整索引和独立的逻辑归档客户端。MQTTS 要求指定精确无通配符的 `ackTopic`（槽位 0 可先经 `targets.set(id=0)` 设置，未配置则在保存前即返回 `ESP_ERR_NOT_SUPPORTED`）。非加密端点仍可用于隔离网络中的尽力发送。

归档目的地迁移通过 `targets.migrate` 执行：
- `mode:"verify"`：设备向新端点发送前缀核验挑战（HTTPS 头 `X-Probe-Action: verify-prefix` + `X-Probe-Expected-Through`，或 MQTTS 行 `RP1-VERIFY <device> <gen> <client> <tx> <expected>`）；仅当接收端在 SQLite 中确认持有连续完整前缀 `1..expected` 并返回 `confirm:"MIGRATE PREFIX"` 时，设备才更新 NVS 绑定哈希并延续累计 ACK。
- `mode:"new_client"`：切换至 `ack==0` 且未被占用的逻辑客户端槽位建立独立新归档，不清除原客户端进度也不删除历史。

- HTTP POST 每次一条，头 X-Probe-Device 为 eFuse 基础 MAC 的 12 位小写十六进制，X-Probe-Generation 为十进制字符串，X-Probe-Client 为 0–3，X-Probe-Tx 为逐条随机 32 位十六进制。设备显示名不作为主键。服务端若配置令牌，需 Authorization Bearer。归档响应需成功状态及精确 Content-Length，1–383 字节。设备循环读满并验证完整性，截断、超长和缺失确认均触发重发。
- 可靠 MQTT 的 payload 为 ASCII 行 RP1、设备 ID、代次、客户端、tx，五项按单空格连接，后接 LF 和一条原格式数据。等待精确主题对应 SUBACK 成功后以 QoS 1 发布。PUBACK 只表明 broker 收到。确认队列每连接两项，按偏移连续重组，拒绝 retained、越界及错误主题。一个连接一次只发送一条，连接、订阅、发送和等待确认共用 timeoutMs 预算。凭据使用设备 ID 和目标 token。必须配置 broker 的发布和订阅权限，避免其他参与者伪造确认。
- 响应为单个 JSON 对象。下例中的 through 必须等于这次记录 ID，不能泛指接收端更大的前缀。设备、事务、generation、逻辑客户端和确认语句必须全部匹配。

```json
{"ack":{"device":"001122334455","tx":"00112233445566778899aabbccddeeff","generation":"18446744073709551615","client":1,"through":"42","confirm":"DURABLE PREFIX"}}
```

sentThrough 是传输位置，confirmedThrough 是接收端确认位置，ackedThrough 是设备已写入历史控制区的位置。只有最后一项决定下一批可靠同步的起点。目标列表提供 generation、gap、ackError、lastError、retries、nextAt。真正缺口停止同步，不能用发送次数或过滤后的位置补齐。批内已确认的连续前缀可以合并落盘，写入失败从设备已持久化的位置重发。换代后从新代次 ACK 开始。已有非零 ACK 的槽要求存在相同设备、代次、目标槽、URL 与主题的绑定，否则拒绝复用，需改用未占用的逻辑客户端或先在原接收端恢复数据。旧数据库按显示名保存的记录不会自动提升为新设备的完整前缀。

## OTA 与身份

ota.begin 返回非零 otaSession。ota.write 允许重放紧邻的上一块，必须具有相同会话、offset、长度和 SHA-256。其他旧块、缺失会话、越界或错误偏移不能推进写入。ota.end 仅允许当前上传会话。ota.url 自行管理下载，可从 status 读取会话并调用 ota.cancel。取消返回 ESP_ERR_NOT_FINISHED 时仅表示已发信号，继续轮询原 URL 请求，最终以 otaPhase 和 selected 为准。otaStage 0–3 为关闭、写入、取消中和提交中，otaPhase 0–6 为普通、上传、已选槽、待验证、已确认、失败、已取消。rollbackCandidate 仅为 SDK 的镜像候选判断，不证明 bootloader 支持回滚或数据兼容。

tls.install 只接受 USB 管理域，参数为 cert、key 两个 PEM 字符串及 confirm=REPLACE TLS。证书最多 3071 字节，未加密私钥最多 2047 字节。成功返回 nextSHA256，重启后由 status.tlsSHA256 给出实际证书 DER 的 SHA-256。tlsIdentityError 表示加载结果，httpsRunning 才表明服务正在运行。

## 主槽位所有权与任务排队状态字段

- `targets.set(id=0)` 仅接受扩展字段（`name`、`ackTopic`、`token`、`types`、`protocol`、`band`、`channel`）；传入由全局 `target.*`/`reporting.*` 管理的字段时返回 `ESP_ERR_NOT_SUPPORTED`（262）。`targets.list` 返回 `primaryManaged: 1` 标识槽位 0。
- `jobs.set(id=0)` 仅接受主任务/自动启动扩展字段（`name`、`endMinute`、`cooldownS`、`conflict`、`priority`、`missPolicy`、`graceMin`、`maxRetries`、`retryS`）；传入 `job.*` 管理的字段时返回 `ESP_ERR_NOT_SUPPORTED`（262）。`maxRetries` 范围 `0..12`，`0` 表示首次尝试后不重试。
- `jobs.cancel` 返回 `{"cancelled": 1, "persistent": 0}`，明确仅取消当前启动内的排队与重试状态；持久禁用任务须通过 `jobs.set` 设置 `enabled: false`。
- `status` 新增 `queuedGen`、`queuedInstance`、`queuedState`、`replaceJob`；`jobs.list` 新增 `queueState`（0=无、1=等待执行、2=等待资源/I/O租约、3=已启动、4=被更高优先级替换、5=已取消、6=已过期、7=启动失败、8=已完成）与 `primaryManaged`。

- `planGen` 和 `queuedGen` 在同一次启动内比较。主槽的全局配置和扩展配置都参与代次。每个自动计划最多有一个待执行实例，重复调度不会增加失败或重试次数。
- `status.activeFromQueue` 是当前扫描来自的 `queuedInstance` 或替换实例编号，直接启动或空闲为 0。`lastStoppedAt` 是最近一次已登记运行结束的设备单调毫秒（十进制字符串，初始为 "0"）。限时任务的 `stopAt` 由启动完成时间加配置时长计算。
- 扩展任务 `trigger=5` 的 `threshold` 单位为每个完整观测窗口新增接收事件数，`holdS` 为所需连续达标窗口数。窗口从基线到首次满 1000 ms 的检查，间隔不足 2000 ms 只算一次，更长则丢弃并重建。只累计所选协议中监听时间有增长的计数器。未采样和有采样但零事件均不能延续达标状态。获选执行或入队后重新累计。

## history.summary

RP1 USB、BLE、Wi-Fi 共用。非 USB 沿用 reporting.pull 检查。cap 返回 summaryGroups 和 summaryJobs。以下为 RP1 JSON 请求体，轮询时换用新 RP1 请求 ID，保留返回的 job 数字。

```json
{"cmd":"history.summary","group":"spectrum","types":314,"utc":true,"since":"1796083200000000","until":"1796169600000000","bucket":3600,"capacity":512,"timeout":180}
{"cmd":"history.summary","job":123,"offset":0}
{"cmd":"history.summary","job":123,"cancel":true}
```

- 使用 history 的 from/to、boot、session、revision、types、protocol、band、channel、since/until、utc、cache。仅正向。默认 Flash。cache=true 取 RAM token 闭区间，combined=true 合并两种来源，不能同时指定 cache=true 或非零 ID 边界。identity 为 12 位地址十六进制，ssid 分组时填 SSID 字节十六进制。可选 country 参数用于端侧按 Country IE 过滤 Wi-Fi AP/帧记录：留空不限，`"NONE"` 仅匹配未携带 Country IE 的记录，2 位字母数字匹配前两字节（不区分大小写），3 位可附加 `I`/`O`/`X` 精确匹配环境标识，其余格式返回 `ESP_ERR_INVALID_ARG`；启用 country 时非匹配记录及非 Wi-Fi 记录计入 `skipped`。
- group 默认为 spectrum。all、type、protocol、band、channel 逐层增加分组键。device、ssid 限定有相应标识的行。spectrum 同时按设备和信道类记录分组。bucket 为整数秒，0 不切桶，最大 2592000。capacity 为 1–1024，默认 512。timeout 为 1–900 秒，默认 300。split=true 追加 boot、session、revision 三个键。OBS_STATS 的 protocolListen、received、losses 数组按 RF_NONE、Wi-Fi、BLE、802.15.4、ED 排列，单独累计，不与信道行相加。
- result.state 取 running、ready、stale、timeout、failed 或 cancelled，区别于外层 RP1 交付状态。progress 为 ID 进度百分数。ms 为设备任务墙钟毫秒，含抢占和等锁。generation、high、serial、gaps、boot 使用十进制字符串。高水位为查询开始时的 Flash ID 和 RAM token。ready 时返回 total、next、rows，每次最多 6 组，以下次 offset=next 继续直至 next=total。copiedPages 是为本次查询保留的原页副本数。纯 RAM 不依赖 Flash 索引。回收期间使用有界页副本，超出预算返回 stale。gaps 是 ID 缺口数量，skipped 表示不可分组或标识过滤的记录数，overflow 表示超出组容量而遗漏的记录数。三者不同。出现 stale、任务被替换或分页失败要丢弃未完成页。
- first、last、bucket 为微秒。signal、noise、energy、load、clients 均为 [样本数,最小,平均,最大]。缺失指标省略。listen、planned、airUs 和 rateUs 均以微秒计。records 包含 snapshots，rolled 表示 Rollup 行数。windows 为逻辑窗口总数，valid 为可确认有效的窗口数下界，unknownWindows 为通过校验的合并行中无法确认的其余窗口数。scopes 按位汇总有效 Wi-Fi 行的 1 << scope，scope 的 1、2、4 位值分别表示管理、控制、数据帧，位 0 置位表示范围未知。spectrum 对 AP 追加主信道、中心信道和宽度分组，rejected 为拒绝的记录行数。missing 为新增投递缺数，storageLossPeak 为累计存储损失字段最大值。详见 [统计与一致性](PR11_ANALYTICS.md)。
