# Wi-Fi 频谱与空闲信道分析 — 新增「国家码统计」功能实现计划

## 目标描述

在 Web 管理界面的 **「Wi-Fi 频谱与空闲信道分析」** 模块中，与现有的 **接入点 / 信道评级 / 信道图 / 时间图** 并列，新增第 5 个标签页 **「国家码统计」**（`wTab:4`）。

该标签页完全基于设备实时观测窗口（`liveDevices` + `events`）或长期历史缓存（端侧聚合 `spectrum` / 原始记录 `longRows`）中的**真实观测数据**，对周边 Wi-Fi 接入点广播的 IEEE 802.11 Country IE（Tag 7）进行全面统计与可视化分析，同时支持与设备自身当前监管区域（`effectiveCountry` / `driverCountry`）进行对比。

---

## 用户评审要点

> [!IMPORTANT]
> **统计口径与数据真实性**
> 1. 所有指标严格由真实采集的 AP 数据计算得出，不生成模拟数据；未携带 Country IE 的 AP 会单独归入 **`未携带`** 分组，便于查看 Country IE 覆盖率。
> 2. 支持在「国家码统计」内部一键切换 **当前频段（跟随顶部 2.4 GHz / 5 GHz）** 与 **全频段（2.4 + 5 GHz 合并对比）**，以便同时分析单一频段细节和跨频段分布。
> 3. **后端一处数据保留小修复**：当前 `components/probe/history_summary.c` 在聚合同一 AP 的多条历史记录时，若后续帧未携带 Country IE，会将已解析的 `g->country` 清空；本计划顺带修复此问题（仅在帧包含有效国家码时更新 `g->country`），同时前端 `summarizedWifi()` 也做同样保护。

---

## 拟定变更

### 1. 历史聚合数据完整性修复与端侧国家码筛选（固件 C 层）

#### [MODIFY] [history_summary.h](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/history_summary.h)
- 在 `summary_options_t` 中新增 `char country[5];`（空串表示不限，`"NONE"` 表示仅筛选未携带 Country IE 的 AP，2 字符如 `"CN"` 匹配前两字节，3 字符如 `"CNI"`/`"CNO"` 精确匹配含环境标识）。

#### [MODIFY] [summary_rpc.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/summary_rpc.c)
- 在 `start()` 中解析可选字符串参数 `country`（支持 `""`、`"NONE"`、或 2–3 位字母数字，自动规范化为大写），校验非法格式并返回 `ESP_ERR_INVALID_ARG`。
- `o.country` 纳入缓存命中比较（`memcmp(&o, &job.table->options, sizeof o)` 自动生效）。

#### [MODIFY] [history_summary.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/history_summary.c)
- **端侧国家码过滤**：在 `summary_add()` 中，若 `o->country[0]` 非空：
  - 对 `OBS_AP` / `OBS_WIFI` 记录，校验 `w->country` 是否匹配 `o->country`（`"NONE"` 匹配无有效国家码；2 字符匹配前两字节不区分大小写；3 字符同时匹配第 3 字节），不匹配则直接跳过，避免无用分组占用 1024 槽位上限。
  - 对非 Wi-Fi 设备记录（如 BLE/15.4）在指定国家码筛选时跳过。
- **保留已识别的 Country IE**：合并同一 AP 记录时，仅当 `w->country[0..1]` 为合法字母/数字时才更新 `g->country`，避免无 Country IE 的后续帧将已识别的国家码清空：
```c
unsigned char c0 = w->country[0], c1 = w->country[1], c2 = w->country[2];
if (isalnum(c0) && isalnum(c1)) {
    g->country[0] = (char)c0;
    g->country[1] = (char)c1;
    g->country[2] = (c2 == 'I' || c2 == 'O' || c2 == 'X') ? (char)c2 : 0;
    g->country[3] = 0;
}
```

---

### 2. Web 管理界面「国家码统计」标签页

#### [MODIFY] [index.html](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/index.html)

##### 2.1 状态变量、长期历史国家码筛选与数据聚合增强
1. **新增视图状态变量**（约 L964 附近）：
   - `wifiCountryScope = "band"`（`"band"` 当前频段 / `"all"` 全频段 2.4+5 GHz）
   - `wifiCountrySort = "aps"`（`"aps"` AP 数 / `"avgRssi"` 平均信号 / `"maxRssi"` 最强信号 / `"samples"` 样本数 / `"channels"` 覆盖信道数）
   - `wifiCountryFilter = ""`（点击国家码钻取筛选，如 `"CN"` 或 `"__NONE__"` 表示未携带，空字符串表示全部）
   - `wifiCountryDistMode = "byCountry"`（`"byCountry"` 按国家码查看信道分布 / `"byChannel"` 按信道查看国家码分布）
   - `wifiCountryChFilter = 0`（点击信道分布中的信道进行联合钻取筛选）
2. **长期历史国家码筛选**（`analysis.country`）：
   - 在 `analysis` 对象中新增 `country: ""`，在 `summaryPanel()` 中新增「国家码 · 留空不限」输入框（附带 `<datalist>` 自动提示：`NONE` 未携带 + 当前已观测到的国家码）。
   - 修改 `analysis.country` 时立即触发 `refreshAnalysis()`，对已加载的 `spectrum` 与 `longRows` 在前端即时过滤（同步作用于接入点、信道图、时间图、国家码统计及分桶明细）。
   - 点击「分析 / 重试」调用 `history.summary` 时，将 `country` 一并传给设备端执行端侧预过滤（并自动将空字符串省略、规范化大写）；当设置 `country` 筛选时，信道评级自动标注并暂停“全网空闲信道推荐”以免产生误导。
3. **扩展 `summarizedWifi(bandOverride)` 与 `wifiAnalyze(bandOverride)`**：
   - 支持传入可选 `bandOverride`（`0` = 全频段，`24` / `5` = 指定频段；默认沿用 `wifiBand`），原有 4 个标签页行为保持 100% 不变。
   - 在每个 AP 对象上补充：
     - `band`: `ch <= 14 ? 24 : 5`
     - `country`: 保留非空值（`r.country || a.country || ""`），避免后续空帧覆盖
     - `countries`: `Set` 记录同一 BSSID 观测到的所有不同国家码字符串（用于检测**国家码变化/冲突 AP**）

##### 2.2 国家码解析与统计引擎 `computeCountryStats(apList)`
对输入的去重 AP 列表按 **2 字母 ISO 国家码**（大小写规范化为大写；空值归为 `__NONE__` 即「未携带」）进行分组统计，同时解析第 3 字节环境标识，输出以下全面维度：

| 维度类别 | 具体统计指标 |
| --- | --- |
| **全局概览 KPI** | 去重 AP 总数与总观测样本数、Country IE 携带率（已携带数 / 未携带数 / 百分比）、独立国家码种类数、主导国家码及占比、与本机监管区域（`effectiveCountry` / `driverCountry`）**一致 vs 异区** AP 数、环境标识分布（通用 / 仅室内 `I` / 仅室外 `O` / 非国家 `X`）、多国家码冲突/跳变 BSSID 数 |
| **数量与频段分布** | AP 数量（去重 BSSID）、占比（%）、2.4 GHz AP 数、5 GHz AP 数、观测样本总数 |
| **SSID 特征** | 独立非隐藏 SSID 数、隐藏 SSID AP 数、平均每 SSID 对应 BSSID 数（多 AP / Mesh 密度参考） |
| **信号强度统计 (dBm)** | 平均 RSSI、中位数 RSSI、P25 / P75 四分位、最强（Max）、最弱（Min）、信号强弱分层计数（强 `≥ -60` / 中 `-60 ~ -75` / 弱 `< -75` dBm） |
| **信道与合规特征** | 覆盖信道集合及数量、最密集主信道（Top 信道及 AP 数）、5 GHz DFS 信道（52–144）AP 数、2.4 GHz 边缘信道（12–14）AP 数、各 5 GHz 子频段（UNII-1 / UNII-2 / UNII-2e / UNII-3）分布 |
| **双向信道分布（国家码 ↔ 信道）** | **按国家码维度**：每个国家码在各信道上的 AP 数、占比与平均 RSSI；**按信道维度**：每个已观测信道上各国家码的 AP 数、占比、平均 RSSI 与堆叠比例条，支持点击联合钻取 |
| **带宽与协议代际** | 信道带宽分布（`20 / 40 / 80 / 160 MHz`）、Wi-Fi 代际分布（`Wi-Fi 6 / 5 / 4 / 早期`） |
| **安全与负载** | 加密方式分布（`WPA3 / WPA2 / WPA / OWE / WEP / OPEN`）、平均 BSS Load（%）、已上报终端总数与平均终端数（仅统计携带 BSS Load IE 的 AP，无数据时显示 `—`） |
| **国家/地区名称注释** | 内置精简常用 ISO 3166-1 alpha-2 中文名映射（如 `CN` 中国大陆、`US` 美国、`JP` 日本、`TW` 中国台湾、`HK` 中国香港、`DE` 德国、`GB` 英国、`KR` 韩国、`SG` 新加坡、`AU` 澳大利亚、`FR` 法国、`CA` 加拿大、`EU` 欧盟、`00` 全球默认等），未收录则直接显示代码 |

##### 2.3 UI 布局与可视化组件 `renderCountryStats(data)`
在 `wifiAnalyzerView()` 中：
- 顶部标签组改为 `["接入点", "信道评级", "信道图", "时间图", "国家码统计"]`，`wifiTab === 4` 时渲染 `renderCountryStats(data)`。
- 复用现有样式体系（`.wBar`、`.wSeg`、`.grid`、`.card`、`.svgBox`、`.pill`、`.apGrid` / `.apCard`、`.scroll`），仅补充极少量紧凑样式用于条形图/摘要卡片适配（确保 390px 移动端无横向溢出）。

页面结构自上而下分为 5 个清晰层次：
1. **统计控制条**：
   - 范围切换：`当前频段 (2.4/5 GHz)` / `全频段 (2.4+5 GHz)`
   - 排序方式：`按 AP 数` / `按平均信号` / `按最强信号` / `按样本数` / `按覆盖信道`
   - 导出按钮：`导出统计 CSV`、`导出统计 JSON`
2. **核心指标卡片区（KPI Cards）**：
   - 已观测 AP 与 Country IE 携带率
   - 独立国家码数量与主导国家码
   - 本机监管区域对照（一致 vs 异区数量；如有异区或 BSSID 国家码冲突则给出高亮提示）
   - 室内/室外环境标识与 DFS / 12–14 信道概况
3. **双 SVG 可视化图表区 + 双向信道分布模块**：
   - **图 1：国家码 AP 数量与构成分布（水平堆叠条形图 SVG）**
     - 全频段模式：按 `2.4 GHz` vs `5 GHz` 双色堆叠；
     - 当前频段模式：按信号强弱分层（强 / 中 / 弱）三色堆叠；
     - 右侧标注具体 AP 数与占比百分比。
   - **图 2：各国家码信号强度分布对比（RSSI 区间与箱线图 SVG）**
     - 横轴 `-100 dBm` 至 `-20 dBm`，为每个国家码绘制 `[minRssi, maxRssi]` 须线、`[P25, P75]` 四分位箱体、均值点与中位数竖线，悬停显示完整数值。
   - **模块 3：国家码 ↔ 信道双向分布视图**（支持一键切换 **「按国家码看信道」** / **「按信道看国家码」**）：
     - **按国家码看信道**：列出每个国家码在各主信道上的 AP 数量、占比及平均 RSSI，可视化热力胶囊分布，点击可按「国家码 + 信道」联合钻取。
     - **按信道看国家码**：列出每个已观测信道（附频点 MHz 与 DFS 标记）上各国家码的堆叠占比条、AP 数与平均 RSSI，一眼定位国家码混杂信道或异区信号最强信道。
4. **全维度国家码统计明细表**：
   - 展示上述全部维度（支持点击国家码 pill 直接钻取该国家码下的 AP 列表）；
   - 包含 `未携带` 行及环境标识 (`I` / `O` / `X`) 徽章、本机一致/异区徽章。
5. **交互式 AP 钻取区**：
   - 当用户点击任意国家码（或在快捷筛选条中选择国家码）时，下方展开该国家码对应的 AP 卡片列表（复用 `renderWifiApCards` 的卡片格式，额外标注频段与冲突国家码历史），并支持一键清除筛选。
   - 若存在**同一 BSSID 广播多个不同国家码**的异常 AP，单独列出提示折叠区（`<details>`），方便排查国家码跳变或 Country IE Beacon 测试效果。

##### 2.4 事件处理（约 L3843 附近）
新增对应 `data-act` 事件分支：
- `wCcScope:<band|all>`：切换当前频段 / 全频段并局部刷新 `wifiAnalyzer`
- `wCcSort:<key>`：切换排序字段并局部刷新
- `wCcFilter:<code>`：切换/取消国家码钻取筛选并局部刷新
- `wCcExport:<csv|json>`：调用现有 `saveFile()` 导出当前统计结果

---

### 3. 自动化回归测试扩展

#### [MODIFY] [pr11_web.py](file:///d:/Projects/ESP32-C5-RF-Probe/tests/pr11_web.py)

1. 硬件联调路径：`for i in range(4):` 改为 `for i in range(5):`，覆盖新标签页 `wTab:4` 的渲染与移动端宽度校验（`scrollWidth <= innerWidth`）。
2. 离线无硬件 Playwright 回归路径：新增国家码统计专项断言，构造覆盖以下场景的测试数据：
   - 多个国家码（`CN`、`CNI`、`CNO`、`US`、`JP`）与空国家码（未携带）
   - 2.4 GHz + 5 GHz 混合数据，验证 `band` 模式与 `all` 模式计数及堆叠图输出
   - 同一 BSSID 出现不同国家码（验证冲突检测）
   - RSSI 均值 / 中位数 / Min / Max / 信号分层、DFS 信道、带宽、Wi-Fi 代际、加密方式、BSS Load 统计准确性
   - 排序切换、钻取筛选、`wTab:4` 点击及 390px 移动端无横向溢出检查

---

## 验证计划

### 自动化测试
1. **离线 Web UI 回归测试**（通过 Playwright + `tools/local_ui.py`）：
   ```powershell
   python tests/pr11_web.py
   ```
   验证既有频谱评分/历史聚合逻辑无回归，且新增「国家码统计」标签页所有计算、交互、图表及移动端布局全部通过。
2. **固件构建与主机端单元测试**（针对 `history_summary.c` 的修改）：
   - 运行现有的历史聚合主机测试（检查 `tests/check_history.py` 或 `tests/pr11_host.c`）以及 ESP-IDF 目标固件编译，确认 `history_summary.c` 与嵌入的 `index.html` 均零警告编译通过。

### 手动验证（真实硬件 / 浏览器）
1. 刷写固件或通过 `tools/local_ui.py` 连接设备，进入 **Wi-Fi → Wi-Fi 频谱与空闲信道分析**。
2. 分别在 **实时窗口** 和 **长期历史** 模式下切换到 **「国家码统计」** 标签页：
   - 核对各国家码 AP 数、占比与「接入点」标签页一致；
   - 切换 **2.4 GHz / 5 GHz** 与 **当前频段 / 全频段**，核对图表与明细表实时更新；
   - 点击某一国家码验证下方 AP 钻取列表筛选正确；
   - 测试 **导出 CSV / JSON** 文件内容完整、无乱码；
   - 若启动了 Beacon 测试（携带自定义 Country IE），确认能在国家码统计中直观看到该测试国家码与本机区域的异区提示。
