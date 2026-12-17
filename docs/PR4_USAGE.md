# PR4 上手指南

## 安装与恢复

使用 ESP-IDF v5.5.4，按 README 的新构建目录生成固件。检查分区表及板卡型号。量产固件用 UART0 输出应用日志，原生 USB Serial/JTAG CDC 传输 RP1。板子只有 UART 转接器时，不能把该串口当成原生 USB。当前版本不支持 RNDIS、U 盘或 USB OTG。

首次安装需同时写入启用了回滚的 bootloader。新设备在确认分区及数据可覆盖后使用 `idf.py -B build-pr4-release -p COM6 flash`。旧设备先备份整个 Flash 并核对分区表、当前槽、加密和安全启动状态。普通应用 OTA 不会更新旧 bootloader。已有匹配分区的设备可在维护窗口单独更新 bootloader 和确认可覆盖的应用槽，避免覆盖 otadata、NVS 和 history。不要直接将测试构建用于在用设备。

## 初次使用

1. 在电脑安装 Python 3.11+ 和 pyserial，需要 BLE 时另装 bleak。关闭占用原生串口的终端。用 `python tools/probe.py COM6 status` 查看实际固件、启动状态、内存和索引。端口名按实际替换。
2. 运行 `python tools/local_ui.py`，在支持 Web Serial 的浏览器打开 [本机管理页](http://127.0.0.1:8765)，选择 USB 并授权。也可运行 `python tools/local_ui.py --usb COM6`，选择本机桥接并输入终端显示的临时令牌。桥接仅监听回环地址，使用期间独占串口，退出时关闭。不要用普通文件服务器暴露整个项目目录。
3. 打开“首次设置”，通过 USB 获取管理密钥。独立命令为 `python tools/probe.py COM6 key`。该命令向本地终端显示敏感信息，不要录屏或重定向到日志。设备密钥保存在 NVS。需要轮换时，在停止监测后通过 USB 执行 key.rotate，参数 confirm 为 ROTATE。重启后重新读取。USB 连接者具有本地管理员权限。
4. 选择部署地区、POSIX 时区和启动模式。仅配网时保留联网待命。勾选 Wi-Fi 管理，选择 STA 并填写 SSID 与密码，或选择 SoftAP，设置独立的 WPA2 密码。留空热点密码使用设备管理密钥。不要将其作为共享访客网络。APSTA 限 2.4 GHz。保存后手动重启，用 USB 状态读回实际 IP。浏览器打开设备 HTTP 地址，输入管理密钥。HTTP 和 WS 无加密，仅用于受信任的隔离网络，不要映射公网。
5. 蓝牙管理需要启用并重启。通过本机页面的 Web Bluetooth 配对，或设置进程环境变量 PROBE_KEY 后执行 `python tools/probe.py ble:设备地址 status`。设备广播 Probe 和服务 UUID。可用 `python tools/probe.py COM6 bonds.clear` 清除绑定，先断开 BLE。浏览器硬件 API 需要安全上下文或受信任的本机来源及用户授权，普通设备 HTTP 页面和 file 协议不保证可用。
6. 选择监测预设，再按需要单独套用存储预设。先检查修改预览，保存后点击开始监测。监测、记录、上报互相独立。长时间离线采集应事先设置好恢复途径。完整扫描可能断开网络和蓝牙。需要定期访问设备可选分时轮换。存储管理的格式化操作只针对 history，必须显式确认并关闭记录。

## 主动读取和接收

以下示例在 PowerShell 中执行。工具接受直接 JSON 或 @文件名。将 COM6 换为设备 HTTP 地址即可访问网络 RPC，先在进程中提供 PROBE_KEY。不要把密钥放在 URL 中。

```powershell
python tools/probe.py COM6 config
python tools/probe.py COM6 start '{"mask":7,"duration":120}'
python tools/probe.py COM6 live '{"types":320}'
python tools/probe.py COM6 stop
python tools/probe.py COM6 flush
python tools/probe.py COM6 history '{"format":0}' --download sample.hr3
python tools/history_decode.py sample.hr3
```

下载器每次写入完整记录并 fsync，旁边的 .cursor 文件保存最后完整位置。中断后用相同参数和路径继续。结束快照后要读取后续记录，使用上次 generation、after 和新文件名。发现缺口应先人工核查。下载不会自动归档。

`python tools/receiver.py --bind 127.0.0.1 --port 9010` 同时启动 UDP 和 HTTP 接收示例。设备无法直接访问电脑回环地址，测试局域网时绑定专用测试网卡 IP，放行相应端口。目标可填 http://测试机IP:9010/ 或 udp://测试机IP，后者另设端口。HTTP 服务可指定 --tls-cert 和 --tls-key 启用 HTTPS，通过 PROBE_ARCHIVE_TOKEN 环境变量配置令牌，--device 可限定设备 ID。UDP 不进行认证或归档确认，请只绑定受控的测试接口。上报地址不可包含密钥，使用扩展目标的令牌字段。

## 升级

先停止监测，手动 flush，备份配置与历史。上传构建生成的 rf_probe.bin，禁止上传 bootloader、分区表或整片 Flash。命令行执行 `python tools/probe.py COM6 --install build-pr4-release/rf_probe.bin`，成功后另行执行 reboot。也可在固件升级页面选择文件或输入 URL、准确字节数和可信 SHA-256。仅校验完整性和目标，未实现发布者签名认证。升级过程中新写入发生在非运行槽。断线后查看 offset，超时会放弃未提交的镜像。

初次启动等待约 10 秒后复查 otaState。值 1 表示待验证，2 表示已确认。确认后才允许管理端保存新配置。PR3 不能识别 v9，保存新配置后禁止假定能无损降级，必须具备旧 NVS 备份。未验证的旧 bootloader 和跨版本降级不得视为可靠回滚路径。


## Schema v9、HTTPS、多任务与多目标上报

- **Schema v9 兼容迁移**：旧版 v1–v8 配置自动无损迁移至 v9，不重置已有配置与 history 分区。新增/生效字段包括：`reporting.pull`、`reporting.format`、`reporting.usb_mode`、`reporting.ble_mode`、`reporting.ack_mode`、`transport.usb_chunk`、`transport.ble_chunk`、`net.recovery`（`retry|ap|offline`）、`net.https`、`net.connect_s`、`limits.survey`。
- 在扫描任务页管理 8 个任务，在网络与上报页管理 4 个目标。第 0 项与主配置同步，也支持通过 `targets.set(id=0)` 单独配置 `ackTopic`/`token`/过滤。手工调用 `jobs.set/delete` 或 `targets.set/delete/migrate` 时带上列表响应中的 `rev`。成功保存后版本变化，发生冲突需重读并比较。计划修改及目标修改共用版本。正在运行的扩展扫描任务应先停止再编辑。
- 时间计划使用本地日历，未授时时不触发。支持 `missPolicy`：`0`（至多一次，执行前预留）、`1`（窗口内短暂失败按 `retryS`/`maxRetries` 退避重试，实际启动成功或重试耗尽后预留）及 `2`（超时跳过）；冲突策略支持跳过、抢占与排队（`conflict=2`），按优先级择优执行，并可通过 `jobs.cancel` 取消等待/重试/排队中的任务。扩展任务可选无线活动触发（`trigger=5`）。例如 `threshold=5, holdS=2` 要求连续两个约一秒的窗口各新增至少 5 个接收事件，单次突发不能抵扣后续窗口。暂停或漏掉整个窗口后重新累计。修改主任务计划会取消旧排队项，当前扫描仍按已建立的期限运行。
- 在线修改部署区域（`region.country`）后，设备会在空闲边界自动重载 Wi-Fi 驱动区域；在 `driverCountry` 未对齐前（`regionPending=1`）拒绝不一致的射频操作。
- 归档目的地变更（更换服务器 URL/Topic）时，若该逻辑客户端已有非零 ACK，先将原 SQLite 归档数据库迁移至新服务器，再在“网络与上报”页点击“核验迁移”（或执行 `targets.migrate` `mode:"verify", confirm:"MIGRATE"`）；设备仅在新接收端证明持有完整连续前缀后才更新绑定。若要建立独立新归档端，使用 `mode:"new_client"` 切换至 `ack==0` 的空闲逻辑客户端，不破坏已有历史。
- 并发调整目标、隐私和 OTA 时，收到 ESP_ERR_INVALID_STATE 请查看 task、ioBusy、pendingTicket 和 otaPhase。若 USB 客户端报告超时，可用下面的恢复命令。unknown 表示设备无法证明结果，先读回实际状态。

```powershell
python tools/probe.py COM6 --resume 请求ID
python tools/probe.py COM6 task
python tools/probe.py COM6 targets.list
```

## 配置 HTTPS 设备身份

旧版本内置的公用私钥已经公开，请停用对应的信任配置。安装 pyserial 和 cryptography。使用可信 USB 连接，每台设备单独执行一次。将 IP 换成之后实际访问的主机名或固定地址。要轮换或修复证书，也使用同一命令和新的输出文件名。

```powershell
python tools/tls_identity.py COM6 --generate 192.168.4.1 --public probe.pem
# 或者导入已有 PEM 证书和未加密的私钥
python tools/tls_identity.py COM6 --import-pair server.pem server.key
```

生成工具使用主机密码学库产生独立 P-256 密钥，生成的私钥只经 USB 传入设备，公有证书保存到指定的新文件。自签名证书有效期一年。核对工具输出的 SHA-256，再启用 Wi-Fi 和 net.https、保存并重启。端口为 80 时改用 443。通过 USB 核对 tlsSHA256、tlsIdentityError、httpsRunning。配置 PROBE_KEY 后可运行下面的命令。浏览器环境可使用由本地可信 CA 签发且 SAN 匹配实际地址的证书。

```powershell
python tools/probe.py https://192.168.4.1 status --ca probe.pem
```

证书无效、密钥不匹配、存储或内存不足时不会自动改成明文 HTTP。保留 USB 恢复路径。请保护全片备份，它包含明文 NVS 凭据。不要把私钥放进普通配置、命令行参数或仓库。

## 可靠同步与故障诊断

选择一个专用扩展目标，将来源设为历史，确认方式设为可靠归档，先关闭周期触发并手动试发。HTTPS/MQTTS 使用 SDK 信任包验证服务器，需可信时间、正确域名与受信任证书。管理页面的自签名证书不会改变出站信任。设备 ID 是 eFuse 基础 MAC 去掉分隔符后的小写字符串。MQTT 示例需要 paho-mqtt 2.x。按设备和逻辑客户端隔离主题及权限，接收端用户名对应的密码由 MQTT_PASSWORD 提供。

```powershell
python tools/receiver.py --bind 127.0.0.1 --port 9010 --db probe.sqlite --tls-cert server.pem --tls-key server.key --device 001122334455
python tools/mqtt_receiver.py broker.example.org 001122334455 1 probe/one/data probe/one/ack --username archive --db probe.sqlite
```

HTTP 示例需将回环地址换为专用测试网卡才能接收设备流量。MQTT 设备用户名为设备 ID，密码为目标 token。源 2 支持 Binary、CBOR、JSONL 和 CSV，四种均提取完整 HR3 并验证 CRC。SQLite 使用 WAL 和 FULL 同步，设备、代次、客户端及十进制记录 ID 分开存放。冲突记录不覆盖。重启时继续使用原数据库。重复记录重新确认，不产生重复存储。

GET /progress 返回数据库完整前缀。前缀缺口可从其他已验证备份补回相同设备与代次的原始 HR3，再触发重发。若记录已不可恢复，保留缺口证据，停止该客户端自动同步。没有自动跨缺口 ACK。独立接收端不要共用归档客户端。更换接收端时请迁移原数据库或使用空闲客户端。可靠模式不允许筛选，分析用途的筛选传输应选尽力发送。归档确认和淘汰策略仍独立。

## 已知使用边界

统计环 32 条与单在途 I/O 租约并发 1 为固定内存预算。尚无 mDNS（ESP-IDF v5.5.4 核心未内置）、按任务切换独立的完整存储配置、或多目的地共享同一逻辑归档客户端的功能。仅在启动基础设施可用时提供 USB 降级修复，不能保证硬件故障、驱动初始化失败或 NVS 本身不可用时仍可写配置。

### 槽位 0、重试与取消说明

- 上报目标槽位 0 的地址、端口、周期、格式及归档开关在系统配置 `target.*`/`reporting.*` 中修改；`targets.set(id=0)` 与 Web 表单仅修改槽位 0 的扩展字段（名称、ACK Topic、Token、过滤条件），不会被全局配置覆盖。
- 任务槽位 0 的基础触发计划在 `job.*` 中修改；自动启动及主任务的重试次数与退避间隔可通过 `jobs.set(id=0, maxRetries=..., retryS=...)` 配置。`maxRetries=0` 表示失败后不重试。
- `jobs.cancel` 仅取消当前开机周期内的等待、排队及重试状态（重启后自动恢复）；如需重启后仍不执行，请将任务 `enabled` 设为 `false`。
- 变更 `storage.*` 配置触发历史双缓存重建时，会校验剩余内部堆不低于 `storage.internal_kib`（默认 32 KiB）；若 SoftAP 与 BLE GATT 或全协议扫描同时运行导致内部堆低于该阈值，需先停采或关闭非必要传输后重试。
