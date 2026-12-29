# ESP32-C5-RF-Probe Server

集中式多探针无线监测、历史归档、全套频谱/选道/国家码/多协议分析、实时告警与主动反控服务器端。

## 快速启动

```bash
# 1. 安装依赖
pip install -r server/requirements.txt

# 2. 启动服务（默认监听 0.0.0.0:9010）
python -m server.main
# 或使用 uvicorn：
uvicorn server.main:app --host 0.0.0.0 --port 9010
```

启动后访问：`http://127.0.0.1:9010`（纯自包含前端，无需外网/CDN）。

## 常用环境变量

| 环境变量 | 默认值 | 说明 |
|---|---|---|
| `PROBE_SERVER_HOST` | `0.0.0.0` | 监听地址 |
| `PROBE_SERVER_PORT` | `9010` | HTTP(S) 监听端口 |
| `PROBE_SERVER_DB` | `server/data/probe_server.sqlite` | SQLite WAL 数据库路径 |
| `PROBE_ARCHIVE_TOKEN` | *(空)* | 探针上报 Bearer Token（对应固件 `target.token`） |
| `PROBE_ADMIN_TOKEN` | *(空)* | Web 管理与 API 鉴权令牌（留空则局域网免登录） |
| `PROBE_UDP_ENABLED` | `true` | 是否启用 UDP 状态数据报监听 |
| `PROBE_MQTT_ENABLED` | `false` | 是否启用 MQTT/MQTTS 订阅器 |
| `PROBE_MQTT_HOST` / `PROBE_MQTT_PORT` | `127.0.0.1` / `8883` | MQTT Broker 地址与端口 |
| `PROBE_MQTT_SUBSCRIPTIONS` | `[]` | JSON 数组：`[{"device":"aabbccddeeff","client":0,"topic":"probe/up","ack_topic":"probe/ack"}]` |
| `PROBE_TLS_CERT` / `PROBE_TLS_KEY` | *(空)* | 启用 HTTPS 时的证书与私钥路径 |
| `PROBE_RETENTION_DAYS` / `PROBE_MAX_DB_MB` | `30` / `2048` | 数据自动保留天数与库容量上限 |

## 固件对接配置示例

在探针配置中将主目标指向服务器：
- `target.url = "http://<服务器IP>:9010"`（开启 `reporting.ack_mode = 1` 时需配置 HTTPS 或 MQTTS）
- `reporting.push = 1`、`reporting.history = 1`
- 如需定期连网集中上报：设置 `net.policy = 2`（`time-slice`），按需调整 `net.offline_s` 与 `net.window_s`。

## 运行自动化测试

```bash
python -m pytest tests/server/ -v
```
