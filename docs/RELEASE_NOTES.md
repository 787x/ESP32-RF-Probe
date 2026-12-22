# 0.5.0 正式版发布说明

ESP32-C5 RF Probe `v0.5.0` 是首个正式版发布，汇总了 PR1–PR14 的全部功能与验证基线。目标硬件为 ESP32-C5（16 MiB Flash、8 MiB PSRAM），使用 ESP-IDF v5.5.4，配置 Schema 为 v11，支持 HR3/HM3 与 HR4 多记录块存储，保持现有 16 MiB 分区布局（含双 4 MiB OTA 槽与回滚支持）。

## 主要特性（PR1–PR14）

- **双频无线监测与分时调度**：支持 Wi-Fi 2.4 GHz / 5 GHz 监听、BLE 广播扫描、IEEE 802.15.4 能量检测/帧监测及 CSI 采集（`CONFIG_ESP_WIFI_CSI_ENABLED=y`），由统一 `RadioArbiter` 协调射频资源，出厂默认 `NETWORK_STANDBY`（待命不自动扫描）。
- **开箱即用 SoftAP 与工作模式切换**：默认启用 `CONFIG_PROBE_QUICKSTART_AP=y`，烧录后自动开启热点 `RF-Probe`（密码 `rfprobe123`、`US`、`CST-8`），访问 `http://192.168.4.1` 免密直连管理；支持「热点交互」「静默采集 · USB 取数」「静默采集 · 定时开窗」一键切换。
- **Wi-Fi 四视图频谱分析与国家码统计（PR8 / PR12）**：内置零外部 CDN 的 Web UI，提供接入点、信道评级、信道图、时间图及「国家码统计」5 个视图；支持 20/40/80/160 MHz 空闲信道评分与国家码冲突检测，以及长期历史 `country` 筛选（`history.summary` 端侧预过滤与前端即时过滤）。
- **自适应历史压缩（PR9）**：引入无损紧凑字段编码（CFE v2）与 LZ4 / ESP32-C5 ROM Raw DEFLATE 双后端，提供 `OFF / LEGACY / FAST / BALANCED / MAX` 五档自适应压缩与压力自动降级，支持热切换并兼容导出。
- **HR4 多记录块存储与 Schema v11（PR10）**：支持 `storage.block_bytes` 热切换（默认 0 沿用 HR3，`LONG_TERM` / `STATS_ONLY` / `STORAGE_BALANCED` 预设启用 HR4），同类型连续记录共享元数据并按块压缩，支持位图逻辑删除、HM3 v2 事务稀疏迁移与 OTA 待确认期自动回退兼容写入。
- **端侧历史聚合与长期频谱分析（PR11）**：新增 `history.summary` 异步聚合任务，支持按启动（boot）或 UTC 跨天分析、自动时间桶防溢出、回收页并发快照保护、多协议热力图与高容量重挂载/随机读性能优化。
- **32 槽位 Beacon 实验与独立国家码（PR5 / PR13）**：支持同信道多 Profile 轮发（最多 32 槽位，PSRAM 快照，唯一派生 BSSID）、批量添加 SSID（循环分配国家码、UTF-8 安全截断）、32 槽位可视化列表与行内编辑，以及独立于本机监管区域的 Country IE 测试帧配置。
- **一键 USB 安装向导与合并固件（PR14）**：提供免 Python 的桌面工具 `RF-Probe-Flasher.exe` 与合并镜像 `rf-probe-c5-0.5.0-merged.bin`，支持芯片/镜像完整性校验、自动跳过 NVS 写入、5 选项卡初始化配置、模板导入导出、自动校时与 USB 串口重枚举跟踪。
- **OTA 升级与故障回滚**：支持通过 USB / Web / RPC 仅上传 `rf_probe.bin` 进行双槽 OTA 升级，启用 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`，首次启动校验失败时自动回滚至原有效槽。

## 发布产物与校验值

| 文件 | 字节 | SHA-256 |
|---|---:|---|
| `rf-probe-c5-0.5.0.zip`（完整发布包，含分片镜像与校验文件） | 1325786 | `5331455f55f4d7ba344feaa59ecec76f5ba9800665b50a2a0f18dff3a42aa523` |
| `rf-probe-c5-0.5.0-merged.bin`（单文件合并固件，`0x0` 烧录） | 2386144 | `51ed567dc9a01791d02c513749c4e6a11c1b7af5333fa1e28e40dc65cace0f9b` |
| `rf_probe.bin`（应用固件，OTA 专用，含 CSI） | 2255072 | `9d5849b814323996c45491e193cc78c30093e79f774deb21485e926c75249f2d` |
| `RF-Probe-Flasher.exe`（Windows 一键 USB 安装向导） | 39005388 | `505b5560005be529c372b33984fb036c5731c4fa8511768b5907e58edd5889f6` |

`rf-probe-c5-0.5.0.zip` 包内核心文件校验值：

| 文件 | 字节 | SHA-256 |
|---|---:|---|
| `bootloader/bootloader.bin` | 22256 | `7a2ab0a76414c3ffab55e90c010b858db2e72edaaad6a9f0c419ff6ed50f0b12` |
| `partition_table/partition-table.bin` | 3072 | `9d6d491bf7843130abba77bdf68596db60f171156a4c7139b6ab0fd847465b54` |
| `ota_data_initial.bin` | 8192 | `7d2c7ac4888bfd75cd5f56e8d61f69595121183afc81556c876732fd3782c62f` |
| `rf_probe.bin` | 2255072 | `9d5849b814323996c45491e193cc78c30093e79f774deb21485e926c75249f2d` |
| `index.html` | 237461 | `b68df312e8c6465a00aedbffaf52c460c44b19f412ec8c8ed370a5b823d30836` |

## 首次安装

### 方式一：图形化一键安装（推荐）

下载 `RF-Probe-Flasher.exe` 与 `rf-probe-c5-0.5.0-merged.bin`（或 `rf-probe-c5-0.5.0.zip`），连接 ESP32-C5 USB 后运行 `RF-Probe-Flasher.exe`，按向导完成芯片校验、烧录、校时与初始化设置。

### 方式二：命令行 `esptool`

仅用于已核对容量、分区、安全启动与加密状态的空白板。解压 `rf-probe-c5-0.5.0.zip` 后使用 `Get-FileHash` 核对 `SHA256SUMS`，按实际 USB 端口替换 `COM6`：

```powershell
python -m esptool --chip esp32c5 -p COM6 write_flash "@flash_args"
```

分区布局（DIO、80 MHz、16 MB）：`bootloader` 在 `0x2000`，分区表在 `0x8000`，OTA 初始选择信息在 `0x1d000`，`ota_0` 在 `0x20000`，`ota_1` 在 `0x420000`（每槽 4,194,304 字节，当前应用剩余 **1,939,232 字节**）。NVS 在 `0x9000`（80 KiB），`history` 在 `0x820000`（8,064 KiB）。禁止在已部署设备上盲刷整套首装镜像或覆盖 NVS。

## 从源码构建

激活仓库对应的 ESP-IDF v5.5.4 工具环境，在干净的构建目录执行：

```powershell
idf.py -B build-0.5.0-release "-DSDKCONFIG=build-0.5.0-release/sdkconfig" build
python tests/check_layout.py build-0.5.0-release
python tools/package_release.py build-0.5.0-release
```

## OTA、回滚与主动降级限制

1. 维护前停止监测及实验，执行 `flush`，备份设置、历史与需要的凭据。
2. 仅上传 `rf_probe.bin`。在 Web「固件升级」页选文件或执行 `python tools/probe.py COM6 --install rf_probe.bin`，随后执行 `python tools/probe.py COM6 reboot`。
3. 等待设备完成首次校验（`otaState` 从 1 变为 2）。首次验证期间禁止主动配置写入和实验启动；验证失败时由 bootloader 自动回滚至原有效槽。
4. **主动降级限制**：若已启用 HR4（`storage.block_bytes > 0`）或 Schema v11 写入，降级回仅支持 v9 / HR3 的旧版本前请先导出数据并核对兼容性；降回 PR4 前需在 Beacon 实验中停止任务、将 `enabled`/`auto_start` 设为 0、退出 `BEACON_AUTO` 并另行导出 `lab1` 列表。

## 已知限制

- 2.4 GHz（信道 6）已完成独立 ESP32-S3 空口接收验证；5 GHz（信道 36、40、44、48）已完成 ESP32-C5 实机驱动准入验证，因缺少独立 5 GHz 监听接收设备，独立 5 GHz 空口验证仍为 **BLOCKED**。
- 单射频共用资源，Wi-Fi 2.4/5 GHz、BLE 与 802.15.4 不可假设同时满速独立运行；Beacon 实验仅支持单槽或同信道多 Profile 轮发（最多 32 槽位）。
- 本机环境下的 `esptool v4.14.0` 使用 `merge_bin`（下划线）子命令；`tools/package_release.py` 内置调用了 `merge-bin`（连字符，适用于 esptool v5.x）。
