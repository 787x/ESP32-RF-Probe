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
- HTTP POST /rpc 使用 application/octet-stream，不加 LF。WebSocket /ws 使用完整文本帧，实时客户端按自己的游标重复请求 live。浏览器 Origin 必须与 Host 一致。GET / 仅返回自包含页面。无 HTTPS 管理端。上报和 URL 升级的 HTTPS/MQTTS 使用 IDF 证书包且不降级。

## 命令表

所有十进制 64 位值都使用字符串。rev 是启动时随机初始化的 32 位配置版本。字段默认值、可写性、类型、范围和单位由 schema 提供。

|命令|参数及语义|
|---|---|
|status / cap|实际运行、资源、协议、应用槽、支持情况。cap 数字后缀对应 probe_feature_t|
|key / key.rotate / bonds.clear|仅 USB。轮换要求 confirm=ROTATE，清绑定要求 BLE 断开|
|schema / config|offset 从 0 开始，每次最多 24 个字段，返回 count。config 返回脱敏 text|
|preset / plan|preset 数字 0–11 返回预设文本，plan 估算当前配置周期与内存|
|patch / validate|rev 和局部 key=value LF 文本 text，禁止 version 和重复字段。仅 patch 保存|
|import / validateImport|rev 和含 version 的整份 text。缺省字段恢复默认，密码需另行提供|
|reload / defaults|需 rev。defaults 保留 Beacon 组，历史不清除。网络和系统选项重启生效|
|start / pause / resume / stop|mask 位 1、2、4 对应 Wi-Fi、BLE、802.15.4。duration 秒，rounds 轮，0 不限。缺省使用 job 参数|
|cancel|ticket 为调度器票号，已过提交点不可取消。RPC 串行执行，无法中断正在阻塞的同一执行器|
|survey|active、hidden 布尔，ssid、bssid 可选，BSSID 为连续 12 位十六进制。最多 32 条 SDK 结果|
|table|type 1 为 AP，3 为 BLE，offset 从 0 开始，next 为零表示结束|
|live|after 是实时环形缓存位置，types 是事件位图，channel 为可选筛选。返回至多 16 条、missing 和 drops|
|time|utc 为 Unix 秒字符串。设备时间有效性以 trusted 为准|
|report|立即按当前目标发送状态或历史，网络不可用时报错|
|history|见下节|
|flush / format|format 要求 confirm=ERASE HISTORY 且关闭记录|
|protect / unprotect|generation、from、to，持久化 ID 闭区间|
|preview / clear|generation 加过滤器，clear 额外要求 confirm=DELETE RANGE，执行时重新匹配|
|ack|generation、client 数值 0–3、through 字符串、confirm=DURABLE PREFIX。仅完整持久前缀|
|ota.begin / ota.url|size 数字、sha256 小写十六进制、confirm=INSTALL。后者另需 url，自动下载并校验|
|ota.write / ota.end / ota.cancel|offset 为字节偏移，data 为 Base64，每块至多 6144 B，首块必须包含完整头及应用描述符。end 校验并选择下一次启动槽|
|reboot|停止监测并 flush，约 2.5 秒后重启|

## 历史游标

过滤参数 from、to、boot、since、until 为十进制字符串。ID 闭区间，时间为微秒左闭右开。utc、reverse、cache 为布尔值。types 位图，protocol 数值 1–4，band 为 24 或 5，channel、session、revision 为数字。零表示不限。format 0–3 依次为 Binary、CBOR、JSONL、CSV。data 为一条完整 PR3 记录的 Base64。保持原始 HR3 CRC。

首次查询省略游标。后续原样带回 generation、epoch、limit、after 四个字符串和数字 hash，保留原过滤条件。新一轮 Flash 正向增量从 generation、after 启动。RAM 还要带 epoch，其 token 不能归档。code 0 为记录，1 为缺口，2 为结束，3 为过期需重新协商，4 为错误不得推进，5 为预算耗尽可继续。done 表示快照完成。部分索引仅可指定相同且非零的 from、to 抢救。断线时丢弃不完整消息。下游未解决缺口、过滤遗漏、索引不完整、只收到 HTTP 2xx、PUBACK 或 UDP 发送成功均不能自行推进归档。


## RP1 兼容扩展（Schema v9 / 完整 PR4）

- **异步与任务查询**：
  - `{"cmd":"task"}`：返回当前 12 个 RP1 槽位状态（`id`/`cmd`/`state`/`usb`/`accepted`/`started`/`completed`）与 `ioBusy`。
  - `{"cmd":"task","ticket":N}`：查询调度器底层票据终态（`id`/`commandState`/`result`/`submitted`/`finished`）。
  - 异步配置或监测控制超预算时返回 `ESP_ERR_NOT_FINISHED` 与 `ticket`，不假报失败，客户端应轮询 `task` 而非盲目重发。
- **慢速 I/O 隔离**：`ota.url`、`report`、`survey`、`net.test` 在独立 `io-rpc` 任务执行，不阻塞 `status`、`stop`、`cancel`、`ota.cancel` 等控制面命令。
- **多目标上报（4 槽）**：`targets.list`、`targets.set`（`id` 1–3、`enabled`、`name`、`url`、`topic`、`ackTopic`、`token`、`port`、`timeoutMs`、`periodS`、`retryS`、`batch`、`format`、`source`、`client`、`ackMode`、`types`、`protocol`、`band`、`channel`）、`targets.delete`（`id` 1–3）。槽位 0 与 `target.*`/`reporting.*` 双向同步。
- **多任务调度（8 槽）**：`jobs.list`、`jobs.set`（`id` 1–7、`enabled`、`name`、`trigger`、`action`、`mask`、`durationS`、`periodS`、`minute`、`endMinute`、`days`、`threshold`、`holdS`、`cooldownS`、`rounds`、`conflict`、`priority`、`targetId`）、`jobs.delete`（`id` 1–7）、`jobs.run`（`id` 0–7）。槽位 0 与 `job.*` 双向同步。
- **网络测试与扫描**：
  - `{"cmd":"net.test","url":"http://...","timeout":3000}`：返回 `reachable`、`httpCode`、`latencyMs`、`testError`。
  - `survey` 新增 `channel`、`band`、`dwell`、`max` 参数，并在返回中明确报告 `total`、`returned`、`truncated`。
- **实时流优先级与 CSI IQ**：`live` 新增 `priority: true`（读取独立 32 条高优先级统计环 `OBS_STATS`/`OBS_CHANNEL`/`OBS_ED`）、`limit`（1–32）与 `iq: true`（按配置附带 CSI IQ Base64）。
- **脱敏配置回导**：`import` / `validateImport` 支持 `keepSecrets: true`，在回导脱敏导出文本时保留现有 `net.key`/`net.key2`/`net.apkey`。
- **OTA 会话与幂等重试**：`ota.begin` 返回 `otaSession`；`ota.write` 可携带 `otaSession`，对上一分块的精确重复重试（相同 `offset`、长度和 CRC32）返回幂等成功。
- **端到端归档确认协议**：HTTP/HTTPS 响应体或 MQTT `ackTopic` 仅当包含 `{"ack":{"generation":"<u64>","client":<0..3>,"through":"<u64>","confirm":"DURABLE PREFIX"}}` 且请求无过滤条件、`ackMode=1` 时，设备才合并推进 `history_ack`。普通 HTTP 2xx、MQTT PUBACK、UDP 发送成功仅推进 `sentThrough`。
