# Beacon 实验批量添加、列表视图与独立国家码 — 完成总结

## 1. 实际完成的修改

本次改造**无需修改固件 C 代码或 NVS 二进制布局**（经核查 [beacon.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/beacon.c) 与 [beacon_frame.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/beacon_frame.c) 已支持 32 个槽位各自独立的 `country[4]` 与同信道轮发独立 Country IE，RPC 缓冲区 `INPUT = 12288` / `OUTPUT = 24576` 字节足够单次保存全部 32 项）。

全部改动集中于 [index.html](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/index.html)：

- **批量添加 SSID 面板（`labBatchSection()` / `labBatchPlan()`）**：
  - 支持输入基础名称（≤16 UTF-8 字节）、基础 SSID（≤32 UTF-8 字节）、添加个数（1–32）、起始序号、多国家码列表（逗号/空格分隔循环分配，附带「常用 8 国」「多区 12 国」「仅 US」「仅 CN」快捷预设）、环境、信道（2.4G/5G）、时长（0–255 秒）、备注、默认启用/隐藏/WPA2 开关，以及「追加到空位 / 覆盖全部」两种写入模式。
  - 提供两个可独立或同时勾选的命名规则开关：
    - `名称/SSID 追加数字序号`（如 `名称1`、`名称2`）
    - `SSID 自动加国家码前缀`（如 `US_名称`，修改该项国家码时自动同步更新）
  - 提供实时生成预览与 UTF-8 字节安全截断（优先保留前缀 `CC_` 和数字后缀，避免中文字符截断乱码）。
  - 支持「批量添加到列表」（先放入草稿微调后统一保存）或「批量生成并保存」（单次 `beacon.replace` 写入设备）。
- **测试配置列表（`labListSection()`）**：
  - 以可滚动表格展示全部已配置槽位（`#0`–`#31`），支持行内直接编辑：启用、名称、SSID、**独立国家码**、环境、信道、时长、隐藏、WPA2，以及单行「详情」「删除」。
  - 顶部提供摘要统计（已配置数 / 启用数 / 独立国家码种类）、未保存修改提示条、以及「新增一项 / 全部启用 / 全部停用 / 保存列表到设备 / 轮发当前信道全部启用项 / 清空列表」工具栏。
- **国家码前缀自动联动**：
  - 在列表行内或下方单项详情区修改某条配置的 2 位国家码时（如 `US` → `KR`），仅当该条 SSID 带有原国家码前缀（`US_...`）时自动替换为 `KR_...`；其他行完全不受影响。
  - 重新加载列表后自动根据 `ssid.startsWith(cc + "_")` 恢复联动状态与「联动」角标。
- **向下兼容**：
  - 保留并双向联动下方「单项详情与离线预览」区（含 `#labSelect`、`#lab-name`、`#lab-ssid`、`#lab-cc`、`#lab-env`、`#lab-channel`、`#lab-seconds`、`#lab-note`、`#lab-enabled`、`#lab-hidden`、`#lab-rsn` 及 `#labHex`），完整兼容原有 [pr4_web.py](file:///d:/Projects/ESP32-C5-RF-Probe/tests/pr4_web.py) 自动化交互流程。

![Beacon Lab UI 预览](file:///C:/Users/34530/.gemini/antigravity/brain/801d6afa-3fda-4d5b-8cf8-10fe7ea02159/beacon_ui_preview.png)

---

## 2. 重要设计决定

1. **纯前端草稿（`labDraft`）+ 批量保存**：避免每次行内修改都触发 NVS/Flash 写入，减少擦写损耗；所有修改可先在列表中核对再一次性调用 `beacon.replace` 保存。
2. **严格按 UTF-8 字节数校验与截断**：固件按字节限制 `name[17]`、`ssid[33]`、`note[33]` 与 `uint8_t seconds`，前端同步校验避免提交后被固件拒绝或中文乱码。
3. **无外部依赖**：全部样式、逻辑与校验自包含于 `index.html`。
4. **截图审查修复**：首轮视觉审查发现 `section()` 会对标题做 HTML 转义，导致标题中的 `<span id="labListCount">` 显示为字面文本；已改为纯文本标题 `测试配置列表`，统计数字统一在 `#labListMeta` 中更新。

---

## 3. 验证结果

| 验证项 | 状态 | 结果说明 |
| --- | --- | --- |
| **Playwright 浏览器自动化测试**（模拟 RPC 服务，严格校验 `beacon.c` 约束，Edge headless） | ✅ 已通过 | `PASS A–H`，0 JS 错误：<br>• A：双勾选 + 多国家码（`US,JP,DE,CN`）<br>• B：仅勾选加数字<br>• C：仅勾选加国家码前缀<br>• D：两项都不勾选<br>• E：列表改国家码仅联动当前行 SSID 前缀，保存并重新读取后仍可继续联动<br>• F：详情区改 `#lab-cc` 同步更新 `#lab-ssid`<br>• G：中文长 SSID + 前缀 + 数字安全截断，32 槽位一次性保存通过<br>• H：390px 移动端视口无横向溢出，原 `pr4_web.py` 选择器与流程兼容 |
| **视觉截图检查** | ✅ 已通过 | 已检查修复后的 [beacon_ui_preview.png](file:///C:/Users/34530/.gemini/antigravity/brain/801d6afa-3fda-4d5b-8cf8-10fe7ea02159/beacon_ui_preview.png)，布局清晰，无文本错位或标签转义问题 |
| **ESP-IDF 固件编译**（`idf.py build`） | ✅ 已通过 | 生成 `rf_probe.bin`（`0x220e70` 字节，剩余 `0x1df190` / `47%` 分区空间），`index.html.S` 正确嵌入 |
| **真机烧录** | ✅ 已通过 | ESP32-C5HR8（`COM6`）与 ESP32-S3 抓包机（`COM3`）均烧录并校验哈希通过 |
| **真机端到端 + 空口抓包验证** | ✅ 已通过 | 真实 Web UI（USB 桥接）批量保存 8 项至 C5 NVS、行内 `CN→FR` 联动更新 `FR_Air1` 并持久化、`startAll` 在信道 6 同信道轮发；ESP32-S3 实测捕获全部 8 个 SSID、8 个唯一派生 BSSID、各自独立 Country IE（详见下节） |

---

## 4. 真机空口验证结果（COM6 ESP32-C5 → COM3 ESP32-S3）

- 测试设备：ESP32-C5HR8（`COM6`，`fw=0.5.0-rc3`，设备实际监管区域 `CN`）
- 抓包设备：ESP32-S3（`COM3`，`tests/air_rx`，已扩展支持多 SSID 派生 BSSID 与 32 帧队列）
- 测试流程：通过真实嵌入 Web UI 批量添加 8 个不同国家码（`CN,US,JP,GB,DE,AU,CA,KR`）并同时勾选「加数字序号」与「SSID 加国家码前缀」→ 保存至 C5 NVS 并重读 → 在列表中将 `#0` 国家码从 `CN` 改为 `FR`，确认 SSID 自动联动变为 `FR_Air1` 并重新保存持久化 → 从 Web UI 启动信道 6 同信道轮发 → ESP32-S3 空口抓包确认全部 8 个 SSID → 测试完成后自动恢复 C5 原有配置与 Beacon 列表。

| 槽位 | 实测 SSID | 实测 Country IE | 派生 BSSID（唯一） | 信道 | 捕获帧数 | RSSI (dBm) | 结果 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| #0 | `FR_Air1` | `FR ` | `12:bd:a3:f0:0a:38` | 6 | 3 | -12 ~ -12 | ✅ PASS |
| #1 | `US_Air2` | `US ` | `12:bd:a3:f0:0a:39` | 6 | 3 | -13 ~ -12 | ✅ PASS |
| #2 | `JP_Air3` | `JP ` | `12:bd:a3:f0:0a:3a` | 6 | 3 | -14 ~ -12 | ✅ PASS |
| #3 | `GB_Air4` | `GB ` | `12:bd:a3:f0:0a:3b` | 6 | 3 | -13 ~ -12 | ✅ PASS |
| #4 | `DE_Air5` | `DE ` | `12:bd:a3:f0:0a:3c` | 6 | 3 | -13 ~ -12 | ✅ PASS |
| #5 | `AU_Air6` | `AU ` | `12:bd:a3:f0:0a:3d` | 6 | 3 | -12 ~ -12 | ✅ PASS |
| #6 | `CA_Air7` | `CA ` | `12:bd:a3:f0:0a:3e` | 6 | 3 | -13 ~ -12 | ✅ PASS |
| #7 | `KR_Air8` | `KR ` | `12:bd:a3:f0:0a:3f` | 6 | 3 | -14 ~ -12 | ✅ PASS |

> [!NOTE]
> 测试过程中记录到两点已知非功能性细节：
> 1. ESP32-S3 混杂模式在 `rx_ctrl.rx_state == 0` 下硬件已通过 CRC 校验，但 `sig_len` 末尾 4 字节为驱动内部尾标（非原始 IEEE FCS），所有 24 帧均通过 `beacon_verify.parse()` 完整 IE 结构校验。
> 2. `tools/local_ui.py` 对 `/favicon.ico` 返回 `404`（页面本身零 JS 运行时错误）。
> 3. 5 GHz 信道空口抓包仍受限于独立抓包机 ESP32-S3 仅支持 2.4 GHz。
