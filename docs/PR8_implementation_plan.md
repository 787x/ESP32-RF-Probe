# ESP32-C5 RF Probe 长期频谱分析与 Web UI 可视化升级计划

## 目标概述

结合本项目的核心定位——**通过长期离线统计数据推测最空闲信道，并直观查看周边路由器 Beacon 广播的 SSID、BSSID、国家码（Country IE）、带宽与加密方式**——本计划将把现有偏底层的调试界面升级为类似 WiFi Analyzer 的 **四视图分析体验（接入点 / 信道评级 / 信道图 / 时间图）**，同时充分发挥 ESP32-C5 **8 MiB Flash 长期离线记录**的优势，弥补手机 App 只能看单次瞬时快照的短板。

同时一并解决当前存在的易用性与展示痛点：
1. **历史数据可读性**：后端 JSON 补全可读字段（SSID、BSSID、国家码、带宽、中心信道、加密、Wi-Fi 代际、BSS Load、BLE 名称、信道空口占用等），前端不再只显示匿名 `a/b/c` 或原始 JSON 字符串。
2. **长期数据驱动四视图**：接入点、信道评级、信道图、时间图均支持在 **「当前实时窗口」** 与 **「长期历史聚合」** 之间切换，真正用数小时/数天的统计数据判断空闲信道。
3. **自动校时与交互精简**：连接网页时自动下发浏览器时间给未校时设备；历史页默认「最新在前」、折叠底层调试筛选；实时页自动加载设备表并翻译底层枚举。

---

## 架构与数据流

固件层的 802.11 解析器（`parse.c`）与二进制存储（`history_codec.c`）**已经完整解析并落盘了** `ssid`、`bssid`、`country[3]`、`primary`、`center0`、`width_mhz`、`ht/vht/he`、`wpa/rsn/sae/owe`、`utilization (BSS Load)`、`stations` 以及 `OBS_CHANNEL` 的 `listen_us / frames / airtime_fraction / unique_bssid`。目前缺少的只是“导出层展开”和“前端可视化”。

```mermaid
flowchart LR
    A["802.11 / BLE / 15.4 射频采集"] --> B["pipeline.c\n实时快照 + 30s 窗口结算"]
    B --> C["PSRAM 缓存 + 8 MiB Flash\n(.hr3 完整二进制记录)"]
    B --> D["streams.c / rpc.c\ntable + live + channels"]
    C --> E["history_export.c\nJSONL 展开可读摘要字段"]
    D --> F["Web UI (index.html, 零外部 CDN)"]
    E --> F
    F --> G1["接入点视图\nSSID / 国家码 / 带宽 / 加密 / 长期统计"]
    F --> G2["信道评级\n20/40/80/160 MHz 空闲推荐 + 长期繁忙度"]
    F --> G3["信道图 (SVG)\n2.4G / 5G 频宽重叠谱图"]
    F --> G4["时间图 (SVG)\nAP RSSI / 信道帧数与空口率长期趋势"]
```

---

## 已确认设计决策

> [!NOTE]
> **1. 长期历史聚合方式（已确认）**
> 第一阶段复用现有 `history` RPC：前端在「历史与分析」与四视图中提供 **一键加载最近 200 / 500 / 1000 条（仅筛选 `OBS_AP + OBS_CHANNEL`）** 的快捷入口，边拉取边实时更新图表且支持随时暂停，零存储格式变更。  
> 面向数万条跨天历史秒级聚合的**固件端历史汇总接口（如 `history.summary`）**将作为下一阶段改进方向记录到项目文档中。

> [!NOTE]
> **2. `limits.live` 出厂默认值（已确认）**
> 将 `config.c` 中出厂默认 `limits.live` 从 `128` 上调至 `256`（位于 PSRAM，已在固件 256 上限保护范围内），以减少三协议并发时的实时事件表丢包提示。

---

## 拟修改清单

### 1. 固件端：补全 JSON 输出字段（零存储格式破坏）

#### [MODIFY] [streams.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/streams.c)
在 `render()` 的 `OBS_WIFI` / `OBS_AP` 分支补充已经解析好的关键字段，供「当前窗口设备表 (`table`)」和「实时流 (`live`)」直接使用：
- `country`：路由 Beacon 广播的 Country IE（如 `"US"`、`"CN"` 及环境字节）
- `primary`、`center0`、`center1`：主信道与中心信道（用于信道图精确绘制 40 / 80 / 160 MHz 频宽区间）
- `gen`：Wi-Fi 代际编码（`he ? 6 : vht ? 5 : ht ? 4 : 3`）
- `sec`：加密能力位图或简明字符串（`OPEN` / `WEP` / `WPA` / `WPA2` / `WPA3` / `OWE`）
- `hidden`：是否隐藏 SSID

在 `OBS_BLE` 分支补充 `name`（UTF-8/hex 广播设备名）。

#### [MODIFY] [history_export.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/history_export.c)
在 `history_export_step()` 的 JSONL 导出中（**保留所有原有字段及 `hr3` Base64，100% 向后兼容现有解析工具与单元测试**），增加紧凑的可读摘要字段：
- `OBS_AP` / `OBS_WIFI`：新增 `ssid`（hex）、`bssid`（hex）、`country`、`width`、`primary`、`center0`、`gen`、`sec`、`hidden`、`bssLoad`、`stations`
- `OBS_BLE`：新增 `addr`（hex）、`name`（hex）
- `OBS_CHANNEL`：新增 `airtime`、`uniqueBssid`、`bssLoad`（平均负载）
- `OBS_STATS`：新增 `bssids`、`ssids`

> 注意：`s->line` 缓冲区大小需核对，确保增加摘要字段后不会截断或溢出（必要时扩大 `line` 缓冲，位于 PSRAM/堆）。

#### [MODIFY] [pipeline.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/pipeline.c) & [monitor.h](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/include/monitor.h) & [rpc.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/rpc.c)
在 `monitor_channel_snapshot_t` 和 `channels` RPC 返回中顺带补充 `uniqueBssid` 和平均 `bssLoad`（若 `bss_load.samples > 0`），让实时信道评级也能参考 AP 数量与 BSS Load。

#### [MODIFY] [config.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/config.c)
将出厂默认 `limits.live` 从 `128` 调整为 `256`（仅影响新刷机或恢复默认值后的设备，不影响已有 NVS 配置）。

---

### 2. 前端 Web UI：自包含 Wi-Fi 四视图分析 + 历史页重构（零外部 CDN）

#### [MODIFY] [index.html](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/index.html)

1. **连接时自动校时**
   - 连接成功且 `state.utc` 为 `0` 或未校时时，自动调用 `rpc("time", { utc_us: String(Date.now() * 1000) })`，让离线/SoftAP 模式下的实时记录与历史记录立即具备真实本地时间（`CST-8`）。

2. **Wi-Fi 分析四视图（复用在「Wi-Fi」页与「历史与分析」页）**
   在 Wi-Fi 页顶部增加紧凑的四视图子标签（支持 `2.4 GHz` / `5 GHz` 频段切换 + `实时当前窗口` / `长期历史聚合` 数据源切换）：
   - **① 接入点（Access Points）**：
     - 卡片/列表展示：`SSID`（UTF-8 解码 + `隐藏网络` 标示）、`BSSID`、`RSSI (dBm)` 彩色信号条、主/中心信道与频宽（如 `36(50) · 160 MHz`）、`Wi-Fi 4/5/6` 标签、安全协议（`WPA2 / WPA3 / OWE / OPEN`）、**国家码 `Country IE` 标签（如 `CN` / `US`）**、`BSS Load` 与终端数；
     - 长期历史模式下额外显示每个 AP 的 `最小 / 平均 / 最大 RSSI`、`出现次数`、`首次/最近发现时间`。
   - **② 信道评级（Channel Rating & 空闲信道推荐）**：
     - 顶部按 `20 MHz / 40 MHz / 80 MHz / 160 MHz` 分别列出 **最佳空闲信道推荐**（自动排除当前监管区域不可用与 DFS 关闭信道）；
     - 列表逐信道展示 **10 颗星评分条**、信道编号与频宽、重叠 AP 数量、以及长期统计下的 **平均帧率 / 空口估算 / BSS Load**；
     - 评分模型明确标注为“基于 AP 重叠信号强度 + 信道帧数/空口估算/BSS Load 的综合参考分”，不伪造物理占空比。
   - **③ 信道图（Channel Spectrum SVG）**：
     - 纯 SVG 渲染（暗色/浅色自适应，零外部依赖）：横轴为 Wi-Fi 信道（2.4 GHz `1–14` 或 5 GHz `36–177`），纵轴为 `-100 ~ -20 dBm`；
     - 每个 AP 根据 `center0` 与 `width_mhz`（20 / 40 / 80 / 160 MHz）绘制半透明彩色频宽包络块，并在顶部标注 `SSID 36(50)`，重叠干扰与空白空闲频段一目了然；
     - 鼠标悬停任意色块显示完整信息（SSID、BSSID、国家码、带宽、加密、平均/峰值 RSSI）。
   - **④ 时间图（Time-Series SVG）**：
     - 纯 SVG 多折线图，支持两种切换视角：
       - **AP 信号趋势**：横轴时间/扫描窗口，纵轴 `-100 ~ -20 dBm`，展示主要 AP（可勾选/筛选）在数分钟至数小时/数天内的信号起伏与间歇性出现；
       - **信道繁忙度趋势**：横轴时间，纵轴信道帧数或空口占用率，直观发现“晚高峰拥堵信道”与“全天持续空闲信道”。

3. **「历史与分析」页面重构**
   - 默认勾选 **「最新在前」**，每次查询默认读取 48 条（并提供一键「加载最近 300 条做长期分析」按钮，自动只拉取 `AP + 信道` 记录喂给四视图）；
   - 将 `起始 ID / 截止 ID / 起始 μs / 结束 μs / Boot ID / 会话 / 监测版本` 收进 `<details>` **「高级筛选」** 折叠区；
   - 表格增加 **「可读详情」** 列（直接展示解码后的 SSID、国家码、BSSID、带宽、加密、信道帧数/监听时长、BLE 名称/地址），不再空白；
   - 保留原有原始导出（JSONL / CSV / Binary `.hr3`）、保护、清理与 ACK 归档功能，不破坏任何现有工作流。

4. **实时页可读性优化**
   - 切到 Wi-Fi / BLE 页时自动加载「当前窗口设备表」，并在轮询中按需刷新；
   - 实时事件表「详情」列改人类可读摘要（SSID / 国家码 / BSSID / 帧类型 / 信道帧数等），悬停或点击仍可查看完整原始 JSON；
   - AP SDK 扫描表的认证方式、11ax、带宽编码翻译为标准可读文本（如 `WPA2-PSK`、`Wi-Fi 6`、`40 MHz`）。

---

### 3. 文档更新

#### [MODIFY] [USER_GUIDE.md](file:///d:/Projects/ESP32-C5-RF-Probe/docs/USER_GUIDE.md)
- 补充 Wi-Fi 四视图（接入点 / 信道评级 / 信道图 / 时间图）、路由器 Country IE 查看、长期历史空闲信道分析及自动校时说明；
- 记录后续改进方向：固件端历史汇总接口（`history.summary`），用于面向数万条跨天 Flash 记录的端侧直接聚合查询。

---

## 验证计划

### 自动化与编译验证
1. **固件编译**：执行 `ninja -C build` 确认无警告/错误，核对 `rf_probe.bin` 体积与 Flash 分区余量（目标保持 > 45% 空闲）。
2. **主机单元测试**：如仓库存在主机历史编解码/导出测试，运行并确认新增 JSONL 字段不影响既有断言与 `.hr3` 兼容性。

### 实机硬件验证（`COM6` ESP32-C5）
1. **烧录与启动**：通过 `python tools/probe.py COM6 --install build/rf_probe.bin` 刷入并重启。
2. **接口实测**：
   - 启动监测跑满至少 1 个 30 秒窗口，实测 `table`、`channels`、`history`（JSONL 格式）接口，确认返回中包含真实 `ssid`、`bssid`、`country`、`width`、`center0`、`gen`、`sec`、`frames`、`airtime` 等字段且无 JSON 截断。
3. **浏览器端到端验证**：
   - 使用本地/内置 Web UI 连接 `COM6`（或 Wi-Fi），验证自动校时生效；
   - 逐一验证 **接入点**（显示 SSID、国家码、带宽、加密）、**信道评级**（按 20/40/80/160 MHz 给出空闲推荐与星级）、**信道图**（频宽重叠色块正确绘制）、**时间图**（长期历史折线正常渲染）及 **历史与分析**（默认最新在前、可读详情列与一键长期分析）。
