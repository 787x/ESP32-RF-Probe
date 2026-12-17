# ESP32-C5 RF Probe · PR4 验证报告

本报告严格按源码提交与镜像哈希区分各阶段编译、主机测试及实机验证结果，保留历史旧提交（`910cc2b`、`8de5fdb`）与本轮最终集成修复（`c27b7dd`、`199a0d5`、`439eac2`）的独立证据，不混淆不同提交的验证结论。

---

## 1. 本轮最终集成验证（`c27b7dd` / `199a0d5` / `439eac2`）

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

1. **真实外部 STA 联网与外部电脑接入 SoftAP（BLOCKED）**：受用户保持主机当前 WLAN 连接的约束，未切换主机 Wi-Fi 接入设备 SoftAP，也未在隔离外部路由器上测试跨主机 STA HTTP/HTTPS/WS 与断网重连恢复。
2. **真实外部 MQTTS / HTTPS 接收端与设备端自动归档 ACK（NOT RUN）**：已在主机完成 SQLite/HTTP/本机 MQTT broker/HTTPS 接收端及 C 同步循环测试，但未在独立外部网络服务器上进行真实空口端到端归档闭环。回环与本机 broker 测试不能替代外部联网实测。
3. **`439eac2` 最终镜像重复 1815 秒长测（NOT RUN）**：1816.64 秒完整实机长测执行于 `c27b7dd`；`439eac2` 仅在其上修复 `reload`/`report` 栈溢出与前端按钮/换行并完成全套短程功能、恢复、BLE、租约、回环与 OTA 回归。
4. **实际 Flash 空间回收与长期磨损（NOT RUN）**：1816.64 秒长测期间写入 780,733 B 未触及 8064 KiB 分区回收阈值（`erased=0`）；回收与擦写均衡仅在主机 `check_history.py`（10,020 条追加）中验证。
5. **独立 802.15.4 MAC 信号源与物理断电测试（NOT RUN）**：实机长测中 802.15.4 ED 采集到 915 条能量样本，但周围无 802.15.4 数据帧发射源（`rx=0`）；未执行自动化物理断电故障测试。
6. **未实现或延后项**：`mDNS`（当前 IDF 树无 `mdns` 组件，`cap.mdns=0`）、Beacon 发射与 Country IE 运行测试（按路线留至 PR5）、独立任务完整存储预设及部分高级调度策略尚未实现。

---

## 3. 历史归档证据（旧提交 `8de5fdb` 与 `910cc2b`，仅供参考对照）

- **`8de5fdb` / `902ed3f`**：`docs/evidence/pr4/soak_v9.jsonl`（120 秒实机长测，最低内部堆 25,936 B，883 条历史记录，0 写入错误），正式固件 `build-p4release` SHA-256 `5e53d037d2ec84742eadbada51a3ea0464d6b0c7223174477bb04629695f67a9`。
- **`910cc2b`**：`docs/evidence/pr4/` 根目录保留旧基线测试记录（`ble.txt`、`device.txt`、`gatt.txt`、`loopback.json`、`rollback.txt`、`soak.jsonl`、`upgrade.txt`、`web.txt`），其中旧 `soak.jsonl` 为 1814 秒长测（最低内部堆 19,396 B、`gotIP=0`、`bleConnected=0`）。
