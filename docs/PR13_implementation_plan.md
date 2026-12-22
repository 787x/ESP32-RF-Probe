# Beacon 实验批量添加、列表视图与独立国家码实现方案

## 目标说明

目前 Web UI 的 Beacon 实验页（[index.html](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/index.html)）仅支持通过 `#labSelect` 下拉框在 0–31 号槽位之间逐个切换、手动逐条填写和保存，批量配置 32 个 SSID 且为不同 SSID 指定不同国家码非常繁琐。

经核查底层固件（[beacon.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/beacon.c) 与 [beacon_frame.c](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/beacon_frame.c)）：
- 固件的 `bank_t` 已经支持 `LAB_MAX = 32` 个槽位，每个 `lab_profile_t` 拥有独立的 `country[4]` 字段；
- 同信道轮发 `beacon.start (all: true)` 与 `beacon_tick()` 已经会为每个槽位派生独立 BSSID，并调用 `lab_frame()` 将**各自槽位独立的 Country IE** 写入对应 Beacon 帧；
- RPC 缓冲区（`INPUT = 12288` 字节、`OUTPUT = 24576` 字节）足以在单次 `beacon.replace` 请求中保存全部 32 条配置（最坏约 5.8 KiB）。

因此，本次改造**无需修改固件 NVS 二进制结构（不破坏现有持久化数据兼容性）**，全部聚焦在 Web UI（[index.html](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/index.html)）及配套测试中，实现：
1. **批量添加功能**：支持输入基础名称、基础 SSID、个数、起始序号、多个国家码（循环分配不同国家码）、环境、信道、时长、备注及启用/隐藏/WPA2 开关；支持独立或同时勾选「追加数字序号」与「SSID 加国家码前缀」，并提供实时生成预览。
2. **SSID 国家码前缀联动更新**：当某条配置启用了国家码前缀（如 `US_名称` 或 `US_名称1`）时，修改该条配置的国家码（如改为 `JP`），其 SSID 名称中的前缀会自动同步更新为 `JP_名称` / `JP_名称1`；即使保存到设备后重新加载页面也能自动识别并继续联动。
3. **32 槽位可视化列表**：替代纯下拉框切换，在表格列表中直接查看和行内编辑所有已配置 SSID（包含每行独立的国家码、环境、SSID、信道、时长、启用/隐藏/WPA2、删除与单行选中预览）。
4. **独立国家码**：批量添加支持填入多个国家码（如 `US,JP,DE,CN`）自动分配给不同 SSID，列表中每条 SSID 均可独立修改自己的国家码，互不影响。

---

## 需要用户确认的要点

> [!IMPORTANT]
> **与现有自动化测试的兼容性**：[pr4_web.py](file:///d:/Projects/ESP32-C5-RF-Probe/tests/pr4_web.py) 依赖 `#labSelect`、`#lab-ssid`、`#lab-cc`、`#lab-env`、`#lab-hidden`、`#lab-rsn`、`#labHex` 以及 `lab:preview` / `lab:save` / `lab:copy` / `lab:delete` 等交互钩子，且要求 390px 移动端视口下无横向页面溢出。本方案将在列表下方保留「单项详情与离线帧预览」折叠/联动区，与列表双向同步，既满足全新列表+批量操作体验，又保持现有测试 100% 兼容。

> [!NOTE]
> **UTF-8 字节长度与时长上限**：固件 `lab_profile_t` 限制 `name` 最多 16 UTF-8 字节、`ssid` 与 `note` 最多 32 UTF-8 字节（1 个中文字符占 3 字节），`seconds` 存储为 `uint8_t`（0–255 秒，0 表示持续发射）。前端将在批量生成与行内编辑时按 **UTF-8 字节数** 精确校验和按字符边界安全截断，避免中文字符被截断成乱码或提交后被固件拒绝。

---

## 拟定变更

### Web 管理界面

#### [MODIFY] [index.html](file:///d:/Projects/ESP32-C5-RF-Probe/components/probe/index.html)

1. **新增样式（`<style>` 区）**：
   - 增加 Beacon 列表、紧凑行内输入框（`.labTbl input`, `.labTbl select`）、国家码前缀联动角标（`.ccLink`）、批量添加预设按钮组及未保存提示条的样式；
   - 所有列表包裹在 `.scroll` 容器内，确保 390px 移动端视口下 `document.documentElement.scrollWidth <= innerWidth`。

2. **状态与草稿模型重构（`lab` / `labDraft`）**：
   - 保留 `lab` 作为设备端已保存的权威快照，新增 `labDraft`（按 `id` 排序的可编辑草稿数组）和每槽位追踪状态 `labCcMeta`（记录每个槽位上一次有效 2 位国家码 `lastCc` 与是否处于国家码前缀联动态 `linked`）：
     - 从设备加载 `readLab()` 时，自动初始化 `labDraft = structuredClone(lab)`，并对每条记录检查 `ssid.startsWith(cc + "_")`：若匹配则自动标记 `linked = true`，实现跨刷新/重启后依然保持国家码前缀联动。
   - 新增辅助函数：
     - `utf8Len(str)` / `utf8Truncate(str, maxBytes)`：基于 `TextEncoder` 精确计算并按 Unicode 码点截断 UTF-8 字节长度。
     - `validCcSet()`：从设备 `schema` 的 `region.country.choices` 提取全部合法 ISO-3166 二位国家码（排除 `00`），未加载 schema 时回退至 `/^[A-Z]{2}$/` 且非 `00`。
     - `buildBatchSsid(baseSsid, cc, numStr, useCcPrefix, useNum)`：
       - 按勾选组合生成：`名称` / `名称1` / `US_名称` / `US_名称1`；
       - 超出 32 字节时优先保留前缀 `CC_` 与数字后缀 `numStr`，仅截断 `baseSsid`，确保拼接结果严格 ≤ 32 UTF-8 字节。
     - `syncSsidCountryPrefix(profile, prevCc, nextCc)`：
       - 仅当 `nextCc` 为完整 2 位合法大写字母（`/^[A-Z]{2}$/`）且 `nextCc !== prevCc` 时触发；
       - 若当前 `profile.ssid` 以 `prevCc + "_"` 开头（或该槽位标记为 `linked`），自动将前缀替换为 `nextCc + "_"`（并按 32 字节安全截断），避免用户输入中间态（如删掉 1 个字母时）误改 SSID。
   - `labIsDirty()` 同时检测**列表草稿 `labDraft` 与 `lab` 的差异**以及当前单项表单与 `lab` 的差异，离开页面或启动发射前给出统一提醒。

3. **新增「批量添加」面板（`labBatchSection()`）**：
   - 输入项：
     - **基础名称**（默认 `Lab`，≤ 16 字节）
     - **基础 SSID**（默认 `RF-Lab`，≤ 32 字节）
     - **添加个数**（`1–32`，默认取 `Math.min(8, 剩余空位)`）
     - **起始数字**（默认 `1`，勾选「追加数字序号」时生效）
     - **国家码列表（支持多国循环分配）**：文本输入，支持逗号/空格分隔多个国家码（如 `US, JP, DE, CN`），附带一键快捷填充按钮：
       - `常用 8 国 (CN,US,JP,GB,DE,AU,CA,KR)`
       - `多区 12 国 (CN,US,JP,GB,DE,FR,AU,CA,KR,SG,TW,HK)`
       - `单国 CN` / `单国 US`
     - **环境**：`不限 (空格)` / `室内 (I)` / `室外 (O)`
     - **频段与信道**：`2.4 GHz (1–11)` / `5 GHz (36, 40, 44, 48)`
     - **时长（秒）**：`0–255`（0 = 持续发射）
     - **备注**：≤ 32 字节
     - **命名规则复选框（可单独或同时勾选）**：
       - `[x] 名称/SSID 追加数字序号（如 名字1、名字2）`
       - `[x] SSID 自动加国家码前缀（如 US_名称，改该项国家码时同步更新）`
     - **属性开关**：`默认启用`（默认勾选）、`隐藏 SSID`、`声明 WPA2-PSK`
     - **写入模式**：`追加到空位（跳过已有槽位）` / `覆盖全部（从槽位 0 重建）`
   - **实时预览**：随输入实时展示将要生成的槽位范围、前若干条 `SSID [国家码]` 预览，以及非法国家码或空位不足提示。
   - **操作按钮**：
     - `批量添加到列表`：生成条目写入 `labDraft`，方便继续在列表中微调个别 SSID 的国家码后统一一次保存（减少 Flash 擦写）；
     - `批量生成并保存`：生成后立即通过单次 `beacon.replace` 提交至设备。

4. **全新「测试配置列表（N / 32）」面板（`labListSection()`）**：
   - 顶部工具栏：
     - 摘要信息：`已配置 X / 32 · 已启用 Y · 涉及国家码：US, JP, DE...`
     - 批量快捷操作：`全部启用`、`全部停用`、`新增空项`、`清空列表`
     - 保存操作：`保存列表全部修改`（有未保存改动时高亮提示）、`放弃未保存修改`
     - 发射操作：`轮发当前信道全部启用项`
   - 列表表格（每行对应一个已配置槽位，按槽位 `0–31` 排序）：
     - **槽位**：`#0`..`#31`（当前选中行高亮，点击可同步至下方详情/预览区）
     - **启用**：行内复选框
     - **名称**：行内文本输入框
     - **SSID**：行内文本输入框（带前缀联动标记 `🔗`）
     - **帧内国家码（独立）**：行内 2 位国家码输入框（带 `datalist` 提示）+ 环境选择框；**修改国家码时自动联动更新该行 SSID 中的国家码前缀**
     - **信道**：行内下拉框（2.4G / 5G 候选信道）
     - **时长**：行内数字输入框（`0–255`）
     - **属性**：`隐`、`WPA2` 复选框
     - **操作**：`详情/预览`（选中到下方详情区）、`删除`（从列表移除）

5. **保留并联动「单项详情与离线帧预览」面板**：
   - 保留 `#labSelect`、`#lab-name`、`#lab-ssid`、`#lab-cc`、`#lab-env`、`#lab-channel`、`#lab-seconds`、`#lab-note`、`#lab-enabled`、`#lab-hidden`、`#lab-rsn` 及 `#labHex` 预览区；
   - 在单项编辑区修改 `#lab-cc` 时，同样触发 SSID 国家码前缀联动更新；
   - 保持 `lab:preview`、`lab:frame`、`lab:save`、`lab:copy`、`lab:delete`、`lab:start` 行为与既有逻辑和 `tests/pr4_web.py` 完全兼容。

---

## 验证计划

### 自动化测试
1. **固件编译验证**：运行 `idf.py build`（确认修改后的 `index.html` 嵌入编译通过，无链接或分区大小异常）。
2. **Web UI 自动化测试（本地模拟 RPC + Playwright）**：
   - 编写并运行针对新 Beacon UI 的浏览器端自动化验证脚本（不依赖实体设备），覆盖：
     - 批量添加：仅勾选「加数字」、仅勾选「加国家码」、两个一起勾选、两个都不勾选；
     - 多国家码输入（如 `US,JP,DE,CN`）自动分配给不同 SSID，确认每条记录保存了各自独立的国家码；
     - 在列表与单项编辑器中修改某条 SSID 的国家码（如 `US` → `KR`），验证该条 SSID 自动从 `US_名称1` 变为 `KR_名称1`，且其他行的国家码与 SSID 不受影响；
     - 中文 SSID + 前缀 + 数字的 UTF-8 32 字节安全截断验证；
     - 列表行内编辑、批量启用/停用、保存全部（验证发出的 `beacon.replace` payload 结构符合固件要求）；
     - 390px 移动端视口下无横向溢出（`scrollWidth <= innerWidth`）及零控制台 JS 报错；
     - 回归验证原 `tests/pr4_web.py` 的全部选择器与交互流程（`#labSelect`, `#lab-ssid`, `#lab-cc`, `lab:preview`, `lab:save`, `lab:copy`, `lab:delete`）。

### 手动硬件验证（由用户或连接设备后确认）
1. 烧录固件后通过 Web UI 打开「Beacon 实验」页面，使用「批量添加」生成包含多个不同国家码（如 `CN, US, JP, DE`）且同时勾选「加数字」和「加国家码前缀」的测试列表并保存。
2. 在列表中单独修改某一项的国家码，确认该项 SSID 前缀即时同步更新，保存后刷新页面数据无丢失。
3. 在合规屏蔽环境下点击「轮发当前信道全部启用项」，用抓包工具或 Wi-Fi 扫描端确认同信道发出的各 SSID 分别携带各自配置的独立 Country IE。
