# PR3 验证记录

2026-12-16，基线 e92e05f49c152a3bf27281e11e5736eca93d31c3。ESP-IDF v5.5.4，目标 esp32c5。正式、PR1/2 测试、无 CSI 测试和两个历史测试入口均使用原分区表。镜像大小、SHA-256 及两个 OTA 槽余量见 [layout.txt](evidence/pr3/layout.txt)。无 CSI 复用 build/no-csi-sdkconfig，确认 CONFIG_ESP_WIFI_CSI_ENABLED 关闭。未修改 sdkconfig.defaults。检查了本地 v5.5.4 esp_flash_api.c 的内部缓冲判定、显式 PSRAM 分配模式与 40 MHz Quad 设置。没有据此假定擦写期间射频无停顿。

## 复现

在 IDF 环境分别使用独立构建目录。Windows 主机 C 测试使用 Visual Studio 18 Build Tools x64 开发环境和 AddressSanitizer。工具不需要在线服务。

```sh
python tests/check_history.py
python tests/check_parsers.py
idf.py -B build-pr2 -DSDKCONFIG=build-pr2/sdkconfig -DPROBE_TEST=OFF build
idf.py -B build-pr2-test -DSDKCONFIG=build-pr2-test/sdkconfig -DPROBE_TEST=ON -DPROBE_SOAK=OFF build
idf.py -B build-pr2-no-csi -DSDKCONFIG=build/no-csi-sdkconfig -DPROBE_TEST=ON build
idf.py -B build-pr2-soak -DSDKCONFIG=build-pr2-soak/sdkconfig -DPROBE_TEST=OFF -DPROBE_HISTORY_TEST=ON build
idf.py -B build-pr3-verify -DSDKCONFIG=build-pr3-verify/sdkconfig -DPROBE_TEST=OFF -DPROBE_HISTORY_TEST=ON -DPROBE_HISTORY_VERIFY=ON build
python tests/check_layout.py build-pr2
python tests/check_history_device.py docs/evidence/pr3/soak.log
python tools/history_decode.py --log docs/evidence/pr3/soak.log
```

**硬件测试入口会写入实际 history 分区。** 限已备份、可擦除的隔离测试板，不能在用户数据上运行。history_device 使用 pr3_test 命名空间，需空白分区或上次隔离压力测试留下的已启用配置。测试完成后再运行 history_verify。原有回归使用 probe_test。实测 COM6 为 ESP32-C5HR8 v1.2，48 MHz，16 MiB Flash，8 MiB PSRAM，原生 USB Serial/JTAG。未据此推断模组丝印或天线型号。已备份全片，首次读取的分区表与构建一致，history 8257536 字节全 FF。另一块板没有烧录。

## 主机 PASS

[输出](evidence/pr3/host.txt) 对实际 C 编解码器、缓存、合并、控制日志和分区算法运行。NOR 替身仅允许 1 写至 0，检查页边界，注入读失败、编程中断、提交标志中断、擦除失败和读回失败。逐项比较重挂载后的 ID、序号、值、缺失区间和替代项。独立模型用固定宽度 ED、12 KiB 配额，核对 10020 次追加、15 次重新挂载。还覆盖 CRC、未知版本、异常长度、未知分区、尾损坏、中间损坏、最新记录清理、保护区间、控制槽轮换、ACK 乱序、慢读者、过滤、软硬配额、预留、限写、时间回拨、分阶段丢失和聚合数值。

12 类合成事件分别测试无压缩和按收益压缩。独立 Python 解码器对比 HR3、CBOR、JSON Lines 与 CSV 的逐条内容。配置 v1–v5 迁移和全部预设往返通过，字段上界 6281 B 含 NUL，小于 8192 B。解析器回归每个解析器 100000 个精确长度输入。故障注入不能替代真实物理断电。

## C5 连续压力测试 PASS

[原始日志](evidence/pr3/soak.log) 对应 0.3.0 长测构建，ELF 前缀 232f7f74c。之前的 64 KiB 压测过早淘汰源段，初次 256 KiB 测试中反向过滤遍历出现缓存丢失。调整为按跨度切段、近期 ID 提示、占用段目录和有限分页后从头运行。最终长测使用已经包含前两次试验记录的同一隔离代次。窗口 2 秒，提交周期 1 秒，256 KiB 逻辑配额，过期后按最旧顺序淘汰，10 秒后合并跨度不超过 20 秒的旧统计。限制普通状态速率，采集 BLE 详情和 ED。10 秒处暂停、flush 并恢复。每 5 秒反向查询并轮换四种导出格式。

|实测项|结果|
|---|---|
|连续运行|1810 秒，最高 ID 17943 → 48934，共 30991 次提交含 1521 次降采样。停采后 flush 到 48959，软件重启代次和最高 ID 一致，关闭记录后读到 48957|
|收件及质量|Wi-Fi 47499、BLE 48361、ED 3620。904 个综合窗口中 94 个不完整。统计、信道、BLE 的订阅、缓存、写入丢失均为 0。匹配序号的 287 次比较核对 Wi-Fi 接收数及窗口起点|
|字节与寿命|原记录计费 4623448 B，平均 156.89 B/条，含对齐和提交开销。编程 4787637 B，均速 2645 B/s，峰值约 7210 B/s，累计擦除 8785920 B。256 KiB 按原记录速率约 102 秒，7996 KiB 同负载约 53 分钟，未计段尾、保护和降采样收益，不能当作保证|
|内存|历史分配统计 1954640 B，缓存峰值 79488 B。内部堆最低 56384 B，PSRAM 最低 5100564 B。历史、解析、调度任务最小剩余栈分别为 4156、4456、2744 B|
|独立解码|记录 18008 的 HR3 共 289 B，原体 1441 B，Wi-Fi received=43，UTC 缺失。导出回调累计 216167 B|

## C5 集成对照 PASS

[对照日志](evidence/pr3/verify.log) 使用长测后新增的订阅替换、游标绑定、软配额、限写检查和分段 flush 代码。此版未重复完整 1810 秒。两阶段各采集 30 秒。关闭记录时 14 窗、1 窗不完整，Wi-Fi 有效监听 13.446 秒，双频 566/55 帧，BLE 635，ED 56。开启时 15 窗、0 窗不完整，监听 14.132 秒，双频 763/70，BLE 758，ED 60。信号环境未受控，不能由此推断开关记录改善质量。快速读者均无丢弃，故意阻塞的独立读者分别丢弃 696 和 761 条。内部空闲均为 60600 B，外部空闲 6194572 / 5131912 B。历史分配 1954888 B，474 槽。94 条统计中 85 条合并多窗。

关闭记录后遍历 2461 条，模拟两个客户端累计 ACK。重启验证 ID 49409 的保护及 ACK，保护中清理跳过，解除后预览和清理一致，续读返回对应缺口。这里仅验证本机 ACK 语义，未连接外部持久化客户端。


## PR1 / PR2 目标回归

首次运行在模式 4 后触发 [栈保护](evidence/pr3/stack-failure.log)。将健康周期配置读取放入单独函数，同时让偏好测试复用 PSRAM 快照。主任务仍为 16384 B。重新编译正式、测试、无 CSI 镜像，复跑测试镜像，见 [原始记录](evidence/pr3/regression.log) 和 [检查输出](evidence/pr3/monitor.txt)。使用 `python tests/check_monitor.py docs/evidence/pr3/regression.log --review3`。目标端最大文本计算 6281 B，实际 NVS Blob 往返 5236 B。启动模式、RF Gate、NVS 故障、解析器、仲裁、测量、超时取消、异步应用、回滚、两个外部订阅者同时在线时的读者替换、RAM 缓存和隐私清理通过。回归到 POWER_CYCLE_REQUIRED 为止。

## 边界与未验证项

* NOT RUN 真正物理断电、写擦期间拔电、冷热循环、长期磨损、所有容量组合的实机测试。C5 软件重启、USB 复位和内存后端注入分别记录。无 CSI 仅构建及分区检查。
* BLOCKED 本次没有独立的 802.15.4 MAC 发射源，收到 ED 样本不能证明 MAC 收帧。没有外部持久化客户端、可信 RTC/NTP 授时或原始空口帧验证。
* [优化前的压力日志](evidence/pr3/pressure-before.log) 保留反向过滤导致的信道缓存丢失。最终长测验证了优化后的该工作负载。其他策略，尤其高频 IQ、混合大量受保护段或长时间擦除，仍可能丢失。每段最多 32 条，实际可利用容量受记录大小和分组影响。仅一级降采样，不能合并不连续段。未启动新会话时不能按离线时长推断跨重启过期。PSRAM 数据及运行诊断断电丢失。
* 版本差异按测试范围区分。长测后完成的接口与事务调整由主机和短时实机覆盖。主栈修复后复跑 PR1/2 和构建，未再次跑满 1810 秒。


测试结束后再次按芯片身份和 HM3 代次核对目标，清空起初为全 FF 的测试 history 区，写回原 ota_0 4 MiB 备份，esptool 哈希校验通过。板上恢复 0.2.0 原应用。未整区恢复或擦除 NVS，测试命名空间内仍可能有测试状态。原始备份仅留在本机忽略目录，未加入仓库。
