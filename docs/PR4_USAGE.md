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

`python tools/receiver.py --bind 127.0.0.1 --port 9010` 同时启动 UDP 和 HTTP 接收示例。设备无法直接访问电脑回环地址，测试局域网时绑定专用测试网卡 IP，放行相应端口。目标可填 http://测试机IP:9010/ 或 udp://测试机IP，后者另设端口。示例按 generation 和 ID 去重保存 HR3 到 SQLite，拒绝缺口和身份冲突，不执行设备 ACK。接收端本身不提供 TLS 或鉴权，不可暴露在公共网络。

## 升级

先停止监测，手动 flush，备份配置与历史。上传构建生成的 rf_probe.bin，禁止上传 bootloader、分区表或整片 Flash。命令行执行 `python tools/probe.py COM6 --install build-pr4-release/rf_probe.bin`，成功后另行执行 reboot。也可在固件升级页面选择文件或输入 URL、准确字节数和可信 SHA-256。仅校验完整性和目标，未实现发布者签名认证。升级过程中新写入发生在非运行槽。断线后查看 offset，超时会放弃未提交的镜像。

初次启动等待约 10 秒后复查 otaState。值 1 表示待验证，2 表示已确认。确认后才允许管理端保存新配置。旧固件不能识别 v8，保存新配置后禁止假定能无损降级，必须具备旧 NVS 备份。未验证的旧 bootloader 和跨版本降级不得视为可靠回滚路径。


## Schema v9、HTTPS、多任务与多目标上报

- **Schema v9 兼容迁移**：旧版 v1–v8 配置自动无损迁移至 v9，不重置已有配置与 history 分区。新增/生效字段包括：`reporting.pull`、`reporting.format`、`reporting.usb_mode`、`reporting.ble_mode`、`reporting.ack_mode`、`transport.usb_chunk`、`transport.ble_chunk`、`net.recovery`（`retry|ap|offline`）、`net.https`、`net.connect_s`、`limits.survey`。
- **HTTPS 管理**：设置 `net.https=1` 后重启生效（内置 ECDSA P-256 自签名证书；使用 `tools/probe.py --insecure https://...` 访问）。若内部 RAM 不足，拒绝启动并返回 `ESP_ERR_NO_MEM`，绝不静默降级为 HTTP。
- **多目标上报与接收端归档**：运行 `python tools/receiver.py --bind 0.0.0.0 --port 9010 --db probe.sqlite [--token SECRET] [--tls-cert cert.pem --tls-key key.pem]`。接收端使用 SQLite `WAL + synchronous=FULL` 持久化 HR3 记录，仅在连续前缀无缺口时返回 `DURABLE PREFIX` 确认；可通过 `GET /progress` 查询各设备/代次/客户端的归档进度。
- **多任务管理**：在 Web UI「扫描任务」页或通过 `jobs.set`/`jobs.list`/`jobs.run`/`jobs.delete` 管理最多 8 个独立持久化任务；在「网络与上报」页管理最多 4 个独立上报目标并测试目标连通性。
- **故障恢复**：即使 NVS 配置损坏或硬件降级，原生 USB Serial/JTAG 管理通道仍保持可用，可通过 `status`、`defaults`、`import`、`reload` 恢复，设备绝不自动擦除 NVS 或 history。
