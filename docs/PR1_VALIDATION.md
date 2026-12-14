# ESP32-RF-Probe · PR #1 验证记录

适用于 C5 基础平台、配置、启动和诊断。PASS 表示实际通过，FAIL 表示执行失败，NOT RUN 表示未执行，BLOCKED 表示受条件限制。后续回归按日期追加环境、完整 SHA、证据和结论，保留失败及修复过程。

## 2026-12-15 · 实测环境

下表统一使用北京时间、ESP-IDF v5.5.4、riscv32-esp-elf-gcc 14.2.0（crosstool-NG esp-14.2.0_20260121）、Windows PowerShell。构建目标 esp32c5，规格 N16R8。COM6 USB Serial/JTAG 的 esptool flash-id 实测 ESP32-C5HR8 v1.2、16 MiB Flash、8 MiB 封装 PSRAM。开发板商品名及 PCB 版本未核实。运行日志 chip=23 rev=102，容量 16777216 / 8388608 字节。

- A 为 56c9474271548570f48d89ce694dc672e727a210。
- B 为 68c1bf93dfbac97d79ff164ea0d3173ff6173ec5，最终测试和正式固件均取自该提交。
- 证据路径相对于验证机 D:\Projects\ESP32-C5-RF-Probe。[Git 原始日志](evidence/2026-12-15/) 收录 complete.log、cold.log、device.log、health.log 和 failed-56c9474.log。其余采集尝试及构建日志只在本地保存。以下 C 指 build-test/complete.log，P 指 build-test/cold.log。

## 复现步骤

在干净检出中安装对应版本的 IDF、esp32c5 工具和 Python 环境，激活 IDF 终端，确认没有旧 sdkconfig 覆盖默认值。记录 git rev-parse HEAD、idf.py --version 和 riscv32-esp-elf-gcc --version。

```sh
idf.py -B build-test -DPROBE_TEST=ON build
idf.py -B build -DPROBE_TEST=OFF build
python tests/check_layout.py build-test
python -O tests/check_layout.py build-test
python tests/check_layout.py build
```

在匹配 PR1 引导程序、分区和 ota_0 的板上使用 `idf.py -B build-test -p COM6 app-flash`。本次用 esptool write-flash 仅更新 0x20000 的应用。空板首次使用 README 的完整 flash 步骤，选择对应构建目录。不得擦除整个 NVS。测试版只操作 probe_test 下的 snapshot、phase 和新增的 run_id，首次测试删除测试快照。正式版使用 probe，不链接故障包装。二者共享物理分区。

1. 115200 波特，先打开串口采集再复位，跨三次自动软件重启保持记录。首次错误与回滚错误日志属于预期注入。若在 AUTOMATIC 阶段中断，非软件复位将重新开始。出现 TEST FAIL 暂停时保留完整日志。
2. 等待 ALL PASS 后的 POWER_CYCLE_REQUIRED，保存 before.log。单独执行 `python tests/check_device.py before.log`。自动化到此结束，尚未验证断电。
3. 完全断开 USB 和其他电源，记录人工确认与时间，重新接电并自动重连串口保存 after.log。不能用复位键代替。POWER 阶段要求 ESP_RST_POWERON，其他复位原因会触发断言。执行 `python tests/check_device.py before.log after.log`，两份必须来自同一轮。上电成功后测试自动恢复默认快照并移除 phase。不要再次复位测试版开启新一轮。
4. 用 `idf.py -B build -p COM6 app-flash monitor` 恢复正式版，核对模式、无线状态和健康日志。端口按实测替换。

## 日志配对

新测试固件将随机 64 位 RUN_ID 存入测试命名空间，在 POWER_CYCLE_REQUIRED 和 POWER_CYCLE_PASS 行输出相同的 16 位十六进制值。检查器拒绝缺失或不匹配的编号。成功恢复时一并清理编号。编号只用于配对，仍需人工确认断电。升级前先用原版本完成正在等待的断电检查点。

历史 B 版未生成编号。检查器仅按已记录的原始 SHA-256 兼容这对日志。仓库根目录可直接复核：

```sh
python tests/check_device.py docs/evidence/2026-12-15/complete.log docs/evidence/2026-12-15/cold.log
```

## 运行记录

|项目|状态|提交|预期、实际与证据|
|---|---|---|---|
|首次构建及布局|PASS|A|测试 247168 B、正式 214016 B，均小于 4 MiB，无编译警告，布局检查通过。原构建日志已由 B 覆盖|
|首次设备回归|FAIL|A|build-test/failed-56c9474.log 第 446 行断言失败。整数键未得到 TYPE_MISMATCH。IDF Storage::findItem 可将类型错误隐藏为 NOT_FOUND，B 用 nvs_find_key 复核键类型，避免误建默认数据|
|测试版与正式版构建|PASS|B|test.log、prod.log 均有 Project build complete，无编译警告。247392 B 和 214224 B，均未超出 4194304 B 槽|
|布局|PASS|B|两份 partition_table/partition-table.bin 与 rf_probe.bin 按上面三条检查命令通过。两槽起始 0x20000、0x420000，各余 3946912 B（测试）或 3980080 B（正式）|
|早期采集|FAIL|B|build-test/before.log 缺 FIRST_WRITE_PASS，full.log 从模式 4 开始，不能作为完整序列。after.log、resume.log 分别有上电成功标记。retry.log 的串口复位因非 POWERON 被拒绝。改为先打开串口再复位，重新配对采集|
|设备自动化与严格日志检查|PASS|B|C 第 65、130、196、262、279–282 行依次为 FIRST_WRITE_PASS、模式 0/2/4、TYPE_PASS、LENGTH_PASS、ALL PASS、POWER_CYCLE_REQUIRED。单日志及 C、P 双日志检查均通过|
|正式启动|PASS|B|build/device.log 实测 mode=0 state=1，NETWORK_STANDBY，扫描与 Beacon 关闭。240 MHz 加密写入限频提示为运行期 SDK 警告|

### 自动化明细（B，证据 C 及 tests/device.c 对应断言）

|项目|状态|预期与实际|
|---|---|---|
|硬件、PSRAM|PASS|run_tests 核对型号、容量、内部与外部可用堆和低水位，C 第 129 行外部空闲 8386272 B|
|配置初始化及首次默认写入失败|PASS|test_nvs_init_errors 模拟无空闲页、版本过新。首次无键时模拟 NOT_ENOUGH_SPACE，C 第 61–65 行降级，读取和导出失效、门控关闭、无成功事件。显式恢复后同步且保留启动错误，重启正常待命|
|Schema、国家码|PASS|test_schema、test_countries 核对默认值、字段元数据、249 个码与三种环境选择，两个 Country IE 槽均符合契约|
|POSIX TZ、夏令时|PASS|test_preferences、test_transition_times 验证非法输入、冬夏换算和扩展切换边界，C 第 195 行|
|导入导出、v1/v2|PASS|run_tests、test_preferences 验证迁移默认值、v2 往返、尾随空格、跨重启恢复|
|重载分类|PASS|test_failed_reload 验证缺失 CONFIG_MISSING、非法 CONFIG_INVALID、不支持 CONFIG_UNSUPPORTED、版本 CONFIG_SCHEMA_MISMATCH、访问错误 CONFIG_IO_FAILED，失效后无法读旧值，显式恢复成功|
|真实类型、长度异常|PASS|test_malformed 实写 u32 12345 和 3072 个 X 加 NUL，分别返回 TYPE_MISMATCH 和 INVALID_LENGTH，均为 CONFIG_INVALID。复读原值未变，逐次恢复并检查同步。C 第 279–280 行|
|写入及回滚|PASS|test_failed_save 两轮各五例，重开读取 A、A、B、B、A。首次写入或提交失败后成功回滚，回滚写入或提交失败后同步不确定，成功加载、保存或恢复后清除错误|
|RF Gate、事件队列|PASS|C 两组 confirmed=0/1。失败保留门控及 RAM，无成功通知；成功保存仅一次通知。重载失败要求确认，软件重启清除确认|
|基础健康监控|PASS|C 各启动阶段均输出堆、任务、栈和队列，lost=0。正式版 build/health.log 在 61886 ms 再次输出，queue=0 lost=0|

### 实机断电（B，硬件同上）

**PASS**。C 第 282 行前通过公共 API 保存并重新加载 PR1-C5-POWER-GB，区域 GB，UTC0，NETWORK_STANDBY，Beacon 自动启动关闭，RF Gate 开启。操作人明确确认已完全断电并重新接回。2026-12-15 01:22:31.747 +08:00 为 COM6 重连时间，非精确电源边沿。P 记录 reset=1、POWER_CYCLE_PASS。固件按编码后的全部字段比较，确认 CONFIG_READY、同步有效、门控要求确认且扫描和发射均关闭。已恢复测试默认值并清除检查点。

- C SHA-256 为 7BB61EA174F93FB71C28075AC30BC2D8FD84BCC4029593B796FE3CAB6F40D9F2。
- P SHA-256 为 E56CD23611E0ED9697B5FBEAF815DF173260A1A5BCBA7368801EBA7599B4D0AF。

### 边界

ESP-IDF v5.5.4 的 nvs_set_str 在 writeItem 中实际写入，有效句柄上的 nvs_commit 为 no-op。包装器拦截 API 并合成返回错误，未拦截的写入真实发生。NOT RUN 项包括真实 Flash 驱动故障、写入期间断电或复位的原子性、长期耐久性和 OTA 切换。本次物理断电发生在保存成功后。PR1 未实现无线扫描、Beacon 发射、Web 管理或历史数据写入。
