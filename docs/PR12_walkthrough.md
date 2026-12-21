# 国家码统计与长期历史国家码筛选 — 实现与完整测试总结

## 完成的修改

### 1. 固件端 C 层（历史聚合国家码筛选与保留修复）
- [history_summary.h](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/history_summary.h)：在 `summary_options_t` 中新增 `char country[5]` 字段。
- [summary_rpc.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/summary_rpc.c)：`history.summary` 启动参数新增可选 `country` 字段（支持留空、`NONE` 或 2 位字母数字 + 可选 `I`/`O`/`X` 环境标识），规范化为大写并在非法格式时返回 `ESP_ERR_INVALID_ARG`。
- [streams.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/streams.c)：在真机测试发现遗漏后，将 `country` 加入 `history.summary` 允许参数白名单。
- [history_summary.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/history_summary.c)：
  - 新增 `country_match()` 辅助函数，在 `summary_add()` 中支持端侧预过滤。
  - 修复同一 AP 多条记录合并时无 Country IE 帧清空已识别 `g->country` 的问题，仅在帧携带有效国家码时更新并保留 `I`/`O`/`X` 环境标识。

### 2. Web 管理界面（`components/probe/index.html`）
- **新增第 5 个标签页「国家码统计」（`wTab:4`）**：
  - 支持 **当前频段（2.4G/5G）** 与 **全频段（2.4+5G）** 切换，支持按 AP 数 / 平均信号 / 最强信号 / 样本数 / 覆盖信道数排序。
  - **KPI 概览卡片**：观测 AP 与样本总数、Country IE 携带率、独立国家码数与主导国家码、本机监管区域一致 vs 异区对照、室内/室外标识、DFS / 2.4G 12–14 信道概况与冲突 BSSID 数。
  - **双 SVG 可视化图表**：水平堆叠条形图 + RSSI 分布箱线图（Min–Max 须线、P25–P75 箱体、中位数竖线、均值圆点）。
  - **国家码 ↔ 信道双向分布视图**：支持切换 **「按国家码看信道」** 与 **「按信道看国家码」**（带堆叠占比条、DFS 标记与平均 RSSI），点击胶囊按「国家码 + 信道」联合钻取下方 AP 卡片列表。
  - **全维度统计明细表**、**多国家码冲突 BSSID 提示** 与 **CSV / JSON 导出**。
- **长期历史国家码筛选**：
  - `summaryPanel()` 新增「国家码 · 留空不限」输入框（附 `<datalist>` 提示 `NONE` 及已观测国家码），支持前端即时过滤与设备端 `history.summary` 预过滤。
  - 启用国家码筛选时自动暂停信道评级中的空闲信道推荐。

### 3. 自动化测试
- [pr11_host.c](file:///d:/Projects/ESP32-C5-RF-Probe/tests/pr11_host.c)：新增纯 `assert()` 单测，验证国家码保留与 `CN` / `CNI` / `NONE` / 非 AP 过滤。
- [pr11_web.py](file:///d:/Projects/ESP32-C5-RF-Probe/tests/pr11_web.py)：硬件路径循环更新为 `range(5)`；离线路径新增国家码统计、双向分布、联合钻取、历史筛选与 390px 移动端无横向溢出校验。

## 完整验证结果

| 测试项 | 环境 | 命令 / 说明 | 结果 |
| --- | --- | --- | --- |
| 主机端 C 单测 (`pr11_host.c`) | MSVC `cl.exe` | 654 条混合记录 + 国家码保留/筛选断言 | **PASS**（SHA256 `03a09071fa76947f2829ce5b77cfdd001c400bd7f15ff41385b06cd107d87ddd`） |
| 历史存储全量单测 | MSVC `cl.exe` | `python tests/check_history.py` | **PASS**（退出码 `0`） |
| 离线 Web UI 回归 | Playwright (Edge) | `python tests/pr11_web.py` | **PASS**（退出码 `0`，无页面报错，移动端无溢出） |
| ESP32-C5 固件编译 | ESP-IDF v5.5.4 | `idf.py build`（含 `streams.c` 修复后增量重编） | **PASS**（`rf_probe.bin` `0x218a00` bytes，最小分区剩余 `48%`） |
| 真机刷写 | `COM6` (ESP32-C5HR8 v1.2, 8MB PSRAM, 16MB Flash) | `idf.py -p COM6 flash` | **PASS**（校验通过，已重启） |
| 真机 `history.summary` 国家码 RPC | `COM6` USB | `''` / `'NONE'` / `'CN'` / `'CNI'` / `'!!!'` | **PASS**：`''`→`79` 组（skip `0`, `108ms`）、`'NONE'`→`5` 组（skip `77`, `57ms`）、`'CN'`→`55` 组（skip `48`, `69ms`）、`'CNI'`→`0` 组（skip `106`, `29ms`）、`'!!!'`→`258 (ESP_ERR_INVALID_ARG)` |
| 真机 Web UI 回归 | `COM6` + Playwright (Edge) | `python tests/pr11_web.py COM6` | **PASS**（退出码 `0`，`{"groups":36,"device":168,"elapsed":842,"render":2}`，全部 5 个标签页 + 桌面与 390px 移动端通过） |

## 关键修复记录
- 首次真机 RPC 验证时发现 `history.summary` 携带 `country` 参数返回 `ESP_ERR_INVALID_ARG`，定位为 [streams.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/streams.c#L409-L410) 白名单缺少 `country`；补齐并重编刷写后全部通过。

## PR12 复审修复与验证

### 第四轮交互与统计复测

- 联合钻取直接读取动作中的国家码和信道。历史 AP 保留最近一次有效的负载和终端数，零值可覆盖旧值。明细表增加 UNII 分布和终端总数，钻取卡片标注频段和冲突码，国家码筛选期间明确提示暂停全网推荐。
- 离线 Playwright 实际点击两个分布方向的 CN / 52，均只显示 1 个 AP。验证缺测保留、零值更新、推荐提示、冲突卡片及统计明细。
- 新页面通过 COM6 USB 桥接板上既有固件，两次回归通过。第二次 63 条输入去重为 41 条，按国家码点击 CN / 11 得到 8 个 AP，按信道点击 CN / 1 得到 2 个 AP，均与 JSON 导出一致。历史能量分析返回 52 组。
- ESP-IDF 增量构建通过，镜像 0x218960 字节。本轮未刷写，未验证板载 HTTP 页面。缺测和零值序列用离线测试数据验证。

### 第三轮统计修复与 COM6 实测

- 仅保留 AP 记录、设备表 AP 和 Beacon / Probe Response，排除全零及广播地址。历史快照、无效或缺失 RSSI 不参与计数，实测值为 0 dBm 时仍保留。
- 同一桶既有有效国家码又有缺码记录时，RPC 返回 mixedMissing=1。即时筛选 NONE 或匹配的有效码时排除该桶并提示重新查询。旧固件没有此字段。
- 离线 Playwright、WSL 主机聚合测试和 ESP-IDF 构建通过。COM6 停采并刷新至 pending=0 后经 USB OTA 安装 0x218300 字节镜像。重启后运行 ota_1，自动恢复 mask=7、recording=1，历史代号不变，已用字节从 1099020 增至 1131320，historyError=0。
- 新固件 USB 桥接 Web 测试通过，覆盖取消、筛选、48 组能量数据及桌面和移动布局。全程桶含信号组分别为不限 112、NONE 14、CN 83。现场未出现有效码与缺码混合桶，标记逻辑和页面处理分别由主机测试与离线浏览器测试覆盖。

### 修复版 COM6 刷写与回归

- 停止采集并确认待写数据清零后，用 ESP-IDF app-flash 写入 ota_0（0x20000，2196480 字节），哈希校验通过。重启后 USB 首次查询超时，重连成功。自动恢复 mask=7、recording=1，历史代号不变，最新 ID 从刷写前 12699 增至 13043，历史与写入错误均为 0。
- 新固件通过 USB 桥接 Web 测试。第二轮 121 条输入含 82 条事件，独立核算 56 条不同观测，去重 65 条。取消、44 组能量数据、五个标签及移动布局通过。
- 全程桶 RPC 按含信号组统计，不限 97、cn 74、CNI 2、NONE 12、USX 0。非法参数 !!! 返回 258。现场未观测到多码桶或 USX 正样本，桶内冲突及截断仍以主机和离线 Web 测试为依据。

### 第二轮统计修复

- 实时窗口和原始历史按启动 ID、BSSID、单调时间戳去重。缺少时间戳时保留记录。离线回归验证快照和两类事件重复时，两个独立样本均值为 -60 dBm。
- 国家码提示纳入桶内其他代码。即时筛选排除无法拆分的混合桶及截断桶并提示重新分析。仅含 CN 与 CNI 的完整桶允许按 CN 合并。旧固件无法识别未返回的桶内冲突。
- 新页面通过 COM6 桥接运行中的原固件，96 条记录去重为 53 条，独立计数一致。USB 分析取消、36 组能量数据、桌面与移动布局通过。端侧 CN 与 NONE 查询分别有 61 和 11 个含信号的匹配组，另有 10 和 2 个纯快照组，无信号组不计入 AP 统计。
- 离线 Web、WSL 聚合测试和 ESP-IDF 增量构建通过（0x2180c0 字节）。设备持续记录，未刷写。混合桶新字段仅做软件验证。

### 第一轮修复

- 国家码输入后恢复焦点及选区，Playwright 逐键输入 CNI、NONE、USX 和清空均通过。
- OWE 优先于通用 RSN 分类。实时、原始历史 JSON 和聚合共用国家码规范化函数，保留 I/O/X。
- 每个 AP 聚合桶保留最新有效码和前四种不同的有效码。多码时 RPC 返回逗号分隔的 countries，超限时 codesTruncated 为 1，界面标记部分列表。即使发生截断仍能检出冲突。旧固件只返回最新码，无法恢复桶内冲突。
- 本轮通过 ESP-IDF v5.5.4 增量构建（0x217aa0 字节）、WSL check_pr11.py、MSVC check_history.py 和离线 pr11_web.py。COM6 使用板上原固件与新版本地页面联调通过（36 组）。上文刷写结果仅对应初版，本轮未刷写，新固件的多码 RPC 与真实 X 环境帧仍待上板验证。
