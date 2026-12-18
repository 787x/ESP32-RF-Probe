# PR5 · Country IE 实验与系统集成

适用固件 0.5.0-rc3。沿用 [PR4 协议](PR4_PROTOCOL.md) 的认证、任务 ID、重试、整包上限和分块。设备不提供实验 SSID 的认证、关联、IP 配置或凭据服务。参考 [esp32-beacon](https://github.com/787x/esp32-beacon) 的独立配置和 Gate 语义。发射调用使用 [C5 v5.5.4 官方 Wi-Fi API](https://docs.espressif.com/projects/esp-idf/en/v5.5.4/esp32c5/api-reference/network/esp_wifi.html)，可用性仍取决于具体驱动和实验条件。

## 配置与 NVS

主配置继续采用 v9。USB、BLE 和 HTTP 共用的 RP1 输入上限 12,288 字节，输出缓冲 24,576 字节。主配置文本上限 8,192 字节，按每个字段最大长度求和的上界为 7,946 字节（含结束符，未考虑字段间约束）。主配置对象 4,036 字节。原 cfgA1、cfgB1、snapshot、Gate 和 v1–v9 迁移保持原位。

新增的 pr4/lab1（隔离管理版为 pr4_test/lab1）含 4 字节 LAB1 魔数、4 字节 CRC32、1 字节已初始化标记、32 × 92 字节定长配置，共 2,953 字节。数组与提交暂存都在 PSRAM。复用 plans.h 的保存、重开回读、冲突隔离和重新加载流程，并区分缺键、读取失败、版本/长度异常、CRC 损坏、内容非法与提交结果不确定。损坏对象不被静默解释为空列表，且可通过可信 RP1 `beacon.replace` 覆盖恢复，不影响其他 NVS 对象或历史分区。缺键时从旧槽构造停用项，首次读取不写入。保存空列表也会写已初始化标记，清空后旧项不会复活。之后主配置中的两个旧槽仅为兼容存档。旧配置不会隐式启用测试。主配置 `defaults` 复位 `beacon_test.enabled` 与 `auto_start` 为 0，同时保留用户持久化的 `rf_gate` 选择与独立的 `lab1` 列表。

Profile 编辑使用整表快照。本地按 id 增删、复制或编辑，客户端携带最近一次列表的 rev 提交。相同修订号的竞争写入只有第一份成功。成功后采用返回的 rev。写入结果不确定时重新读取，不能假定错误代表 Flash 一定未改变。重启后重新获取 rev。更改列表不调用 monitor_apply_locked，不调整历史订阅。备份工具跨对象检查版本，恢复按对象提交，不保证多个独立 NVS 键的全局原子性。

## RP1 增量

| 命令 | 参数及语义 |
|---|---|
| beacon.list | 返回 profiles 数组与 rev。编号 0–31，空位省略 |
| beacon.replace | rev、profiles。整表替换，重复编号、超长、未知字段或非法值拒绝 |
| beacon.preview | profile。返回 frame 十六进制字符串，离线预览不调 Wi-Fi |
| beacon.status | enabled、autoStart、gate、required、region、grant、compiled、maxConcurrent(1)、maxSameChannel(32)、offlinePreviewSupported(1)、offlineVerified(0)、tx24Verified、tx5Supported（结合硬件与当前区域动态计算）、tx5Candidate、tx5Verified、candidateChannels、regionAllowedChannels、canStartNow、lastDriverChannel、lastDriverAccepted、lastDriverError、storeState（未加载时自动探测）、storeError、autoState、autoAttempts、managementConflict、ioBusy、otaBusy、instance、index、runCount、runMulti、runSeconds、runRev、runCountry、runChannel、runBand、accepted、driverActive、admissionError、releaseError、result、reason、startMs、endMs、elapsedMs、remainingMs。NVS 统计可读时提供总条目与空闲条目 |
| beacon.confirm | 调用原 probe_gate_confirm，本次启动有效。等待中的自动模式可能随之启动 |
| beacon.start | rev，加 `index`（单槽）或 `all: true`（可选 `channel` 与 `seconds`，同信道轮发该信道下全部已启用槽位；未指定 `channel` 且启用槽位跨信道时拒绝）。返回 `instance`、`count`、`channel` |
| beacon.stop | 建议携带 instance，过期实例拒绝。可取消等待中的自动模式。空闲重复停止成功 |

示例为单项列表。文本按 UTF-8 字节长度验证容量。国家码为 ISO 两字母大写，第三字节必须是空格、I 或 O。布尔字段使用 JSON 布尔值。

```json
[{"id":0,"name":"Lab A","ssid":"RF-Lab","country":"DEI","note":"","enabled":false,"hidden":false,"rsn":false,"channel":6,"seconds":10}]
```

配置页使用共享 rpc()，连接断开标明未知，重连后读回。RP1 外层 accepted 表示入队；内层 accepted 是本次实例的驱动接受计数。状态时间以开机单调毫秒表示，64 位值使用十进制字符串。admissionError 指最近启动尝试，result 和 reason 需结合 instance 判断。cap.beacon 表示编入，cap9 表示 FEATURE_BEACON 的配置能力，不能作为即刻准入或空口验证证据。

## RF 授权和失败处理

- 复用管理执行器与 15 ms 队列轮询，未新增常驻发射任务。启动需要配置有效，Gate 满足，指定槽启用，内存准入通过。仅接受 MON_IDLE、无活动命令、无所有者、无不兼容管理服务或后台租约的状态。监测中或暂停中直接拒绝，不夺取旧计划和恢复权限。不会自动中止联网、任务或 OTA。
- 获得 RF_BEACON 后采用不可变配置副本。驱动在共享 Wi-Fi 生命周期中以未关联 STA 方式启动，设置设备 region.country，读回驱动区域和实际信道。00、候选列表以外的信道、区域不允许的信道和驱动失败都不进入发射循环。候选信道为 1–11 和 36、40、44、48。检查驱动掩码及读回频段。5 GHz 使用 OFDM 速率并省略 DS 参数元素。双频空口验证待完成。
- 运行时阻止配置写入、其他射频授权和新 I/O 租约。保留状态、配置查询、离线列表预览和停止。支持单槽运行或**同信道多 Profile 轮发**（最多 32 个已启用槽位，PSRAM 快照，目标步进 `102400 / count` µs 且受管理执行器 15 ms 轮询周期与单次最多 1 帧保护约束，避免多槽突发占满 Wi-Fi 发送队列；多槽时按槽位派生唯一本地管理单播 BSSID，单槽保持原 STA MAC）；单射频不支持跨信道并发。`BEACON_AUTO` 自动轮发与首个启用槽位同信道的全部启用项，且仅对瞬态资源冲突重试，永久性区域/配置错误立即失败。完成行为固定为到时停止并归还原授权，调度器下次轮询重新检查任务。移交失败保留租约并报告 release_failed，允许再次停止。无法在计划冲突时自动暂停并恢复。
- 样本固定 100 TU，常规速率、DS、TIM、Country、可选 RSN。Country 三元组只声明当前一个信道和 0 dBm 测试值，不写入发射功率。离线样本地址 02:00:00:00:00:01、时间戳和序号为零；实际调用使用设备 STA 地址、单调时间和驱动序号。空口间隔受任务调度影响，超期不积压补发。无法根据 API 返回值判断实际收到的帧数。

## 历史和资源

复用 OBS_STATE，owner 为 RF_NONE。HR3/HM3 布局不变。phase 7 开始、8 到时、9 用户停止、10 错误，session 对应实验实例，revision 对应运行配置。起止事件使用独立于监听窗口的 window_id=0，不改变普通快照来源。使用 storage.rule[7] 的去向和配额，实验边界不受普通事件 Hz 限速。未记录、无可用订阅、错过事件或淘汰时无法保证重建实例。驱动计数和最近准入错误只保留在 RAM。

状态 RPC 把 probe_info_t 和 history_status_t 合并放入一个 PSRAM 临时对象，批量能力查询使用已生效配置快照，USB 周期通知队列数据区与 `serial_task` 临时通知缓冲迁至 PSRAM，`extract_json_cmd` 改为零堆分配扫描，`scheduler.c` 的 `worker`/`request`/`next_plan` 迁至 PSRAM（释放约 14 KiB 内部 DRAM）。队列控制块仍在内部 RAM。保留原任务栈与准入阈值。新增队列峰值、驱动分配失败、释放错误、擦除错误和历史批次指标。远程管理在内部堆不足时可能返回 busy；保留 USB 恢复路径。具体观测见 [验证记录](PR5_VALIDATION.md)。
