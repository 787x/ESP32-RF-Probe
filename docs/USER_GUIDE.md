# ESP32-C5 RF Probe 使用指南

适用版本为 0.5.0-rc3。管理界面与设备共用 RP1。初次使用先通过 USB 查看设备和存储状态，确认没有采集需求时保持待命。

## 安装与连接

1. **核对硬件**：目标为 16 MiB Flash、8 MiB PSRAM 的 ESP32-C5。实测 USB 接口为芯片原生 USB Serial/JTAG，Windows 可用 `python -m serial.tools.list_ports -v` 核对端口，示例中的 `COM6` 需按实际替换。
2. **开箱即用热点直连（推荐）**：正式固件默认开启 `CONFIG_PROBE_QUICKSTART_AP=y`。全新烧录（或恢复默认配置重启）后，插电即自动发出 SoftAP 热点 **`RF-Probe`**（WPA2 密码 **`rfprobe123`**，默认区域 `US`、时区 `CST-8`）。手机或电脑连上热点后，浏览器打开 **`http://192.168.4.1`** 自动通过 `/bootstrap` 完成直连，无需安装 Python 或手输 32 位密钥。
3. **三档免密直连策略与密钥管理**：在「首次设置 → 网页免密直连与密钥管理」可随时切换并持久化生效（无需重启）：
   - `0 · 关闭`：禁用免密引导，所有 Wi-Fi 访问均须 32 位管理密钥；
   - `1 · 仅热点免密（默认）`：仅纯 SoftAP（`192.168.4.x`）自动免密直连，切到 STA 路由器后自动恢复 32 位密钥校验；
   - `2 · 局域网全局免密`：SoftAP 与 STA 模式下，私有局域网网段（RFC1918）均可自动免密直连（仅建议用于个人/家庭可信 Wi-Fi）。
   页面提供「一键复制当前管理密钥」，浏览器也会按站点自动记住已验证的密钥。接入外部路由器前建议修改默认热点密码。
4. **USB 连接与本地管理**：若设备已切为纯离线静默采集或需要修复配置，可直接通过 USB 接入：
   - **浏览器直连**：用 Chrome/Edge 打开 [index.html](../components/probe/index.html)，选 **USB · Web Serial**（打开与关闭串口时前端会先拉低 RTS 再拉低 DTR，避免触发 ESP32-C5 原生 USB-Serial-JTAG 的 `ESP_RST_USB` 硬件复位；若需拔线或异常断开后自动继续采集，请将启动模式设为 `MONITOR_AUTO`）；
   - **本机桥接**：运行 `python tools/local_ui.py --usb COM6`，访问 `http://127.0.0.1:8765` 并选 **USB · 本机桥接**（注意桥接进程会独占串口，退出后释放）；
   - **CLI**：运行 `python tools/probe.py COM6 status` 和 `python tools/probe.py COM6 cap`（远程连接通过环境变量 `PROBE_KEY` 传入密钥）。
5. **配网与热重载**：在「网络与上报」选择 STA、SoftAP 或 APSTA，设置实际使用地的 `region.country`（默认 `US`）。监测空闲时修改网络/热点参数会直接热重载生效，无需整机重启；修改启动模式等系统参数可使用弹窗中的「保存并立即重启」。启用 HTTPS 前按 [证书操作](PR4_USAGE.md) 通过 USB 安装独立证书与私钥。

## 监测与任务

- **工作模式一键切换**：在「概览」和「首次设置」顶部可直接切换三种常用工作模式，确认后点「保存并立即重启」生效：
  1. **热点交互模式（默认）**：`NETWORK_STANDBY` + SoftAP + `time-slice`，插电即开热点供随时调试与手动扫描；
  2. **插电静默采集 · USB 取数**：`MONITOR_AUTO` + 全协议监测 + Flash 混合存储 + `net.policy=4`（关闭 Wi-Fi/BLE 发射，零干扰全速采集），需要时插 USB 导出数据；
  3. **插电静默采集 · 定时开窗网页取数**：同上自动落盘 Flash，但保留 SoftAP + `time-slice`（可自定义静默采集时长与热点窗口时长，默认 300s / 60s），免插线定时连网页导数据。
- `NETWORK_STANDBY` 是出厂模式，按配置启动管理服务，默认不扫描。`MANUAL` 初始化后等命令。`MONITOR_AUTO` 使用已启用的协议和自动计划。`SCHEDULED` 执行计划，日历依赖有效本地时间。`BEACON_AUTO` 的独立开关见下文。
- 从“扫描任务”选择均衡监测、5 GHz、固定 6 信道、BLE 优先、802.15.4 优先或低数据量，再分别设置协议、信道、驻留时间、过滤与统计窗口。选中预设只修改草稿，审阅并保存后生效。通过“系统与诊断”的字段搜索访问高级配置。
- 协议掩码按 Wi-Fi 1、BLE 2、802.15.4 4 相加。启动后核对 phase、owner、mask 和各协议 listen。共享射频采用轮换，轮次和实际采样时长比单看墙钟时间更有意义。固定信道网络共存、扫描优先、管理时间窗与离线模式对可用协议有不同约束。切换时管理端可能暂时离线。
- Wi-Fi 监听与 AP 扫描不同。频段、监管区域、驱动和 DFS 限制可能使候选信道不可用。空口时间为估算，BSS Load 取决于接收的声明。CSI 只在编入并启用且有有效样本时有意义。摘要与原始 IQ 的存储开销不同。BLE 与 802.15.4 页面分别查看广播、MAC 和能量检测结果。无样本、错误、零活动和丢失不可互相替代。
- **Wi-Fi 四视图频谱与长期空闲信道分析**：在「Wi-Fi」页与「历史与分析」页顶部提供 **接入点 / 信道评级 / 信道图 / 时间图** 四个自包含视图（零外部 CDN）：
  - **接入点**：直接展示解码后的 SSID、BSSID、主/中心信道与带宽（20/40/80/160 MHz）、Wi-Fi 4/5/6 代际、加密方式、**路由器 Beacon 广播的国家码（Country IE）**、BSS Load 与连接终端数；长期历史模式下额外聚合出现次数与最小/平均/最大 RSSI。
  - **信道评级**：排除监管受限与 DFS 关闭信道后，按 20/40/80/160 MHz 给出推荐空闲信道与 10 星综合评分（融合重叠 AP 信号、窗均帧数、空口估算与 BSS Load）。
  - **信道图 & 时间图**：纯 SVG 绘制 2.4 GHz / 5 GHz 频宽重叠谱图，以及跨时段的 AP RSSI 趋势与信道繁忙度趋势；支持一键加载最近 200 / 500 条 Flash 历史（`OBS_AP + OBS_CHANNEL`）进行长期分析。
  - **自动校时与历史可读性**：网页连接未校时设备时会自动同步浏览器当前时间；「历史与分析」默认按最新在前检索并直接展示 SSID、国家码、带宽与信道帧数摘要。
  - **后续改进方向**：当前长期历史分析复用现有 `history` 分页接口；面向数万条跨天 Flash 记录的秒级聚合，计划在后续版本新增固件端历史汇总接口（如 `history.summary`）直接返回端侧聚合统计。
- 槽 0 基础参数由 job.* 管理。其余任务可在表格点“编辑”，设置是否启用、时长、周期、星期位图、起止分钟、触发阈值、持续时间、冷却、重试和冲突策略。星期日为 1，星期一为 2，全部为 127。触发冲突可跳过、抢占或排队。取消仅对本次运行或等待生效，持久停用需取消勾选后保存。重连时查看 activeRun、queuedInstance 和 task，避免重复启动。

## 离线记录、上报与历史

在存储管理选择长期记录、均衡存储、详细记录、仅 RAM、关闭存储或仅统计，按需启用记录。PSRAM 断电丢失。需要持久化时选择 Flash 或混合并检查各类规则的去向、保留天数、容量、压缩和淘汰顺序。在「历史数据」页可使用「停止采集并刷盘到 Flash」一键将 PSRAM 尾窗刷入 Flash 再下载。在「存储管理」点「格式化历史分区」时，固件与网页会自动停止采集、临时挂起记录、清空分区并恢复原存储设置，无需手动关闭 `storage.enabled`。写入批次越大，未提交数据的掉电风险越大。关闭 reporting.push、USB/BLE 周期推送和各扩展目标，停用上报任务，仍可独立记录和主动拉取。

```powershell
python tools/probe.py COM6 start '{"mask":7,"duration":120}'
python tools/probe.py COM6 live '{"types":320}'
python tools/probe.py COM6 stop
python tools/probe.py COM6 flush
python tools/probe.py COM6 history '{"format":0}' --download sample.hr3
python tools/history_decode.py sample.hr3
```

下载器按完整记录写入并维护同名 .cursor。中断可用相同参数续传。generation、after、limit 和 64 位 ID 保留十进制字符串。H_MORE 续读本记录，H_END 结束快照，H_STALE 需核查快照与代次，H_GAP 先调查缺口，H_ERROR 先排查设备。实时缓存位置与持久 ID 分开使用。读取、下载、HTTP 2xx 和 MQTT PUBACK 均不会单独证明持久归档。只有接收端验证并保存完整连续前缀后才能确认。不要用跳过缺口的方式推进 ACK。

网络目标最多 4 个，槽 0 基础参数由 reporting.* 和 target.* 管理。HTTP、MQTT、UDP 的支持范围及 HTTPS / MQTTS 归档示例见 [接收与迁移](PR4_USAGE.md)。令牌留空保留原值。更换端点前先处理旧凭据和归档绑定。可靠归档不能筛选记录。通过 used、protected、pending、writeErrors、eraseErrors 和各客户端确认位置跟踪容量与故障。

## Country IE 实验

1. 不启用发射也能使用“Beacon 实验”。选空位，填名称、SSID、国家两字母码和环境（空格、I、O），选择 2.4 GHz 信道 1–11 或 5 GHz 信道 36、40、44、48，设置时长为 **`0`（持续发射直到手动停止）** 或 `1–65535` 秒。名称 1–16 字节，SSID 1–32 字节，备注最多 32 字节。隐藏时帧中 SSID 元素长度为 0。WPA2-PSK 选项只声明协议能力，不保存密码、不提供接入。
2. “校验并预览”处理未保存草稿。“导出离线帧”保存无 FCS 的原始样本。保存、复制、删除或导入会按 Revision 一次替换整个列表，最多 32 项。列表导入格式为 JSON 数组。遇到版本冲突先备份草稿再重新读取。系统开关与列表分开保存。旧版两个槽只在尚未单独保存列表时作为初始值。
3. 实际射频实验仅限获准的屏蔽环境，需独立接收设备。设置真实区域，不能使用 `00`。停止监测和扫描，等待 I/O 和升级结束。**支持保留 Wi-Fi SoftAP 热点与 BLE 蓝牙共存**：当 SoftAP 在线时，启动发射会自动将热点切换到目标发射信道（支持 2.4 GHz 与 5 GHz）并通过 `WIFI_IF_AP` 同信道发帧，停止后自动切回原热点信道；若为纯 STA 模式或 AP 切换失败，固件会自动临时离线发射并在结束后恢复网络。帧内 Country IE 不会改变驱动监管区域，不支持 DFS 发射。当前 2.4 GHz（信道 6）已完成独立 ESP32-S3 空口接收验证；5 GHz（信道 36、40、44、48）已完成 C5 实机驱动准入验证，尚无独立 5 GHz 空口接收证据。支持单槽或同信道多 Profile 轮发（最多 32 个槽位，单射频不支持跨信道并发发射）。
4. 仅在满足实验条件时启用总开关与目标项。RF Gate 打开时每次启动需要确认，关闭后持久保存，不会要求每次确认。自动启动需另选 BEACON_AUTO 和 auto_start，满足条件后自动轮发与编号最小的已启用项同信道的全部启用项。**自动模式等待 Gate 时，确认可直接触发实验。** 手动模式可使用“启动当前已保存项”或“轮发当前信道全部启用项”，停止或到时释放资源。管理断开不会延期。重连读取 beacon.status，查看实例、运行版本、剩余时间、停止原因和驱动接受计数。release_failed 时重试停止，检查 grant。驱动接受计数不能证明实际发射成功。

```powershell
python tools/probe.py COM6 beacon.status
python tools/probe.py COM6 --preview-profile profiles.json --index 0 --frame sample.bin
python tools/beacon_verify.py sample.bin profiles.json 0
python tools/beacon_verify.py lab.pcap profiles.json 0 --pcap --bssid 02:00:00:00:00:01
```

最后一条的地址要替换为授权实验设备的实际 BSSID。只接受 classic pcap 的裸 802.11 或 radiotap，保留 FCS 的抓包另加 --fcs。解析器严格匹配本版本的 IE 布局。隐藏帧无法反推配置中的 SSID。原始样本、抓包文件与驱动统计应分别标注来源。

## 备份与恢复

```powershell
python tools/probe.py COM6 --backup-settings settings.json
python tools/probe.py COM6 --restore-settings settings.json
```

配置包包含脱敏主配置、任务、上报目标扩展项和实验列表，不含密码、管理密钥、TLS 私钥、绑定密钥、令牌值或历史数据。SSID、备注和服务器地址仍应私密保存。恢复前停采、停上报、确认目标设备与凭据匹配，单独备份当前设置。工具检查 Revision，按对象提交，最后读回核对。跨对象恢复遇错会停止，已提交对象仍保留，检查差异后再重试。不能把恢复操作当成整机原子回滚。迁移到新设备先配网并单独配置令牌、TLS 和密钥。精确灾备需要妥善保管原板整片 Flash 备份，避免跨设备复制身份。升级、降级与首次启动回滚见 [发布说明](RELEASE_NOTES.md)。
