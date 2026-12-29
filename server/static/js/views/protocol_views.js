// Protocol-specific historical analysis views: BLE, IEEE 802.15.4 / ED, and CSI

import { api, buildQuery } from "../api.js";
import { renderCsiSubcarrierSvg } from "../charts/wifi_charts.js";
import { card, esc, fmtMac, fmtUs, table } from "../utils.js";

export const protoState = {
  device: "",
  ble: null,
  ieee: null,
  csi: null,
  csiSelected: 0,
  loading: false,
};

export async function loadBle(render) {
  protoState.loading = true; render();
  try {
    protoState.ble = await api("/api/v1/analytics/ble" + buildQuery({ devices: protoState.device, utc: true }));
  } finally {
    protoState.loading = false; render();
  }
}

export async function loadIeee(render) {
  protoState.loading = true; render();
  try {
    protoState.ieee = await api("/api/v1/analytics/ieee" + buildQuery({ devices: protoState.device, utc: true, bucket: 300 }));
  } finally {
    protoState.loading = false; render();
  }
}

export async function loadCsi(render) {
  protoState.loading = true; render();
  try {
    protoState.csi = await api("/api/v1/analytics/csi" + buildQuery({ devices: protoState.device, utc: true, limit: 200 }));
    protoState.csiSelected = 0;
  } finally {
    protoState.loading = false; render();
  }
}

function deviceBar(devices, act) {
  return `<div class="wBar"><select data-act="protoDevice"><option value="">全部探针</option>` +
    devices.map(d => `<option value="${esc(d.device_id)}" ${protoState.device === d.device_id ? "selected" : ""}>${esc(d.alias || d.device_id)}</option>`).join("") +
    `</select><button type="button" class="primary" data-act="${act}" ${protoState.loading ? "disabled" : ""}>${protoState.loading ? "加载中…" : "刷新分析"}</button></div>`;
}

export function renderBleView(devices) {
  const b = protoState.ble;
  if (!b) return `<div class="card"><h2>BLE 广播历史分析</h2>${deviceBar(devices, "loadBle")}<p class="muted">点击「刷新分析」加载 BLE 历史数据。</p></div>`;
  const kpis = `<div class="kpiGrid">` +
    card("BLE 历史记录数", b.totalRows) +
    card("唯一 BLE 设备", b.uniqueDevices) +
    card("热门厂商 ID", b.topCompanies.slice(0, 3).map(x => `${x.company}(${x.count})`).join(" · ") || "—") +
    `</div>`;
  const tbl = table(
    ["探针", "BLE 地址", "名称", "平均 RSSI", "Min ~ Max", "记录 / 快照", "厂商 ID", "UUIDs", "末次观测"],
    b.devices.map(d => [
      d.probe.slice(-4),
      fmtMac(d.addr),
      d.name || "[无名称]",
      d.avgRssi != null ? d.avgRssi + " dBm" : "—",
      d.minRssi != null ? `${d.minRssi} ~ ${d.maxRssi}` : "—",
      `${d.records} / ${d.snapshots}`,
      d.company != null ? "0x" + d.company.toString(16).padStart(4, "0") : "—",
      d.uuids.slice(0, 3).join(", ") || "—",
      fmtUs(d.last, true),
    ]),
  );
  return `<div class="card"><h2>BLE 广播历史分析</h2>${deviceBar(devices, "loadBle")}${kpis}${tbl}</div>`;
}

export function renderIeeeView(devices) {
  const d = protoState.ieee;
  if (!d) return `<div class="card"><h2>IEEE 802.15.4 与 11–26 信道能量检测 (ED)</h2>${deviceBar(devices, "loadIeee")}<p class="muted">点击「刷新分析」加载 802.15.4 与 ED 历史数据。</p></div>`;
  const kpis = `<div class="kpiGrid">` +
    card("802.15.4 MAC 帧", d.totalFrames) +
    card("ED 能量样本数", d.totalEdSamples) +
    card("检测到的 PAN 数", d.pans.length) +
    `</div>`;
  const chCards = `<div class="chGrid">` + d.channels.map(c => {
    const bg = c.avgDbm != null
      ? `hsl(${Math.max(0, Math.min(160, 160 * (-30 - c.avgDbm) / 70))} 65% 88%)`
      : "#f8fafc";
    return `<div class="chCell" style="background:${bg}"><b>CH ${c.channel}</b><small>${c.freqMhz} MHz</small>` +
      `<div>${c.avgDbm != null ? c.avgDbm + " dBm" : "无 ED"}</div>` +
      `<small>峰值 ${c.maxDbm ?? "—"} · 帧 ${c.frames}</small></div>`;
  }).join("") + `</div>`;
  const panTbl = table(
    ["PAN ID", "帧数", "观测信道", "平均 LQI", "平均 RSSI", "加密帧"],
    d.pans.map(p => [p.pan, p.frames, p.channels.join(", "), p.avgLqi ?? "—", p.avgRssi ?? "—", p.secured]),
  );
  return `<div class="card"><h2>IEEE 802.15.4 与 11–26 信道能量检测 (ED)</h2>${deviceBar(devices, "loadIeee")}${kpis}<h3>11–26 信道能量概览</h3>${chCards}<h3>PAN 统计</h3>${panTbl}</div>`;
}

export function renderCsiView(devices) {
  const c = protoState.csi;
  if (!c) return `<div class="card"><h2>CSI 信道状态信息专项分析</h2>${deviceBar(devices, "loadCsi")}<p class="muted">点击「刷新分析」加载 CSI 历史观测。</p></div>`;
  const sel = c.items[protoState.csiSelected] || c.items[0];
  const chart = sel ? `<h3>子载波幅度图（#${sel.id} · ${fmtMac(sel.src)} · CH ${sel.channel}）</h3>${renderCsiSubcarrierSvg(sel)}` : "";
  const tbl = table(
    ["操作", "ID", "探针", "源 MAC", "信道", "RSSI", "功率平方和", "子载波数", "时间"],
    c.items.map((it, idx) => [
      { __html: `<button type="button" data-act="csiSel:${idx}">${idx === protoState.csiSelected ? "查看中" : "查看波形"}</button>` },
      it.id, it.probe.slice(-4), fmtMac(it.src), it.channel, it.rssi ?? "—", it.sumSquares, it.subcarriers || "仅摘要", fmtUs(it.ts, true),
    ]),
  );
  return `<div class="card"><h2>CSI 信道状态信息专项分析</h2>${deviceBar(devices, "loadCsi")}${chart}${tbl}</div>`;
}
