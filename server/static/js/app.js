// Main SPA entry point, navigation, WebSocket live updates, and event delegation

import { api, buildQuery, getToken, setToken } from "./api.js";
import { downloadText } from "./utils.js";
import {
  exportCountryStats, renderWifiAnalyzer, runWifiSummary, wifiState,
} from "./views/wifi_analyzer.js";
import {
  loadBle, loadCsi, loadIeee, protoState, renderBleView, renderCsiView, renderIeeeView,
} from "./views/protocol_views.js";
import {
  mgmtState, renderAlertsView, renderDashboard, renderDataView, renderDevicesView,
} from "./views/management_views.js";

const state = {
  page: "dashboard",
  devices: [],
  ws: null,
};

function toast(msg) {
  const el = document.getElementById("toast");
  el.textContent = msg;
  el.classList.remove("hidden");
  clearTimeout(toast._t);
  toast._t = setTimeout(() => el.classList.add("hidden"), 3200);
}

const PAGE_TITLES = {
  dashboard: "全局总览",
  wifi: "Wi-Fi 频谱、选道与国家码分析",
  ble: "BLE 广播历史分析",
  ieee: "IEEE 802.15.4 & 能量检测 (ED)",
  csi: "CSI 信道状态信息专项分析",
  devices: "探针管理与主动反控",
  alerts: "实时告警中心",
  data: "数据保留、检索与流式导出",
};

function render() {
  const root = document.getElementById("app");
  const heading = document.getElementById("heading");
  if (heading) heading.textContent = PAGE_TITLES[state.page] || "无线监测中心";
  document.querySelectorAll("#mainNav button").forEach(b => {
    b.classList.toggle("on", b.dataset.page === state.page);
  });
  const openCount = mgmtState.alerts.items.filter(a => a.status === "open").length;
  const badge = document.getElementById("alertBadge");
  badge.textContent = String(openCount);
  badge.classList.toggle("hidden", openCount === 0);

  if (state.page === "dashboard") {
    root.innerHTML = renderDashboard(state.devices, mgmtState.storage, mgmtState.alerts);
  } else if (state.page === "wifi") {
    root.innerHTML = renderWifiAnalyzer(state.devices);
  } else if (state.page === "ble") {
    root.innerHTML = renderBleView(state.devices);
  } else if (state.page === "ieee") {
    root.innerHTML = renderIeeeView(state.devices);
  } else if (state.page === "csi") {
    root.innerHTML = renderCsiView(state.devices);
  } else if (state.page === "devices") {
    root.innerHTML = renderDevicesView(state.devices);
  } else if (state.page === "alerts") {
    root.innerHTML = renderAlertsView();
  } else if (state.page === "data") {
    root.innerHTML = renderDataView(state.devices);
  }
}

async function refreshCore() {
  try {
    const [devs, st, al, rl] = await Promise.all([
      api("/api/v1/devices"),
      api("/api/v1/storage/stats"),
      api("/api/v1/alerts?limit=100"),
      api("/api/v1/alerts/rules"),
    ]);
    state.devices = devs.devices || [];
    mgmtState.storage = st;
    mgmtState.alerts = al;
    mgmtState.rules = rl.rules || [];
    if (mgmtState.selectedDevice) await loadDeviceDetail(mgmtState.selectedDevice);
    render();
  } catch (err) {
    toast(err.message);
  }
}

async function loadDeviceDetail(devId) {
  mgmtState.selectedDevice = devId;
  const [detail, cmds] = await Promise.all([
    api("/api/v1/devices/" + encodeURIComponent(devId)),
    api("/api/v1/devices/" + encodeURIComponent(devId) + "/commands"),
  ]);
  mgmtState.deviceDetail = detail;
  mgmtState.commands = cmds.items || [];
}

async function searchRecords() {
  const f = mgmtState.recordFilter;
  mgmtState.records = await api("/api/v1/storage/records" + buildQuery({ ...f, limit: 100 }));
  render();
}

function connectWs() {
  const proto = location.protocol === "https:" ? "wss:" : "ws:";
  const tok = getToken();
  const url = `${proto}//${location.host}/ws/live${tok ? "?token=" + encodeURIComponent(tok) : ""}`;
  const dot = document.getElementById("wsDot");
  const wsText = document.getElementById("wsText");
  try {
    const ws = new WebSocket(url);
    state.ws = ws;
    ws.onopen = () => { dot.classList.add("ok"); if (wsText) wsText.textContent = "实时推送已连接"; };
    ws.onclose = () => {
      dot.classList.remove("ok");
      if (wsText) wsText.textContent = "重连中…";
      setTimeout(connectWs, 4000);
    };
    ws.onmessage = (ev) => {
      try {
        const msg = JSON.parse(ev.data);
        if (msg.event === "alert") {
          toast("新告警：" + msg.data.title);
          refreshCore();
        } else if (msg.event === "commands_flushed") {
          toast(`探针 ${msg.data.device_id} 联网窗口已自动执行 ${msg.data.items.length} 条排队指令`);
          refreshCore();
        }
      } catch {}
    };
  } catch {}
}

// Mobile sidebar drawer toggle
document.getElementById("menu")?.addEventListener("click", () => {
  document.getElementById("side")?.classList.toggle("open");
});

// Navigation
document.getElementById("mainNav").addEventListener("click", async (e) => {
  const btn = e.target.closest("button[data-page]");
  if (!btn) return;
  document.getElementById("side")?.classList.remove("open");
  state.page = btn.dataset.page;
  render();
  if (state.page === "wifi" && !wifiState.spectrum) await runWifiSummary(render);
  if (state.page === "ble" && !protoState.ble) await loadBle(render);
  if (state.page === "ieee" && !protoState.ieee) await loadIeee(render);
  if (state.page === "csi" && !protoState.csi) await loadCsi(render);
  if (state.page === "devices" && state.devices.length && !mgmtState.selectedDevice) {
    await loadDeviceDetail(state.devices[0].device_id);
    render();
  }
  if (state.page === "data" && !mgmtState.records.items.length) await searchRecords();
});

document.getElementById("btnToken").addEventListener("click", () => {
  const val = prompt("请输入服务端管理令牌 (PROBE_ADMIN_TOKEN)，留空表示清除：", getToken());
  if (val !== null) {
    setToken(val);
    toast("令牌已更新");
    refreshCore();
  }
});

// Delegated clicks
document.getElementById("app").addEventListener("click", async (e) => {
  const el = e.target.closest("[data-act]");
  if (!el) return;
  const act = el.dataset.act;
  try {
    if (act === "wifiRun") return await runWifiSummary(render);
    if (act === "wifiExportJson" && wifiState.spectrum) {
      return downloadText("wifi-summary.json", JSON.stringify(wifiState.spectrum, null, 2));
    }
    if (act.startsWith("wTab:")) { wifiState.tab = +act.split(":")[1]; return render(); }
    if (act.startsWith("wBand:")) { wifiState.band = +act.split(":")[1]; return render(); }
    if (act.startsWith("wTimeMode:")) { wifiState.timeMode = act.split(":")[1]; return render(); }
    if (act.startsWith("wCcScope:")) { wifiState.countryScope = act.split(":")[1]; return render(); }
    if (act.startsWith("wCcDist:")) { wifiState.countryDistMode = act.split(":")[1]; return render(); }
    if (act.startsWith("wCcFilter:")) {
      const code = act.split(":")[1];
      wifiState.countryFilter = wifiState.countryFilter === code && !wifiState.countryChFilter ? "" : code;
      wifiState.countryChFilter = 0;
      return render();
    }
    if (act.startsWith("wCcDrill:")) {
      const [, code, ch] = act.split(":");
      wifiState.countryFilter = code;
      wifiState.countryChFilter = +ch;
      return render();
    }
    if (act === "wCcClear") { wifiState.countryFilter = ""; wifiState.countryChFilter = 0; return render(); }
    if (act.startsWith("wCcExport:")) return exportCountryStats(act.split(":")[1], state.devices);

    if (act === "loadBle") return await loadBle(render);
    if (act === "loadIeee") return await loadIeee(render);
    if (act === "loadCsi") return await loadCsi(render);
    if (act.startsWith("csiSel:")) { protoState.csiSelected = +act.split(":")[1]; return render(); }

    if (act.startsWith("openDevice:") || act.startsWith("selectDevice:")) {
      const id = act.split(":")[1];
      state.page = "devices";
      await loadDeviceDetail(id);
      return render();
    }
    if (act.startsWith("rpc:")) {
      const [, id, cmd] = act.split(":");
      const res = await api(`/api/v1/devices/${encodeURIComponent(id)}/command`, {
        method: "POST",
        body: { cmd, params: {}, queue_if_offline: true },
      });
      toast(res.mode === "immediate" ? `命令 ${cmd} 已立即执行` : `探针离线，命令 ${cmd} 已加入联网窗口队列`);
      await loadDeviceDetail(id);
      return render();
    }
    if (act.startsWith("ackAlert:")) {
      await api(`/api/v1/alerts/${act.split(":")[1]}/ack`, { method: "POST" });
      toast("告警已确认");
      return await refreshCore();
    }
    if (act.startsWith("toggleRule:")) {
      const [, id, en] = act.split(":");
      await api(`/api/v1/alerts/rules/${id}`, { method: "PUT", body: { enabled: en === "1" } });
      return await refreshCore();
    }
    if (act === "runCleanup") {
      const r = await api("/api/v1/storage/cleanup", { method: "POST" });
      toast(`清理完成：删除 ${r.deleted_records} 条记录`);
      return await refreshCore();
    }
    if (act === "searchRecords") return await searchRecords();
  } catch (err) {
    toast("操作失败：" + err.message);
  }
});

// Delegated input/change
document.getElementById("app").addEventListener("input", (e) => {
  const t = e.target;
  if (t.dataset.wquery) {
    wifiState.query[t.dataset.wquery] = t.value;
    if (["range", "preset", "weight", "dfs", "width", "boot"].includes(t.dataset.wquery)) render();
  } else if (t.dataset.recf) {
    mgmtState.recordFilter[t.dataset.recf] = t.value;
  }
});

document.getElementById("app").addEventListener("change", (e) => {
  const t = e.target;
  if (t.dataset.act === "wCcSort") { wifiState.countrySort = t.value; render(); }
  if (t.dataset.act === "protoDevice") { protoState.device = t.value; }
});

// Delegated form submits
document.getElementById("app").addEventListener("submit", async (e) => {
  e.preventDefault();
  const form = e.target;
  try {
    if (form.id === "devCfgForm") {
      const id = form.dataset.dev;
      const fd = new FormData(form);
      const body = {
        alias: fd.get("alias"),
        mgmt_url: fd.get("mgmt_url"),
        expected_country: fd.get("expected_country"),
        offline_timeout_s: Number(fd.get("offline_timeout_s") || 300),
      };
      const key = String(fd.get("mgmt_key") || "").trim();
      if (key) body.mgmt_key = key;
      await api(`/api/v1/devices/${encodeURIComponent(id)}`, { method: "PUT", body });
      toast("探针设置已保存");
      await refreshCore();
    } else if (form.id === "policyForm") {
      const fd = new FormData(form);
      await api("/api/v1/storage/policy", {
        method: "PUT",
        body: {
          retention_days: Number(fd.get("retention_days")),
          max_db_mb: Number(fd.get("max_db_mb")),
        },
      });
      toast("数据保留策略已更新");
      await refreshCore();
    }
  } catch (err) {
    toast("保存失败：" + err.message);
  }
});

// Boot
refreshCore();
connectWs();
