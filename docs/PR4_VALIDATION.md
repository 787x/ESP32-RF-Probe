# ESP32-C5 RF Probe · PR4 验证报告

本报告严格区分**本轮最终源码（Schema v9）**的编译、主机测试与实机验证结果，以及**历史旧提交（`910cc2b`）**的归档证据，不混淆不同提交的测试结论。

## 1. 最终构建与分区检查

- 工具链：ESP-IDF `v5.5.4`，目标芯片 `esp32c5`，16 MiB Flash / 8 MiB PSRAM，分区表 `partitions.csv`（`ota_0` 4 MiB、`ota_1` 4 MiB、`history` 8064 KiB）。

| 构建变体 | 固件体积 | 4 MiB OTA 槽余量 | 分区检查 | 结果 |
| --- | --- | --- | --- | --- |
| `build-p4release`（含 CSI、HTTPS） | 1,977,664 B (`0x1e2d40`) | 2,216,640 B (53%) | `tests/check_layout.py` PASS | **PASS** |
| `build-p4nocsi`（无 CSI、含 HTTPS） | 1,972,144 B (`0x1e17b0`) | 2,222,160 B (53%) | `tests/check_layout.py` PASS | **PASS** |

实测镜像 SHA-256（`build-p4release/rf_probe.bin`）：`5e53d037d2ec84742eadbada51a3ea0464d6b0c7223174477bb04629695f67a9`。

## 2. 主机单元测试与 PR1–PR3 回归

| 测试项 | 命令 | 结果与关键指标 |
| --- | --- | --- |
| 配置 Schema v9 & PR3 历史故障注入 | `python tests/check_history.py` | **PASS**（最大编码配置 7946 B ≤ 8192 B；`cfg=4036` B；10020 条追加账本、擦写均衡、损坏恢复、HR3/CBOR/JSONL/CSV 交叉校验全部通过） |
| 无线帧解析器 ASan 边界测试 | `python tests/check_parsers.py` | **PASS**（每解析器 100,000 条精确长度边界输入） |
| 接收端持久化归档确认单元校验 | `tools/receiver.py` `ingest()` / `query_progress()` | **PASS**（连续前缀确认 `DURABLE PREFIX`、缺口阻断推进、补齐缺口后自动推进、重复幂等、内容冲突拒绝） |

## 3. 本轮实机验证（ESP32-C5 on `COM6`，Schema v9）

| 测试项 | 命令 / 方式 | 结果与实测数据 |
| --- | --- | --- |
| USB RP1 综合集成与参数校验 | `python tests/pr4_device.py COM6` | **PASS**：密文脱敏、过期 `rev`、非法 `band=12`、反转区间 `from>to`、非布尔 `cache`、过滤 `ack`、`limits.live=257` 全部拒绝；噪声/坏 CRC/拆包/粘包/幂等重放/ID 冲突通过；`cap`、`task`、`targets.*`、`jobs.*` 通过；4 格式历史解码与零自动 ACK 通过；暂停态修改 `job.period_s` 不丢失 `pauseReason` 且恢复正常；`live` `streamGen`/过期游标 `stale=1` 与 PR2 完整性元数据通过；`start`/`pause`/`resume`/`stop`/`flush` 通过 |
| Web UI 全字段与移动端测试 | `python tests/pr4_web.py COM6` | **PASS**（Headless Edge + `local_ui.py` USB 桥接）：全部 223 个可写已实现 Schema v9 字段渲染（缺失 0）；非法参数拒绝、合法保存回读通过；历史分页查询 12 行；12 个页面 390×844 移动端零横向溢出、零 `pageerror` |
| OTA 升级与配置/历史保留 | `python tests/pr4_ota.py COM6 build-p4release/rf_probe.bin` | **PASS**：超大镜像、取消、损坏头/芯片 ID 均拒绝；`ota_1` → `ota_0` 槽切换成功；+2.5s `otaState=1`（待验证）、+15.8s `otaState=2`（已确认）；`generation`、`high` 与配置完整保留；实测亦完成从旧版 Schema v8 固件直接 OTA 升至 v9 并自动迁移配置 |
| 无线 AP 扫描、脱敏回导与双环实时流 | COM6 实机脚本 | **PASS**：`survey` 扫描到 11 个真实 AP（`total=11, returned=11, truncated=0`）；`validateImport keepSecrets=True` 通过；`live priority=True`（32 条统计环）与默认环（128 条）独立可用 |
| 120 秒综合实机稳定性测试 | `python tests/pr4_soak.py COM6 --seconds 120` → `docs/evidence/pr4/soak_v9.jsonl` | **PASS**：23 次采样、零重启、零 Flash 写错误；累计有效监听 `62.54 s`（Wi-Fi 24 轮 / 840 帧、BLE 24 轮 / 3215 帧、ED 24 轮 / 96 样本，0 丢弃）；历史新增 883 条（写入 585,287 B）；最低内部堆 **25,936 B**（较旧基线 19,396 B 显著提升）、最小连续块 **15,360 B**、最低 PSRAM **4,191,116 B**；各任务栈余量健康（`rpcStack=1356`、`usbStack=1076`、`ioStack=1928`、`radioStack=1956`、`parserStack=4444`、`historyStack=4096`） |

## 4. 历史归档证据（旧提交 `910cc2b`，仅供参考对照）

`docs/evidence/pr4/` 中保留了旧提交 `910cc2b` 的历史测试记录（`ble.txt`、`device.txt`、`gatt.txt`、`loopback.json`、`rollback.txt`、`soak.jsonl`、`upgrade.txt`、`web.txt`），其中 `soak.jsonl` 为旧固件 1814 秒长测（最低内部堆 19,396 B、`gotIP=0`、`bleConnected=0`），不代表本轮最终源码的真实联网或最终长测结论。

## 5. 尚未验证项目与剩余风险（NOT RUN / BLOCKED）

受限于当前单机 USB 实验环境（无隔离测试路由器、无外部 MQTT/HTTPS 服务器、未执行 30 分钟长时独占串口），以下项目标记为 **NOT RUN**，建议在具备测试网络与外设环境时补测：

1. **最终固件 ≥ 1810 秒综合长测**：本轮已完成 120 秒严格断言实机长测（`soak_v9.jsonl`），完整 1810 秒长测尚未运行。
2. **真实外部 Wi-Fi STA / SoftAP / HTTPS / MQTTS 联调**：包括外部路由器分配 IP 后跨主机访问 HTTP/HTTPS/WS、SoftAP 外部终端关联、断网恢复（`net.recovery=ap/offline`）、向独立主机 `receiver.py` 执行端到端 HTTP/HTTPS/MQTTS 上报与自动归档确认。
3. **本轮最终固件的 BLE GATT 持续连接与强回滚镜像重测**：`pr4_ble.py` 与 `PROBE_FORCE_ROLLBACK` 回滚构建在旧提交 `910cc2b` 已验证，本轮 Schema v9 最终镜像上尚未重跑。
4. **PR3（Schema v7）→ PR4（Schema v9）跨版本实机升级与未确认回滚**：v1–v8 → v9 迁移已在主机 `check_history.py` 和 v8 → v9 实机 OTA 中验证，PR3 旧二进制直升 PR4 的物理回滚路径需在隔离测试板单独复核。
