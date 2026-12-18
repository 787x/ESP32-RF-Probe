# 实施总结与实机验证（Walkthrough）

## 1. 实际完成的修改

### 固件侧
- **[streams.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/streams.c)**：在 `OBS_WIFI` / `OBS_AP` JSON 输出中补全 `country`（Beacon Country IE）、`primary`、`center0`、`center1`、`gen`（Wi-Fi 4/5/6）、`sec`（加密位图）和 `hidden` 字段。
- **[history_export.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/history_export.c)**：在 JSONL 导出中直接展开可读摘要字段（AP/Wi-Fi 的 `ssid` / `bssid` / `country` / `width` / `primary` / `center0` / `gen` / `sec` / `bssLoad` / `stations`，BLE 的 `address` / `name`，信道的 `uniqueBssid` / `airtime` / `bssLoad`，窗口汇总的 `bssids` / `ssids`），并完整保留 `hr3` 载荷与 CSV/Binary/CBOR 向后兼容。
- **[monitor.h](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/include/monitor.h)、[pipeline.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/pipeline.c)、[rpc.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/rpc.c)**：`channels` 快照接口新增 `uniqueBssid` 与平均 `bssLoad`。
- **[config.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/config.c)**：将出厂默认 `limits.live` 从 `128` 调整为 `256`。

### 前端 Web UI（自包含、零外部 CDN）
- **[index.html](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/index.html)**：
  - **Wi-Fi 四视图频谱与长期分析**（挂载于「Wi-Fi」页与「历史与分析」页）：
    1. **接入点**：富卡片展示解码后的 SSID、BSSID、主/中心信道与带宽、Wi-Fi 代际、安全协议、路由器 Country IE 国家码、BSS Load、以及长期历史聚合的出现次数与最小/平均/最大 RSSI；
    2. **信道评级**：自动排除监管受限与 DFS 关闭信道，按 `20 / 40 / 80 / 160 MHz` 给出空闲信道推荐与 10 星综合评分；
    3. **信道图（纯 SVG）**：绘制 2.4 GHz / 5 GHz 频宽重叠谱图；
    4. **时间图（纯 SVG）**：支持切换「AP 信号趋势 (dBm)」与「信道繁忙度趋势 (帧数)」；
    5. 支持在「实时窗口」与「长期历史聚合」间切换，并提供一键加载最近 `200 / 500` 条 `AP + 信道` 历史记录（可随时停止）。
  - **连接自动校时**：连上未校时设备时自动通过 `time` RPC 同步浏览器当前 UTC 时间。
  - **「历史与分析」页重构**：默认勾选「最新在前」、每次查询读取 48 条、将底层 ID/时间戳/Boot/会话收进「高级筛选」折叠区、表格新增可读「详情」列、图表支持自动切为信道帧数柱状图。
  - **实时页易用性**：Wi-Fi/BLE 页自动加载并刷新解码后的「当前窗口设备表」，实时事件表「详情」列改人类可读摘要，AP 扫描枚举翻译为可读文本。

### 文档
- **[USER_GUIDE.md](file:///d:/Projects/ESP32-C5-RF-Probe/docs/USER_GUIDE.md)**：补充 Wi-Fi 四视图、Country IE 查看、长期历史分析、自动校时说明，并记录后续固件端历史汇总接口（`history.summary`）的改进方向。

---

## 2. 编译与实机验证结果

- **前端语法检查**：`node --check` 提取 `<script>` 校验通过（退出码 `0`）。
- **固件编译**：`ninja -C build` 零错误零警告生成 `build/rf_probe.bin`（`0x1f9f70` 字节，应用分区剩余 51%）。
- **`COM6` ESP32-C5 实机验证**：
  - 通过 `probe.py COM6 --install build/rf_probe.bin` 刷入 `ota_0` 并重启，设备在 `MONITOR_AUTO` 下自动启动全协议监测（`phase=3, mask=7`）。
  - 实测 `table` 返回真实 AP 列表，正确解析出如 `OnePlus Ace 6 D22E (country=CN, Wi-Fi 5, WPA2, 20MHz)`、`HUBU-STUDENT (country=CN, Wi-Fi 6, OPEN, 20MHz)`、`esp (country=US)` 等字段。
  - 实测 `history`（`reverse=true, format=2`）JSONL 正确输出 `uniqueBssid` 与完整 `hr3` 载荷；`channels` 返回 `window=1, events=46, plan_keys=42`。
- **尚未验证项**：
  - 浏览器中实际点击切换 4 个 SVG/卡片子视图与拉取 200/500 条历史的交互体验需在你本地浏览器刷新页面后确认。
