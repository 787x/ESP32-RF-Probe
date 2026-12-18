> 当前分支为 0.5.0-rc2 开发快照。下文的镜像、测试证据与限制均对应 rc1。rc2 新增 5 GHz 候选信道 36、40、44、48，尚未完成独立空口验证、最终长测和发布验收。降回 rc1 前请先导出列表并移除 5 GHz 项。

# 0.5.0-rc1 发布说明

本版本供隔离测试和验收。尚未发布远程 Release 或正式标签。使用 ESP32-C5、ESP-IDF v5.5.4，维持 RP1、v9、HR3/HM3 和现有 16 MiB 分区布局。新增 32 项实验列表、离线帧预览与独立检查工具、实验状态与受控运行、设置备份、任务编辑和资源诊断。详见 [使用指南](USER_GUIDE.md)、[架构](PR5_ARCHITECTURE.md) 与 [验证状态](PR5_VALIDATION.md)。

## 从源码构建

激活仓库对应的 v5.5.4 工具环境，在干净的构建目录执行。CMake 固定目标为 esp32c5，不沿用测试目录的开关。

```powershell
idf.py -B build-p5release -DSDKCONFIG=build-p5release/sdkconfig build
python tests/check_layout.py build-p5release
python tools/package_release.py build-p5release
```

构建脚本读取 sdkconfig.defaults。打包器核对项目、SDK、目标、回滚和 CSI 选项、测试开关、应用版本、内置页面和分区，输出 build-p5release/rf-probe-c5-0.5.0-rc1.zip，并回读校验。固件构建时间等元数据可能导致重新编译的哈希变化。以下哈希只对应本次实际产物。

| 文件 | 字节 | SHA-256 |
|---|---:|---|
| bootloader/bootloader.bin | 22256 | `4d60d4f3d3c30e03805c408c6d8334d1db91c606b3a4e2ce994016c2b7261ff7` |
| partition_table/partition-table.bin | 3072 | `9d6d491bf7843130abba77bdf68596db60f171156a4c7139b6ab0fd847465b54` |
| ota_data_initial.bin | 8192 | `7d2c7ac4888bfd75cd5f56e8d61f69595121183afc81556c876732fd3782c62f` |
| rf_probe.bin | 2029824 | `b59c622a0ae60327aa8a546092a8be6aeba350e38eefd52a10531ad0ce45519f` |
| rf-probe-c5-0.5.0-rc1.zip | 1210359 | `e5f306dd7f1c2cb3495f1ad5944fc9f671657aafcff075f64a57c3245edaca11` |

## 首次安装

仅用于已核对容量、分区、安全启动与加密状态的空白板。使用 `Get-FileHash` 核对 ZIP 和包内 SHA256SUMS。在解压目录使用以下命令，按实际 USB 端口替换 COM6。

```powershell
python -m esptool --chip esp32c5 -p COM6 write_flash "@flash_args"
```

flash_args 使用 DIO、80 MHz、16 MB。bootloader 在 0x2000，分区表在 0x8000，OTA 初始选择信息在 0x1d000，首个应用在 0x20000。另一应用槽在 0x420000。每槽 4,194,304 字节，当前应用剩余 2,164,480 字节。NVS 在 0x9000（80 KiB），history 在 0x820000（8,064 KiB）。禁止在已部署设备上重置 OTA 选择信息或盲刷整套首装镜像。

## OTA、回滚与恢复

1. 维护前停止监测及实验，执行 flush，保存设置、历史和需要的凭据。保留旧应用、bootloader、分区表和受保护的原板 Flash 备份。首次安装旧版 bootloader 未启用回滚时，普通应用 OTA 无法补齐回滚能力。确认旧板匹配且允许覆盖时，使用相应工程的 `idf.py -B build-p5release -p COM6 bootloader-flash` 单独维护引导程序，保持稳定供电，事先验证恢复通道。
2. 仅上传 rf_probe.bin。在“固件升级”选文件或运行 `python tools/probe.py COM6 --install build-p5release/rf_probe.bin`。检查上传、校验与选槽结果，成功后执行 `python tools/probe.py COM6 reboot`。上传会覆盖非运行槽。超时后先查任务和 OTA 会话，不要假定操作未执行。SHA-256 只能验证完整性，不能替代可信签名。
3. 等待设备完成首次校验，查询 status 中的 firmware、slot、otaState、configState、generation、ACK 和索引状态。otaState 为 1 时仍在验证，2 表示已确认。首次验证失败时，需要支持回滚的 bootloader 和有效旧槽。新版本在首次验证期间禁止主动配置写入和实验启动。可通过 USB 检查降级原因。不要通过擦除 NVS 或 history 掩盖加载错误。
4. **主动降级有额外限制。** PR4 将 beacon_test.enabled 视为保留字段，PR5 保存为 1 后即使仍为 v9，PR4 也可能拒绝加载。降级前在 PR5 停止实验、将 enabled 与 auto_start 设为 0，退出 BEACON_AUTO，保存并核对，另行导出列表。PR4 不识别 lab1，也不会同步对新增列表的修改。HR3 的实验状态阶段码在旧客户端中可能显示为未知。PR3 无法直接使用 v9。

## 限制

- 仅有 2.4 GHz 受限候选路径。未完成屏蔽实验与独立接收，5 GHz 发射未开放。不能以预览或驱动接受次数推断可用距离、空口内容或发送率。
- 运行仅限无冲突空闲边界，一次一个配置。无线管理与实验互斥，USB 保留。低内存时远程普通命令可能返回 busy，应等待空闲或改用 USB。近期实验状态在 RAM，历史只记录可用订阅收到的起止事件。
- 配置包恢复逐对象进行，需独立保管身份与凭据。真实网络归档、物理掉电、专用信号源以及其他尚未覆盖项目以验证表为准。
