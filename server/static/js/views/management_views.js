// Dashboard, Device Management & Active Probe Control, Alerts Center, and Data/Export views

import { api, buildQuery, exportUrl } from "../api.js";
import { REC_NAMES, card, esc, fmtBytes, fmtMac, fmtTimeSec, fmtUs, table } from "../utils.js";

export const mgmtState = {
  selectedDevice: "",
  deviceDetail: null,
  commands: [],
  heartbeats: [],
  alerts: { total: 0, items: [] },
  rules: [],
  storage: null,
  records: { total: 0, items: [] },
  recordFilter: { device_id: "", rec_type: "", channel: "", country: "" },
};

export function renderDashboard(devices, storage, alerts) {
  const online = devices.filter(d => d.online_status === "online").length;
  const openAlerts = alerts.items.filter(a => a.status === "open").length;
  const kpis = `<div class="kpiGrid">` +
    card("接入探针数", `${online} / ${devices.length}`, "当前在线 / 总注册") +
    card("历史归档总量", storage?.total_records ?? 0, `数据库占用 ${fmtBytes(storage?.db_size_bytes || 0)}`) +
    card("未确认告警", openAlerts, `总告警记录 ${alerts.total}`) +
    card("数据保留策略", `${storage?.policy?.retention_days ?? 30} 天`, `容量上限 ${storage?.policy?.max_db_mb ?? 2048} MiB`) +
    `</div>`;

  const devTbl = table(
    ["探针 ID", "别名", "状态", "末次 IP", "已归档记录", "最大 ACK 水位", "待下发指令", "末次活跃", "操作"],
    devices.map(d => [
      { __html: `<span class="mono">${esc(d.device_id)}</span>` },
      d.alias || "—",
      { __html: `<span class="pill ${d.online_status === "online" ? "ok" : "warn"}">${d.online_status === "online" ? "在线" : "离线"}</span>` },
      d.last_ip || "—",
      d.record_count,
      d.max_ack ?? 0,
      d.queued_commands || 0,
      fmtTimeSec(d.last_seen_at),
      { __html: `<button type="button" data-act="openDevice:${esc(d.device_id)}">管理 / 反控</button>` },
    ]),
  );

  const recentAlerts = table(
    ["级别", "探针", "标题", "时间", "状态"],
    alerts.items.slice(0, 8).map(a => [
      { __html: `<span class="pill ${a.severity === "critical" ? "err" : "warn"}">${esc(a.severity)}</span>` },
      a.device_id.slice(-6),
      a.title,
      fmtTimeSec(a.created_at),
      a.status,
    ]),
  );

  return `<div class="card"><h2>全局监测总览</h2>${kpis}</div>` +
    `<div class="card"><h3>探针集群状态</h3>${devTbl}</div>` +
    `<div class="card"><h3>最新告警事件</h3>${recentAlerts}</div>`;
}

export function renderDevicesView(devices) {
  const sel = mgmtState.selectedDevice || devices[0]?.device_id || "";
  const dev = mgmtState.deviceDetail && mgmtState.deviceDetail.device_id === sel ? mgmtState.deviceDetail : devices.find(d => d.device_id === sel);

  const list = `<div class="wBar">` +
    devices.map(d => `<button type="button" class="${d.device_id === sel ? "primary" : ""}" data-act="selectDevice:${esc(d.device_id)}">${esc(d.alias || d.device_id)} (${d.online_status === "online" ? "在线" : "离线"})</button>`).join("") +
    `</div>`;

  if (!dev) return `<div class="card"><h2>探针管理与主动反控</h2><p class="muted">尚无探针上报数据。请将 ESP32-C5 探针的 <code>target.url</code> 指向本服务器地址。</p></div>`;

  const cfgForm = `<form id="devCfgForm" class="grid" data-dev="${esc(dev.device_id)}">` +
    `<label>设备别名<input name="alias" value="${esc(dev.alias || "")}" placeholder="如 3楼会议室探针" /></label>` +
    `<label>管理 URL（反控用）<input name="mgmt_url" value="${esc(dev.mgmt_url || (dev.last_ip ? "http://" + dev.last_ip : ""))}" placeholder="http://192.168.1.50" /></label>` +
    `<label>探针访问密钥 (PROBE_KEY)<input name="mgmt_key" type="password" placeholder="${dev.has_mgmt_key ? "已设置，留空保持不变" : "输入探针 access_key"}" /></label>` +
    `<label>期望国家码（异区告警）<input name="expected_country" value="${esc(dev.expected_country || "")}" placeholder="如 CN / US" maxlength="3" /></label>` +
    `<label>离线告警阈值 (秒)<input name="offline_timeout_s" type="number" value="${dev.offline_timeout_s || 300}" min="10" max="86400" /></label>` +
    `<div style="display:flex;align-items:flex-end"><button type="submit" class="primary">保存探针设置</button></div></form>`;

  const quickRpc = `<div class="wBar">` +
    [["status", "查询实时状态"], ["table", "拉取设备表"], ["start", "启动监测"], ["pause", "暂停监测"], ["resume", "恢复监测"], ["stop", "停止监测"], ["report", "立即上报"], ["flush", "刷盘 History"]]
      .map(([c, l]) => `<button type="button" data-act="rpc:${esc(dev.device_id)}:${c}">${l}</button>`).join("") +
    `</div><p class="muted">若探针当前处于 <code>time-slice</code> 离线采集期，命令将自动进入排队队列，待探针下次联网上报时自动唤醒执行。</p>`;

  const syncTbl = table(
    ["Generation", "Client", "已持久确认水位 (durable_through)", "更新时间"],
    (dev.sync_progress || []).map(p => [p.generation, p.client, p.durable_through, fmtTimeSec(p.updated_at)]),
  );

  const cmdTbl = table(
    ["ID", "命令", "状态", "创建时间", "执行时间", "返回 / 错误"],
    mgmtState.commands.map(c => [
      c.id, c.cmd,
      { __html: `<span class="pill ${c.status === "done" ? "ok" : c.status === "failed" ? "err" : "warn"}">${esc(c.status)}</span>` },
      fmtTimeSec(c.created_at), fmtTimeSec(c.executed_at),
      { __html: `<span class="mono">${esc(c.error_text || JSON.stringify(c.result).slice(0, 120))}</span>` },
    ]),
  );

  return `<div class="card"><h2>探针管理与主动反控</h2>${list}</div>` +
    `<div class="card"><h3>探针参数 · <span class="mono">${esc(dev.device_id)}</span></h3>${cfgForm}</div>` +
    `<div class="card"><h3>远程 RP1 反控指令</h3>${quickRpc}${cmdTbl}</div>` +
    `<div class="card"><h3>可靠同步水位 (RP1 DURABLE PREFIX)</h3>${syncTbl}</div>`;
}

export function renderAlertsView() {
  const alertTbl = table(
    ["ID", "级别", "探针", "类型", "标题", "时间", "状态", "操作"],
    mgmtState.alerts.items.map(a => [
      a.id,
      { __html: `<span class="pill ${a.severity === "critical" ? "err" : "warn"}">${esc(a.severity)}</span>` },
      a.device_id, a.rule_type, a.title, fmtTimeSec(a.created_at), a.status,
      { __html: a.status === "open" ? `<button type="button" data-act="ackAlert:${a.id}">确认</button>` : "已确认" },
    ]),
  );

  const ruleTbl = table(
    ["ID", "规则名", "类型", "适用探针", "参数", "冷却 (s)", "启用", "操作"],
    mgmtState.rules.map(r => [
      r.id, r.name, r.rule_type, r.device_id || "全部",
      { __html: `<span class="mono">${esc(JSON.stringify(r.params))}</span>` },
      r.cooldown_s,
      r.enabled ? "开启" : "关闭",
      { __html: `<button type="button" data-act="toggleRule:${r.id}:${r.enabled ? 0 : 1}">${r.enabled ? "禁用" : "启用"}</button>` },
    ]),
  );

  return `<div class="card"><h2>告警事件流（共 ${mgmtState.alerts.total} 条）</h2>${alertTbl}</div>` +
    `<div class="card"><h3>告警规则配置</h3>${ruleTbl}</div>`;
}

export function renderDataView(devices) {
  const s = mgmtState.storage || {};
  const f = mgmtState.recordFilter;
  const policyForm = `<form id="policyForm" class="wBar">` +
    `<label>保留天数<input name="retention_days" type="number" min="1" max="3650" value="${s.policy?.retention_days ?? 30}" /></label>` +
    `<label>数据库上限 (MiB)<input name="max_db_mb" type="number" min="16" max="1048576" value="${s.policy?.max_db_mb ?? 2048}" /></label>` +
    `<button type="submit" class="primary">更新保留策略</button>` +
    `<button type="button" data-act="runCleanup">立即执行清理</button></form>`;

  const expBar = `<div class="grid">` +
    `<label>探针<select data-recf="device_id"><option value="">全部</option>${devices.map(d => `<option value="${esc(d.device_id)}" ${f.device_id === d.device_id ? "selected" : ""}>${esc(d.alias || d.device_id)}</option>`).join("")}</select></label>` +
    `<label>记录类型<select data-recf="rec_type"><option value="">全部</option>${REC_NAMES.map((n, i) => `<option value="${i}" ${String(f.rec_type) === String(i) ? "selected" : ""}>${i} · ${n}</option>`).join("")}</select></label>` +
    `<label>信道<input data-recf="channel" type="number" value="${esc(f.channel)}" placeholder="留空不限" /></label>` +
    `<label>国家码<input data-recf="country" value="${esc(f.country)}" placeholder="CN / NONE" /></label>` +
    `</div><div class="wBar">` +
    `<button type="button" class="primary" data-act="searchRecords">检索原始记录</button>` +
    `<a href="${esc(exportUrl({ ...f, fmt: "jsonl" }))}" download><button type="button">流式导出 JSONL</button></a>` +
    `<a href="${esc(exportUrl({ ...f, fmt: "csv" }))}" download><button type="button">流式导出 CSV</button></a>` +
    `<a href="${esc(exportUrl({ ...f, fmt: "hr3" }))}" download><button type="button">下载原始 HR3 二进制</button></a>` +
    `</div>`;

  const recTbl = table(
    ["ID", "探针", "类型", "时间", "信道", "RSSI", "标识 / SSID", "国家码"],
    mgmtState.records.items.map(r => [
      r.id, r.device_id.slice(-6), REC_NAMES[r.rec_type] || r.rec_type,
      fmtUs(r.utc_valid ? r.utc_us : r.timestamp_us, !!r.utc_valid),
      r.channel || "—", r.rssi ?? "—",
      (r.identity ? fmtMac(r.identity) : "") + (r.ssid ? ` (${r.ssid})` : "") || "—",
      r.country_code || "—",
    ]),
  );

  return `<div class="card"><h2>数据保留策略与维护</h2><p class="muted">当前占用：${fmtBytes(s.db_size_bytes || 0)} · 总记录：${s.total_records ?? 0} · 心跳：${s.total_heartbeats ?? 0}</p>${policyForm}</div>` +
    `<div class="card"><h3>原始记录检索与分块导出（共匹配 ${mgmtState.records.total} 条）</h3>${expBar}${recTbl}</div>`;
}
