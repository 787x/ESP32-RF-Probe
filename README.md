# ESP32-C5 RF Probe · PR1

固件 0.1.0，ESP-IDF v5.5.4。当前只有基础服务。启动后通过 USB Serial/JTAG 输出诊断，未提供控制台命令、网络管理、扫描、历史写入或射频发射。

## 构建和烧录

安装 ESP-IDF v5.5.4 的 esp32c5 工具和 Python 环境，打开已执行 export 的 ESP-IDF 终端。使用全新工作区，或检查本地 sdkconfig 是否覆盖默认值。根 CMake 固定 esp32c5，使用最小组件集。

```sh
idf.py -DPROBE_TEST=OFF build
idf.py size
python tests/check_layout.py
idf.py -p COM6 flash monitor
```

COM6 是本次实测端口，请按实际连接替换。使用原生 USB Serial/JTAG，串口监视器可用 Ctrl+] 退出。不同板卡的 UART 桥不一定连到该接口。首次从其他分区布局迁入前先备份所有 Flash，确认目标容量及数据迁移方案。若旧数据占用新 NVS 区，在确认可以丢弃后才擦除 0x9000 起的 0x14000 字节。正常升级不要擦除 NVS。完整 flash 会重写 OTA 元数据，PR1 从 ota_0 启动。

本次 esptool 识别 ESP32-C5HR8 v1.2、48 MHz 晶振、外置 16 MiB Flash、封装内 8 MiB PSRAM。无法仅凭芯片 ID 确定模组丝印、天线或开发板原理图。C5 的 Kconfig.spiram 仅列出 Quad，选用 40 MHz、自检、显式 MALLOC_CAP_SPIRAM 分配。Flash 使用 DIO 80 MHz。采用 IDF 默认单核 240 MHz、FreeRTOS 100 Hz、主任务栈 8192 B。缺少 PSRAM 时允许继续诊断，硬件检查将报告降级。Bootloader 无法引导的小容量 Flash 不能依赖应用层检查兜底。

## 16 MiB 分区

分区表位于 0x8000，范围采用左闭右开。启动加载器从 0x2000 开始。

|分区|起始|结束|容量|
|---|---|---|---|
|nvs|0x9000|0x1d000|80 KiB|
|otadata|0x1d000|0x1f000|8 KiB|
|phy_init|0x1f000|0x20000|4 KiB|
|ota_0|0x20000|0x420000|4 MiB|
|ota_1|0x420000|0x820000|4 MiB|
|history|0x820000|0x1000000|8064 KiB|

两个应用槽按 64 KiB 对齐，不设 factory。Web 静态资源计划随应用升级，未来构建需保证整体可放入任一槽。PHY 区预留，当前不加载独立 PHY 数据。history 是自定义数据子类型 0x40，未格式化，可能含旧数据，PR3 应验证记录完整性。PSRAM 断电丢失。

## 配置与启动

公共头文件位于 components/probe/include。应用仅调用一次 probe_start，依次检测硬件、加载配置、建立事件队列、设置时区与日志、选择模式。probe_info 报告本次启动快照和实时资源，stack_free 是调用任务的历史最小剩余栈字节数，chip.revision 以主版本乘 100 加次版本表示。probe_capability 区分开启、关闭、硬件缺失、未编入、暂不可用。健康日志可因日志等级关闭。驱动未初始化，不依据配置推断无线运行状态。

|system.mode|行为|
|---|---|
|0 NETWORK_STANDBY|默认 STANDBY，管理服务未实现|
|1 MONITOR_AUTO|MODE_UNAVAILABLE|
|2 MANUAL|MANUAL_IDLE|
|3 SCHEDULED|MODE_UNAVAILABLE|
|4 BEACON_AUTO|MODE_UNAVAILABLE|

状态值依次为 INITIALIZING=0、STANDBY=1、MANUAL_IDLE=2、MODE_UNAVAILABLE=3、DEGRADED=4。硬件或配置错误时保留错误码和诊断，不自动擦除损坏或高版本 NVS。

- probe_get 复制完整快照，调用者修改副本后用 probe_validate 和 probe_save。保存使用互斥锁和一个 NVS 字符串 probe/snapshot，先验证，提交成功再替换内存快照。并发完整写入以最后一次成功为准。probe_load 重新读取，probe_restore 写回默认值。启动策略、日志等级、时区和健康周期在下次重启统一生效。配置读取和 RF Gate 查询立即使用最新提交值。
- probe_export / probe_import 使用 NUL 结尾、LF 分行的 key=value 文本，最大 3072 字节含终止符。导入是整份替换，缺失可选字段回到默认值。version 必填，v1 不含 system.health_s，加载迁移到 v2，下次保存落盘。拒绝未知键、重复键和未知版本。数值为无符号十进制，开关用 0 或 1。仅导出 config.c 字段表列出的非敏感信息。probe_encode / probe_decode 可离线校验。
- system.name 为 1–32 字节，时区支持 UTC0、CST-8、JST-9。日志等级 0–4，默认 3。健康周期 5–3600 秒，默认 60。region.country 支持 00（未指定）、CN、US、JP，只存偏好，不能据此授权任何信道。当前禁止改变无线信道等预留参数。各组默认值和范围见 probe_defaults 与 fields，FUTURE 和 FLAG 仅接受默认值，合法但未实现的变更返回 ESP_ERR_NOT_SUPPORTED。
- beacon_test.enabled 固定关闭，auto_start 默认 0，rf_gate 默认 1。probe_gate_required 查询是否还需本次确认，probe_gate_confirm 只在 RAM 标记确认。关闭 Gate 跨重启保留，无额外解锁。count 为 0–2，每个 profiles[0] 或 profiles[1] 独立保存 ssid（1–32 字节）和 country_ie（三字节国家与环境前缀，如 JP 加空格、CNI、USO）。不含信道三元组，完整帧留到 PR5。此字段不写入设备监管区域。
- probe_subscribe 在主任务分发前注册，最多 6 个监听器。任务上下文调用 probe_publish，16 项队列满时返回 ESP_ERR_TIMEOUT 并累计丢弃数。主任务 probe_dispatch 同步调用监听器，监听器应快速返回。配置已提交后通知失败不撤销提交。probe_record_meta_t 是内存元数据，不直接用作磁盘布局。

最小导入示例（恢复其余默认值）：

```ini
version=2
system.name=lab-c5
system.mode=2
system.timezone=CST-8
```

## 实机回归

```sh
idf.py -B build-test -DPROBE_TEST=ON build
idf.py -B build-test -p COM6 flash monitor
```

测试写入独立命名空间 probe_test，正常从默认值开始，自动软件重启两次。检查 PASS mode 0、2、4 和 ALL PASS，结束时恢复测试默认值。覆盖 NVS、版本迁移、非法输入、事件、能力、内存、启动和 RF Gate。中途复位可能从已保存阶段继续。测试完成后使用上方 OFF 构建并重新烧录正式版。测试开关保存在 CMake 缓存，建议隔离构建目录。主机检查脚本读取实际生成的分区二进制与应用大小。软件复位不能替代物理断电、写入期间掉电、长期运行或 OTA 切换验证。
