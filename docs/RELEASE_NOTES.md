# 0.5.0-rc3 发布说明

> 注：本文件记录 PR5（`0.5.0-rc3`）发布包基线及其固定校验值。此后 `main` 分支已陆续合并 PR6–PR11（含开箱即用 SoftAP、四视图频谱分析、PR9 自适应压缩、PR10 HR4 块存储与 Schema v11、PR11 端侧历史聚合），最新特性与升级/降级注意事项请一并参阅 [README](../README.md)、[PR9 压缩](PR9_COMPRESSION.md)、[PR10 存储](PR10_STORAGE.md) 与 [PR11 分析](PR11_ANALYTICS.md)。

本版本对应已合并的 PR5（`0.5.0-rc3` 候选版本），供隔离测试和集成验收；尚未发布远程 Release 或创建正式版本标签。目标硬件为 ESP32-C5（16 MiB Flash、8 MiB PSRAM），使用 ESP-IDF v5.5.4，维持 RP1、v9、HR3/HM3 和现有 16 MiB 分区布局。

相对 `0.5.0-rc1`/`rc2` 的关键更新：

- 修复 `beacon.c` / `plans.h` 中 `lab1` 损坏无法通过 `beacon.replace` 恢复的问题，细化缺键/读取失败/版本或长度异常/CRC 损坏/内容非法/提交不确定诊断；空列表持久化后重启不会复活旧版 v9 槽位。
- 修复 `rpc.c` 恢复默认配置时保留整个 `beacon_test` 对象的问题：`defaults` 现复位 `enabled`/`auto_start` 为 0，同时保留持久化的 `rf_gate` 选择与独立的 `lab1` 列表。
- 完善 Beacon 生命周期状态机、有界自动启动重试（最多 5 次）、拒绝手动启动不误清自动等待、释放失败重试保留原始错误，以及 `beacon.status`/`cap` 中编入/候选/区域允许/驱动准入/离线与空口验证的清晰区分。
- 修复 Web UI 重连/切换设备时先查 `cap` 再读 Beacon、清理旧设备状态、未保存草稿切换提示与异常存储恢复提示。
- 强化 `tools/probe_settings.py` 写入前全量结构/字段/依赖/凭据校验、依赖安全提交顺序和中断回读诊断。
- 新增**同信道多 Profile 轮发**（`beacon.start` 支持 `all: true` 与可选 `channel`/`seconds`，最多 32 槽位放入 PSRAM 快照，以 `102400 / count` µs 均匀错开发送，多槽时按槽位派生唯一本地管理单播 BSSID，跨信道不指定 `channel` 拒绝；`BEACON_AUTO` 自动轮发与首个启用槽位同信道的全部启用项）。
- 修复 `beacon.c` / `rpc.c` / `index.html` / `probe_settings.py` 审查问题：`beacon.status` 在未加载时自动探测存储、结合 `SOC_WIFI_SUPPORT_5G` 与当前区域动态计算 `tx5Supported`、`BEACON_AUTO` 永久配置错误不再因 `io_busy` 误判重试、Web UI 停止实验空指针防护与重新读取草稿提示、`probe_settings.py` 写入前范围预校验与顺序无关回读比对。
- 将 `scheduler.c` 的 `worker`/`request`/`next_plan` 与 `links.c` 的 USB 通知临时缓冲迁至 PSRAM，并将 `extract_json_cmd` 改为零堆分配扫描，释放约 14 KiB 内部 DRAM，30 分钟长测最低内部堆由 11.3 KiB 提升至 29.4 KiB，管理窗口 BLE 准入全面通过。

详见 [使用指南](USER_GUIDE.md)、[架构](PR5_ARCHITECTURE.md) 与 [验证记录](PR5_VALIDATION.md)。

## 从源码构建

激活仓库对应的 ESP-IDF v5.5.4 工具环境，在干净的构建目录执行：

```powershell
idf.py -B build-p5release -DSDKCONFIG=build-p5release/sdkconfig build
python tests/check_layout.py build-p5release
python tools/package_release.py build-p5release
```

### 0.5.0-rc3 正式发布包产物与校验值

| 文件 | 字节 | SHA-256 |
|---|---:|---|
| bootloader/bootloader.bin | 22256 | `4d60d4f3d3c30e03805c408c6d8334d1db91c606b3a4e2ce994016c2b7261ff7` |
| partition_table/partition-table.bin | 3072 | `9d6d491bf7843130abba77bdf68596db60f171156a4c7139b6ab0fd847465b54` |
| ota_data_initial.bin | 8192 | `7d2c7ac4888bfd75cd5f56e8d61f69595121183afc81556c876732fd3782c62f` |
| rf_probe.bin（正式版，含 CSI） | 2039888 | `0e43e188b736b46f9050270b7906fffc20af6d3deca2aec395cf2393b8fb5bea` |
| index.html | 104342 | `c5b473eda55edad58dde0bc5c20b31bbe12e1759ae2680c9c7a0d1941cd8c159` |
| rf-probe-c5-0.5.0-rc3.zip | 1215819 | `f793edc59488e79698df34d066fb5349fbf2fb9b91084285318be6b5b35e4c6e` |

其他 `0.5.0-rc3` 构建镜像（对应 `96951c9` 实机验收基线）：

| 构建 | 字节 | OTA 剩余字节 | SHA-256 |
|---|---:|---:|---|
| 无 CSI 可选构建（`build-p4nocsi`） | 2035440 | 2158864 | `7dfee3a607fb93fefb23d135fb8942a247547e51f636f87534ab64c9e13d8645` |
| 隔离管理测试构建（`build-mgmt`） | 2037760 | 2156544 | `8ea94a23d7b5824a3bd7b0278ccfbdd07ca1f8889cbb35514a4652b31966bbf5` |
| 强制回滚测试构建（`build-reviewforce`） | 2037696 | 2156608 | `5b9ef8faa8898a6b0901d5fac33b064b4c09aecb78a08870c8f18f6384f47f1a` |

## 首次安装

仅用于已核对容量、分区、安全启动与加密状态的空白板。使用 `Get-FileHash` 核对 ZIP 和包内 `SHA256SUMS`。在解压目录使用以下命令，按实际 USB 端口替换 `COM6`：

```powershell
python -m esptool --chip esp32c5 -p COM6 write_flash "@flash_args"
```

`flash_args` 使用 DIO、80 MHz、16 MB。`bootloader` 在 `0x2000`，分区表在 `0x8000`，OTA 初始选择信息在 `0x1d000`，`ota_0` 在 `0x20000`，`ota_1` 在 `0x420000`（每槽 4,194,304 字节，当前正式应用剩余 2,154,416 字节）。NVS 在 `0x9000`（80 KiB），`history` 在 `0x820000`（8,064 KiB）。禁止在已部署设备上重置 OTA 选择信息或盲刷整套首装镜像。

## OTA、回滚与主动降级限制

1. 维护前停止监测及实验，执行 `flush`，保存设置、历史和需要的凭据。保留旧应用、bootloader、分区表和受保护的原板 Flash 备份。
2. 仅上传 `rf_probe.bin`。在“固件升级”选文件或运行 `python tools/probe.py COM6 --install build-p5release/rf_probe.bin`，随后执行 `python tools/probe.py COM6 reboot`。
3. 等待设备完成首次校验（`otaState` 从 1 变为 2）。首次验证期间禁止主动配置写入和实验启动；验证失败时由支持回滚的 bootloader 自动回滚至原有效槽。
4. **主动降级限制（与自动回滚区分）**：PR4 将 `beacon_test.enabled` 视为保留字段，PR5 保存为 1 后即使仍为 v9，PR4 也会拒绝加载。主动降回 PR4 前，必须在 PR5 中停止实验、将 `beacon_test.enabled` 与 `auto_start` 设为 0、退出 `BEACON_AUTO`、保存并核对，同时另行导出 `lab1` 列表。主动降回 `0.5.0-rc1` 前还需移除 5 GHz 信道项。PR3 无法直接使用 v9。

## 当前限制

- 2.4 GHz（信道 6）已完成独立 ESP32-S3 空口接收验证；5 GHz（信道 36、40、44、48）已完成 ESP32-C5 实机驱动准入验证，因缺少独立 5 GHz 监听接收设备，独立 5 GHz 空口验证仍为 **BLOCKED**。
- 运行仅限无冲突空闲边界，支持单槽或**同信道多 Profile 轮发**（最多 32 个槽位，单射频不支持跨信道并发发射）。无线管理与实验互斥，USB 保留。
- 配置包恢复逐对象提交，不提供跨 NVS 键全局原子性；遇错会报告已提交/剩余项与回读修订号。真实外部网络归档、物理掉电、802.15.4 外部信号源等未覆盖项详见 [PR5_VALIDATION.md](PR5_VALIDATION.md)。
