# PR9：高压缩率无损编码与自适应历史压缩

## 1. 概述与设计目标

PR9 在保持现有 `HR3\1` 单条记录帧封装、CRC32、提交/删除标记、4 KiB 扇区事务及 Flash 分区布局不变的前提下，实现了无损紧凑字段编码（CFE v2）、可复用通用压缩后端（LZ4 + ESP32-C5 ROM Raw DEFLATE）以及 5 档自适应压缩策略（`OFF` / `LEGACY` / `FAST` / `BALANCED` / `MAX`）。

所有编码严格无损可逆：不量化、不截断、保留有限值和正负零的原始位表示，非有限值按既有 HR3 语义规范化为缺失值、不混淆有效零值与缺失 sentinel（`rssi=127`、`unique_bssid=0xffffffff`），且不依赖 C 结构体 ABI 或宿主字节序。

## 2. 编码格式与版本兼容规则

### 2.1 HR3 帧头扩展（向后兼容）

沿用 32 字节 `HR3\1` 头部与 8 字节尾部（4 字节 `COMMIT` + 4 字节删除标记），仅扩展 `w[25]`（`codec` 字段）：

| Codec ID | 名称 | 说明 | `w[22..23]` (`raw`) | 载荷格式 |
|---:|---|---|---|---|
| `0` | `HCODEC_RAW` | 既有固定宽度原始体 | 规范化原始字节数 | 原始字节流 |
| `1` | `HCODEC_ZERO_RLE` | 既有 Zero RLE | 规范化原始字节数 | Zero RLE 流 |
| `2` | `HCODEC_CFE` | Compact Field Encoding v2 | 规范化原始字节数 | CFE v2 字节流 |
| `3` | `HCODEC_CFE_LZ4` | CFE v2 + LZ4 块 | 规范化原始字节数 | `uvarint(cfe_len)` + LZ4 block |
| `4` | `HCODEC_CFE_DEFLATE` | CFE v2 + Raw DEFLATE | 规范化原始字节数 | `uvarint(cfe_len)` + RFC 1951 raw deflate |
| `5` | `HCODEC_RAW_DEFLATE` | 原始体 + Raw DEFLATE | 规范化原始字节数 | RFC 1951 raw deflate |
| `>= 6` | 未知 | 严格拒绝 | — | 解码返回 `false` |

### 2.2 CFE v2 核心技术（PR10 可复用）

`h_cfe_encode` / `h_cfe_decode`（`components/probe/history_codec.c`）与 HR3 帧头解耦，可直接复用于 PR10 多记录块编码：

- **通用公共头压缩**：原固定宽度公共头 109–133 B 压缩至约 18–26 B：
  - 位图打包所有标志及非零存在位；
  - `boot_id` 自适应 2-bit 模式（`0` / `< 2^49` uvarint / 固定 8 B，避免随机 64 位整数膨胀为 10 B uvarint）；
  - `first_window - window_id`、`first_sequence - sequence` 差分；`windows` 三态（0 / 1 / uvarint）；`schema` 由 `type` 确定不占空间。
- **OBS_STATS / OBS_CHANNEL 稀疏数组与直方图**：
  - 将 `OBS_CHANNEL` 的 5 个数组（`types[8]`, `subtypes[3][16]`, `histogram[16]`, `phy[16]`, `rates[32]`，共 120 个 `uint32_t` = 480 B）合并为单稀疏流；
  - 对 `wifi_channel[178]`（712 B）与 `channel.flat[120]` 使用 **1 字节紧凑稀疏项**：当索引增量 `< 8` 且值 `1..16` 时，单字节 `[0][delta:3][val-1:4]` 编码索引与值；否则转义为 `[1][delta:7] + uvarint(val-1)` 或 `0xFF + uvarint(delta) + uvarint(val-1)`。
  - `energy_stats_t` 使用存在位图 + `min` + `(max - min)` + `sum` 相对 `samples * ((min + max) / 2)` 的残差编码（无符号绕回安全）。
  - `OBS_CHANNEL` 5 个浮点指标使用 2-bit 编码：`0=NaN`、`1=+0.0f`（精确 `0x00000000`）、`2=1.0f`（精确 `0x3F800000`）、`3=原始 4B IEEE-754`（包括 `-0.0f`）。
- **OBS_AP / OBS_WIFI**：25 个布尔字段 + 6 个结构去重标志（`src==bssid`、`dst==ff:ff:ff:ff:ff:ff`、`beacon_interval==100`、`pairwise==ciphers[0]`、`group_cipher==pairwise`、`akm==akms[0]`）打包为单个 uvarint；`00-0F-AC-XX` 标准 802.11 套件压缩为 1 字节。
- **OBS_CSI**：I/Q 通道解交错 + 模 256 一阶差分，显著提升平滑 OFDM CSI 子载波数据在第二级 LZ4 / Raw DEFLATE 中的压缩率。
- **OBS_BLE / OBS_154 / OBS_ED / 系统事件**：布尔位打包、`last_us==timestamp_us` 省略、`rssi_sum` 残差、15.4 地址尾零裁剪。

### 2.3 安全边界与外部导出兼容

- 所有解码路径强制校验长度上界（`<= H_MAX - H_HEADER = 2016 B`）、精确消耗输入字节、精确匹配输出长度、校验数组上界及合法枚举范围。
- 外部导出接口（`history_export.c` 的 Binary / CBOR / JSONL / CSV）先解码内部记录，再按兼容 `HR3\1`（`codec <= 1`）重新封装导出，归档客户端无需同步升级。
- 独立 Python 解码工具 `tools/history_decode.py` 已同步支持 `codec 0..5` 的完整无损解码与校验。

## 3. 压缩算法对比与选型依据

使用 `tools/history_bench.py --scale 2 --json docs/evidence/pr9/bench_host.json` 在统一数据集（654 条记录，含全部 12 类合成记录及 6 条来自 `docs/evidence/pr3/` 的真实 ESP32-C5 `OBS_STATS` 样本，原始体总计 322,140 B，`seed=20261218`，`sha256=c68b589008657300`；字典训练使用完全独立的 `seed=99991111` 且不同 `boot_id`/MAC/SSID/BLE 名称）上对比各算法：

### 3.1 总体单条记录基准（按实际字节数加权，相对既有 Zero RLE）

| 方案 | Body (B) | 完整记录 Span (B) | 相对 Legacy Span 节省 | 倍率 | 4 KiB 页数 | 物理占用节省 | 扇区利用率 |
|---|---:|---:|---:|---:|---:|---:|---:|
| RAW | 322140 | 349852 | -133.79% | 0.43x | 114 | -107.27% | 74.9% |
| LEGACY_RLE | 122380 | 149644 | 0.00% | 1.00x | 55 | 0.00% | 66.4% |
| CFE_V2 | 69296 | 96488 | 35.52% | 1.55x | 38 | 30.91% | 62.0% |
| RAW+LZ4 | 142538 | 169636 | -13.36% | 0.88x | 58 | -5.45% | 71.4% |
| CFE+LZ4 | 71423 | 98508 | 34.17% | 1.52x | 39 | 29.09% | 61.7% |
| RAW+DEF_L1 | 121976 | 149088 | 0.37% | 1.00x | 53 | 3.64% | 68.7% |
| CFE+DEF_L1 | 73989 | 101080 | 32.45% | 1.48x | 39 | 29.09% | 63.3% |
| RAW+DEF_L6 | 112467 | 139648 | 6.68% | 1.07x | 52 | 5.45% | 65.6% |
| CFE+DEF_L6 | 71787 | 98844 | 33.95% | 1.51x | 38 | 30.91% | 63.5% |
| CFE+DEF_L9 | 71848 | 98896 | 33.91% | 1.51x | 38 | 30.91% | 63.5% |
| CFE+DEF_DICT | 69089 | 96280 | 35.66% | 1.55x | 37 | 32.73% | 63.5% |
| CFE+ZSTD_L3 | 73897 | 101136 | 32.42% | 1.48x | 40 | 27.27% | 61.7% |
| CFE+ZSTD_L19 | 73856 | 101092 | 32.45% | 1.48x | 40 | 27.27% | 61.7% |
| CFE+ZSTD_DICT | 64774 | 91988 | 38.53% | 1.63x | 37 | 32.73% | 60.7% |
| CFE+LZMA | 70928 | 98104 | 34.44% | 1.52x | 38 | 30.91% | 63.0% |
| ADAPT_FAST | 69262 | 96448 | 35.55% | 1.55x | 38 | 30.91% | 62.0% |
| ADAPT_BAL | 67911 | 95092 | 36.45% | 1.57x | 37 | 32.73% | 62.7% |
| ADAPT_MAX | 67911 | 95092 | 36.45% | 1.57x | 37 | 32.73% | 62.7% |

Python 模型使用 zlib 近似 ROM DEFLATE。扇区模拟按启动、类型、协议、信道和聚合标志分组，包含槽位限制。未模拟回收和时间窗口。预设按类型筛选，生产存储路径另见主机 NOR 回放。

### 3.2 完整记录节省与预设估算

| 类型或预设 | CFE | FAST | BALANCED | MAX | MAX 扇区节省 |
|---|---:|---:|---:|---:|---:|
| WIFI | 39.7% | 39.7% | 39.7% | 39.7% | — |
| AP | 39.5% | 39.5% | 39.5% | 39.5% | — |
| CSI | 9.7% | 10.0% | 19.9% | 19.9% | — |
| BLE | 29.2% | 29.2% | 29.2% | 29.2% | — |
| 154 | 23.4% | 23.4% | 23.4% | 23.4% | — |
| ED | 25.0% | 25.0% | 25.0% | 25.0% | — |
| STATS | 46.4% | 46.4% | 46.4% | 46.4% | — |
| STATE | 28.0% | 28.0% | 28.0% | 28.0% | — |
| CHANNEL | 39.2% | 39.2% | 39.2% | 39.2% | — |
| LOSS | 26.6% | 26.6% | 26.6% | 26.6% | — |
| ARCHIVE | 26.6% | 26.6% | 26.6% | 26.6% | — |
| DIAG | 26.6% | 26.6% | 26.6% | 26.6% | — |
| LONG_TERM | 38.9% | 38.9% | 38.9% | 38.9% | 35.6% |
| STATS_ONLY | 41.5% | 41.5% | 41.5% | 41.5% | 34.4% |
| STORAGE_BALANCED | 38.4% | 38.4% | 38.4% | 38.4% | 34.0% |
| DETAIL | 35.5% | 35.5% | 36.4% | 36.4% | 32.7% |

### 3.3 最终保留与未采用算法

- **生产固件保留**：`RAW` + `Zero RLE` + `CFE v2` + `LZ4 block`（约 130 行 C，无动态分配）+ `Raw DEFLATE`（ESP32-C5 直接调用芯片 ROM 内置 `miniz` `tdefl`/`tinfl`，**0 字节 Flash `.text` 增量**，在 PSRAM 中一次性分配并复用 ~176 KiB 上下文）。
- **未编入生产固件及原因**：
  - **Zstandard**：字典方案增加固件体积和字典兼容维护成本，暂留主机评估。
  - **LZMA**：无压缩率优势（34.5%），且 CPU/内存开销远超 ESP32-C5 单核预算。
  - **Raw DEFLATE 静态字典**：ESP32-C5 ROM `miniz` 不支持预设字典，仅在主机比较。

## 4. 配置、自适应策略、资源降级与 OTA 回滚安全

- **Schema 升级（v9 -> v10）**：
  - `storage.compression` 由布尔扩展为枚举 `0=off | 1=legacy | 2=fast | 3=balanced | 4=max`（新设备默认 `3=balanced`，`LONG_TERM` / `STATS_ONLY` 预设为 `4=max`；旧配置 `storage.compression=1` 迁移后保持 `1=legacy` 兼容）。
  - 新增 v10 字段：`storage.comp_level`（1–9，默认 6）、`storage.comp_algo`（`0=auto | 1=cfe | 2=lz4 | 3=deflate`）、`storage.comp_budget_us`（0–50000 us，默认 0 不限）、`storage.comp_types`（按类型覆盖如 `2:4,6:4,8:3`）。
  - 所有压缩参数支持 **热生效（live）**：`history.c::same_storage` 忽略压缩参数差异，切换压缩模式/等级/算法时不重建缓存、不重置 generation/epoch、不丢失待提交记录、不破坏游标。
- **压力降级**：当 RAM 缓存达到 `high` 水位、PSRAM 低于 `reserve_kib`、或超过 `comp_budget_us` 时，自动跳过 DEFLATE 回退至 `CFE` / `LZ4` 并累加 `comp_pressure_fallbacks`。
- **OTA 回滚安全**：
  - 当新固件处于 `ESP_OTA_IMG_PENDING_VERIFY`（`pending_verification() == true`）时，`history.c` 自动置位 `store->legacy_only = true`，强制所有新写入记录限制为 `codec <= 1`（`RAW` / `Zero RLE`），并在 RPC/Web UI 显示锁定状态；因此未确认前发生 OTA 回滚时，预期旧固件可继续读取兼容记录，仍需端到端回滚测试。
  - 若在固件确认并写入 `codec >= 2` 记录后强行降级到旧固件，旧固件 `history_codec.c` 会拒绝 `w[25] > 1`，`history_store.c` 将分区标为 `H_CORRUPT` + `readonly=true` + `H_INDEX_PARTIAL`，不会自动擦除、格式化或覆盖历史记录。

## 5. 现有存储结构剩余瓶颈与 PR10 块压缩实验

### 5.1 单条记录剩余瓶颈分析

- **HR3 固定封装开销**：每条记录 32 B 头部 + 8 B 尾部 + 0–3 B 对齐 = **40–43 B**。对于 CFE 压缩后仅 20–90 B 的记录（如 `ED` 20 B、`AP` 55 B、`CHANNEL` 120 B），固定封装占总 Span 的 25%–67%，这是 `CHANNEL`（39.4%）和 `STATS_ONLY`（41.6%）难以仅靠单条压缩突破 50% 的主要原因。
- **`SLOTS = 32` 槽位上限**：主机实测 CFE `ED` 记录 Span 仅 72 B，32 条仅占用 `2,304 B / 4,096 B`（扇区利用率 56.3%）即触及 `SLOTS` 上限而被迫换页。

### 5.2 PR10 多记录块压缩实验结果（同数据集 `Stats + Channel + AP + BLE`）

| 逻辑块大小 | 块数 | Legacy Span (B) | PR9 `MAX` Span (B) | Raw 拼接+Deflate | CFE 拼接+Deflate | 共享元+Delta列式+Deflate | 共享元+Delta列式+Zstd |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 512 B | 121 | 114880 | 69628 | 64468 | 44778 | 42679 | 43287 |
| 1024 B | 60 | 114880 | 69628 | 56664 | 38799 | 36118 | 35782 |
| 2048 B | 34 | 114880 | 69628 | 51481 | 35418 | 32550 | 32183 |
| 4096 B | 21 | 114880 | 69628 | 48256 | 33192 | 30274 | 29862 |
| 8192 B | 15 | 114880 | 69628 | 46246 | 31905 | 28891 | 28380 |

块大小按带长度前缀的 CFE 输入分组。共享元数据变化时换块，逐条恢复并比对规范化 RAW。2–4 KiB 共享元数据加差分和 DEFLATE 节省 71.7%–73.6%，未包含生产块索引和事务开销。

## 6. 验证状态与未验证项

### 审查修订后实机验证（2026-12-19，ESP32-C5HR8 v1.2）

在提交 `033a826` 修复基础上，补充了 `tests/pr9_device.c` 的五模式输入 FNV-1a 哈希校验与 `LEGACY` / `MAX` 双组 30 分钟连续压力测试，并将测试主体迁至独立 `16 KiB` 任务 `pr9_test` 中（解决 `main` 默认小栈下运行 `MAX` 确定性基准触发的 `Stack protection fault`），提交为 `6661096`。

- **测试硬件与环境**：ESP32-C5HR8（rev v1.2），240 MHz，16 MiB Flash，8 MiB PSRAM，COM6，MAC `10:bd:a3:ff:fe:f0:0a:38`，ESP-IDF v5.5.4，GCC 14.2.0。
- **主机回归**：`python tests/check_pr9.py`、`python tests/check_history.py`、`python tests/check_layout.py` 全部 PASS。
- **结构化证据**：[soak_comparison_20261219.json](evidence/pr9/soak_comparison_20261219.json)（原始串口日志 `docs/evidence/pr9/device_run_20261219.log` 保留在本地，受 `.gitignore` 忽略不入库）。

#### 五模式同输入确定性基准（120 条，12 类各 10 条，`RAW = 42,458 B`，`hash = 83a35209`）

| 模式 | Encoded (B) | Span (B) | 相对 LEGACY 节省 | 编码 avg (μs) | 编码吞吐 (KiB/s) | 解码 avg (μs) | 解码吞吐 (KiB/s) | 编码分布 (raw,rle,cfe,lz4,c_def,r_def) |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| OFF | 42,458 | 47,488 | — | 49 | 6,989.7 | 84 | 4,090.7 | `120,0,0,0,0,0` |
| LEGACY | 15,757 | 20,704 | 0.00% | 58 | 5,954.7 | 62 | 5,504.2 | `0,120,0,0,0,0` |
| FAST | 9,430 | 14,368 | **30.60%** | 176 | 1,955.5 | 156 | 2,202.0 | `0,0,117,3,0,0` |
| BALANCED | 8,985 | 13,920 | **32.77%** | 530 | 651.4 | 278 | 1,241.9 | `0,0,117,0,3,0` |
| MAX | 8,985 | 13,920 | **32.77%** | 1,264 | 273.2 | 364 | 948.9 | `0,0,117,0,3,0` |

- 五模式输入哈希完全一致（`83a35209`），逐字节无损往返校验通过；`BALANCED` 和 `MAX` 已在 ESP32-C5 ROM miniz 后端上实际选中 `CFE+DEFLATE`（3 次）。
- 热切换验证通过：`PR9 LIVE_SWITCH PASS epoch=16935133867197066979 preserved across modes 0..4`。

#### 双组 30 分钟实机压力测试对照（`quota = 262,144 B`）

同固件、同配额、同调度参数（`stats_s=2, batch_s=1, age_s=10, rollup_s=20, order="12345"`），含真实无线采集、小配额反复回收、Rollup 与并发四格式导出：

| 指标 | LEGACY 30 min | MAX 30 min | 变化 |
|---|---:|---:|---:|
| 有效运行时间 | 1,803.4 s | 1,808.0 s | +0.26% |
| 提交数 / highest ID | 52,857 | 53,074 | +0.41% |
| Rollup 次数 | 3,918 | 3,927 | +0.23% |
| RAW bytes | 40,928,945 B | 41,070,367 B | +0.35% |
| Encoded bytes | 5,740,820 B | 2,932,266 B | **-48.92%** |
| Record span | 7,916,876 B | 5,113,524 B | **-35.41%** |
| Flash 编程量 | 9,807,520 B | 6,886,426 B | **-29.78%** |
| Flash 擦除量 | 36,085,760 B | 34,074,624 B | **-5.57%** |
| 累计编码耗时 | 41.95 s | 96.28 s | +129.5% |
| 累计解码耗时 | 7.20 s | 9.63 s | +33.9% |
| 编码分布 | `0,52857,0,0,0,0` | `0,0,51612,1462,0,0` | — |
| 压力降级 / 编解码错误 | `0 / 0` | `0 / 0` | 一致 |
| 内部堆最低余量 | 70,912 B | 71,584 B | 稳定 |
| PSRAM 最低余量 | 3,800,620 B | 4,778,984 B | 稳定 |
| history 栈最低余量 | 7,076 B | 1,156 B | 均安全 |
| 并发导出字节 | 264,299 B | 280,905 B | +6.28% |
| 重启恢复验证 | PASS (`read=194`, `err=0`) | PASS (`read=196`, `err=0`) | 一致 |

- 两组测试期间均无看门狗、Panic、异常重启、内存泄漏或队列持续积压；完成后已从 `build-pr9-backup/ota0.bin` 恢复原 `ota_0` 镜像并校验哈希。
- **结论要点**：`BALANCED` / `MAX` 压缩率最高；`FAST` 综合吞吐最好（相对 `LEGACY` 节省 30.60%，编码吞吐是 `MAX` 的 7.16×）；`MAX` 压测中单条封装与对齐开销占 `span` 的 42.7%，进一步突破需依赖 PR10 多记录块压缩。

### 审查修订（主机 NOR 回放）

已修复主机移位与时间溢出、CFE 越界数值及长度检查、热更新清除停止状态、队列压力判断和分类型统计展示。板端测试按类型轮换样本，每档重置随机种子并逐字节比对 RAW。修订前的板端 CSI 样本只有随机 IQ，各档输入不同，以下旧数据不能用于模式选型。

主机使用 GCC ASan 和禁止恢复的 UBSan 执行 `python3 tests/check_pr9.py`。在相同 654 条记录上，使用生产存储引擎和主机 DEFLATE 后端，在空白 NOR 模型逐档写入并重新挂载。见 [原始输出](evidence/pr9/review_tests.txt)。

| 模式 | 完整记录 B | 数据扇区 | 编程 B |
|---|---:|---:|---:|
| OFF | 349852 | 114 | 345940 |
| LEGACY | 149644 | 55 | 146180 |
| FAST | 96448 | 38 | 93062 |
| BALANCED | 96128 | 37 | 92754 |
| MAX | 96128 | 37 | 92754 |

MAX 对 LEGACY 完整记录节省 35.76%，扇区节省 32.73%，编程量节省 36.55%。五档均未触发擦除，不能据此推算擦除寿命。主机后端与 Python zlib 和芯片 ROM 不同。额外强制构造 RAW_DEFLATE 记录验证 codec 5。压缩降级总数包含预算、工作区不足和队列或缓存压力。编码时间包括回收重试。

修订后正式固件 2,118,432 B，每槽余量 2,075,872 B。历史测试和 PR9 测试固件仅构建和检查分区，未上板。

### 修订前验证记录（历史数据）

- **主机端 MSVC AddressSanitizer**：
  - `python tests/check_history.py`：全部既有 PR3/PR4 历史存储、NOR 故障注入、Rollup、配额、归档、独立四格式导出测试 PASS；`schema maximum 8072 bytes (< 8192)`。
  - `python tests/check_pr9.py`：12 类 x 3 变体 x 5 模式 x 4 算法无损往返、IEEE-754 `-0.0f`/`+0.0f`/`1.0f`/`NaN` 位精确性、5,000 次 CRC 合法随机模糊测试、未知 codec/截断拒绝、5 模式混合挂载、OTA `legacy_only` 锁定、压力降级、按类型覆盖、`SLOTS=32` 扇区边界、v9->v10 迁移、以及 180 条 C 编码记录的 `tools/history_decode.py` 独立交叉验证（覆盖 codec 0/1/2/3/4）全部 PASS。
  - `python tests/check_parsers.py`、`python tests/check_pr4.py`：PASS。
- **ESP32-C5 目标端编译与分区检查（ESP-IDF v5.5.4，GCC 14.2.0）**：
  - 正式固件 `build-pr9-prod/rf_probe.bin`：**2,120,368 B**（每 OTA 槽剩余 **2,073,936 B / 49.4%**），分区布局 `tests/check_layout.py` PASS；相比既有 `build/rf_probe.bin`（2,074,192 B）增加 46,176 B。
  - 历史测试固件 `build-pr9-history/rf_probe.bin` 与 PR9 实机测试固件 `build-pr9-device/rf_probe.bin`（1,441,952 B / 66% OTA 余量）：编译与分区检查通过。
- **ESP32-C5HR8 v1.2（COM6，240 MHz，16 MiB Flash，8 MiB PSRAM，MAC `10:bd:a3:ff:fe:f0:0a:38`）实机验证 PASS**：
  - **栈溢出发现与修复**：首次在实机运行 `MAX` 模式写入时触发 `history` 写入任务 `Stack protection fault`（原 5,120 B 任务栈 + `h_lz4_compress` 2,048 B 栈上哈希表 + ROM `tdefl` 栈帧）。将 LZ4 栈哈希表缩减至 512 B（`LZ4_HASH_BITS=8`）并将 `history` 任务栈增至 8,192 B 后，全 30 分钟压测期间最小剩余栈稳定在 **1,160 B**，零异常。
  - **确定性板端基准（120 条，12 类各 10 条，原始 44,570 B，PSRAM `comp_ctx=178,736 B`）**：
    - `OFF`：Span 49,600 B，编码均时 91 us（P50 42 / P95 281 / max 830 us，3,965 KiB/s），解码均时 87 us（4,155 KiB/s）。
    - `LEGACY`：Span 22,812 B，编码均时 100 us（P50 53 / P95 280 / max 925 us，3,597 KiB/s），解码均时 75 us（4,821 KiB/s）。
    - `FAST`：Span 17,000 B（相对 Legacy **-25.48%**），编码均时 348 us（P50 235 / P95 824 / max 1,625 us，1,042 KiB/s），解码均时 104 us（3,479 KiB/s）。
    - `BALANCED`：Span 17,000 B，编码均时 832 us（436 KiB/s），解码均时 185 us（1,953 KiB/s）。
    - `MAX`：Span 17,000 B，编码均时 1,660 us（218 KiB/s），解码均时 216 us（1,677 KiB/s）。
    - 板端 `MAX` 模式输出的 `PR9 SAMPLE`（`STATS` 1,441 B → 97 B、`CHANNEL` 865 B → 111 B）经 `tools/history_decode.py` 独立解码交叉验证通过。
  - **热切换与真实无线采集预设**：
    - `PR9 LIVE_SWITCH PASS`：`OFF -> LEGACY -> FAST -> BALANCED -> MAX` 在线切换全程保持 `epoch=7360670794815045883` 不变，无缓存重建或游标失效。
    - `LONG_TERM`（`MAX`，60 s）：296 次提交，`raw=153,660 B -> enc=17,601 B`（8.73x），`span=29,868 B`（均 **100.9 B/条**，相对 PR3 实机 Legacy 156.44 B/条节省 **35.5%**），`written=28,513 B`（475 B/s），`codecs=CFE:238 / CFE+LZ4:58`。
    - `STATS_ONLY`（`MAX`，65 s）：198 次提交，`raw=138,810 B -> enc=11,210 B`（12.38x），`span=19,364 B`（均 **97.8 B/条**，相对 PR3 实机 Legacy 134.86 B/条节省 **27.5%**）。
  - **30 分钟连续 `MAX` 压力测试（1,820.9 s，256 KiB 小配额反复回收 + Rollup + 并发四格式导出，日志摘要见 `docs/evidence/pr9/device_soak_summary.txt`）**：
    - 累计 **54,404 次提交**（含 **3,963 次 Rollup**），`raw=41,761,396 B -> enc=3,064,479 B`（**13.63x** 数据体压缩），`span=5,302,708 B`（均 **97.47 B/条**，相对 PR3 实机 Legacy 157.59 B/条节省 **38.15%**），`written=7,142,063 B`，`erased=35,336,192 B`。
    - 编码分布：`CFE=52,498`、`CFE+LZ4=1,906`；压缩错误 `0`、压力降级 `0`；总编码耗时 88.34 s（均 1.62 ms/条，单核 CPU 占比 < 4.9%），总解码耗时 3.65 s；并发四格式导出 271,780 B。
    - 资源水位全程平稳无泄漏：内部堆最低 **66,832 B**，PSRAM 最低 **3,811,524 B**，`history` 任务最小剩余栈 **1,160 B**。
  - **软件重启与重挂载恢复**：`PR9 REBOOT PASS high=54404 gen=12779123365460965120 read=194 recovery_err=0`，随后 `PR9 ALL PASS`。测试结束后已从 `ota0.bin` 备份恢复 COM6 原应用并校验哈希。

### 尚未执行的项目（NOT RUN）

- **NOT RUN**：真实物理断电（写擦期间拔电）测试与端到端 HTTP/HTTPS OTA 槽切换实机回滚（OTA `pending_verification()` 锁定 `LEGACY` 逻辑已在主机 `tests/pr9_compression_host.c` 单元测试通过）。
