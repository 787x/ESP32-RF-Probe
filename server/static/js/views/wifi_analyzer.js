// Full Wi-Fi historical analytics view (100% parity with firmware index.html + multi-probe server enhancements)

import { api, buildQuery } from "../api.js";
import {
  REC_NAMES, apColor, card, ccBase, ccEnv, ccName, chFreq, downloadText, esc,
  fmtMac, fmtSec, fmtUs, hexToUtf8, isDfsCh, matchCountryFilter, normCountryFilter,
  quantile, rateBand, table, uniiBand,
} from "../utils.js";
import {
  renderActivityHeatmap, renderCountryBarSvg, renderCountryRssiSvg,
  renderSpectrumSvg, renderTimeSvg,
} from "../charts/wifi_charts.js";

const DEFAULT_CHANNELS_24 = [1,2,3,4,5,6,7,8,9,10,11,12,13];
const DEFAULT_CHANNELS_5 = [36,40,44,48,52,56,60,64,100,104,108,112,116,120,124,128,132,136,140,144,149,153,157,161,165];

export const wifiState = {
  tab: 0, // 0=接入点, 1=信道评级, 2=信道图, 3=时间图, 4=国家码统计
  band: 24,
  timeMode: "rssi",
  countryScope: "band",
  countrySort: "aps",
  countryDistMode: "byCountry",
  countryExpanded: false,
  countryFilter: "",
  countryChFilter: 0,
  query: {
    device: "",
    range: "utc",
    bucket: "3600",
    protocol: "0",
    band: "0",
    channel: "",
    identity: "",
    country: "",
    from: "",
    until: "",
    boot: "",
    preset: "mean",
    weight: "1",
    dfs: "no",
    width: "0",
  },
  spectrum: null,
  loading: false,
  note: "点击「执行历史分析」从服务端数据库加载聚合结果。",
};

function getAllowedChannels(band, devices, dfsMode) {
  const dev = devices.find(d => d.device_id === wifiState.query.device);
  const plan = dev?.channel_plan || {};
  const hasPlan = Object.keys(plan).length > 0;
  const all = band === 24
    ? [1,2,3,4,5,6,7,8,9,10,11,12,13,14]
    : [36,40,44,48,52,56,60,64,100,104,108,112,116,120,124,128,132,136,140,144,149,153,157,161,165,169,173,177];
  if (hasPlan) {
    return all.filter(ch => [4, 5].includes(plan[ch] ?? plan[String(ch)]) && (dfsMode === "yes" || ch < 52 || ch > 144));
  }
  const base = band === 24 ? DEFAULT_CHANNELS_24 : DEFAULT_CHANNELS_5;
  return base.filter(ch => dfsMode === "yes" || ch < 52 || ch > 144);
}

export async function runWifiSummary(render) {
  if (wifiState.loading) return;
  const q = wifiState.query;
  const params = {
    devices: q.device,
    group: "spectrum",
    types: q.identity ? 10 : (normCountryFilter(q.country) ? 2 : 314),
    protocol: +q.protocol || 0,
    band: +q.band || 0,
    channel: +q.channel || 0,
    identity: q.identity.replace(/[:-]/g, "").trim(),
    country: normCountryFilter(q.country),
    utc: q.range !== "all",
    bucket: q.bucket === "auto" ? 3600 : (+q.bucket || 0),
    capacity: 20000,
  };
  const nowMs = Date.now();
  if (q.range === "custom") {
    const s = Date.parse(q.from), e = Date.parse(q.until);
    if (!(s >= 0 && e > s)) {
      wifiState.note = "请填写有效的自定义起止时间";
      render();
      return;
    }
    params.since = s * 1000;
    params.until = e * 1000;
    if (q.bucket === "auto") {
      params.bucket = Math.max(60, Math.min(86400, Math.ceil((e - s) / 1000 / 48)));
    }
  } else if (+q.range > 0) {
    params.since = (nowMs - 1000 * +q.range) * 1000;
    params.until = nowMs * 1000;
    if (q.bucket === "auto") {
      params.bucket = Math.max(60, Math.ceil(+q.range / 48));
    }
  }

  wifiState.loading = true;
  wifiState.note = "正在服务端聚合分析…";
  render();
  try {
    const res = await api("/api/v1/analytics/summary" + buildQuery(params));
    wifiState.spectrum = { query: params, meta: res, rows: res.rows || [] };
    wifiState.query.boot = res.rows?.[0]?.boot || "";
    wifiState.note = `共 ${res.total} 组 · 扫描 ${res.scanned} 条记录 · 桶 ${params.bucket} 秒 · 服务端耗时 ${res.ms} ms · 未分组 ${res.skipped}` +
      (res.overflow ? ` · 达到上限遗漏 ${res.overflow} 条` : "");
  } catch (err) {
    wifiState.note = "分析失败：" + err.message;
  } finally {
    wifiState.loading = false;
    render();
  }
}

function spectrumRows() {
  const sp = wifiState.spectrum;
  if (!sp) return [];
  const cc = normCountryFilter(wifiState.query.country);
  return sp.rows.filter(r =>
    (sp.query.utc || r.boot === wifiState.query.boot) &&
    (!cc || ((r.type === 1 || r.type === 0) && matchCountryFilter(r.country, cc)))
  );
}

function aggregateWifi(bandOverride) {
  const targetBand = bandOverride === undefined ? wifiState.band : bandOverride;
  const aps = new Map(), chAgg = new Map();
  for (const r of spectrumRows().sort((a, b) => a.last - b.last)) {
    if (r.protocol !== 1 || (targetBand && r.band !== targetBand)) continue;
    const ts = r.last / 1000;
    if (r.type === 1 && r.signal && r.primary) {
      const key = [r.device || "", r.boot, r.revision, r.identity].join("/");
      const a = aps.get(key) || {
        probe: r.device || "", points: [], footprints: [], countries: new Set(),
        country: "", count: 0, sum: 0, minRssi: Infinity, maxRssi: -Infinity, changes: 0,
      };
      a.changes += r.changes || 0;
      a.sum += r.signal[0] * r.signal[2];
      a.count += r.signal[0];
      a.minRssi = Math.min(r.signal[1], a.minRssi);
      a.maxRssi = Math.max(r.signal[3], a.maxRssi);
      a.points.push({ ts, bucket: r.bucket, rssi: r.signal[2] });
      a.footprints.push({ primary: r.primary, center0: r.center0 || r.primary, width: r.width || 20, n: r.signal[0], avgRssi: r.signal[2] });
      const rc = String(r.country || "").trim().toUpperCase();
      if (rc) a.countries.add(rc);
      if (r.countries) for (const code of r.countries.split(",")) a.countries.add(code);
      if (r.codesTruncated) a.codesTruncated = true;
      const ssid = hexToUtf8(r.ssid);
      Object.assign(a, {
        primary: r.primary,
        band: r.band || (r.primary <= 14 ? 24 : 5),
        bssid: fmtMac(r.identity),
        ssid: ssid || a.ssid || "",
        hidden: !(ssid || a.ssid),
        width: r.width || 20,
        center0: r.center0 || r.primary,
        sec: r.sec,
        gen: r.gen,
        country: rc || a.country || "",
        bssLoad: r.load?.[2] ?? a.bssLoad,
        stations: r.clients ? Math.round(r.clients[2]) : a.stations,
        avgRssi: Math.round(a.sum / a.count),
      });
      aps.set(key, a);
    }
    if (r.type !== 8 || !r.windows) continue;
    const c = chAgg.get(r.channel) || {
      ch: r.channel, samples: 0, framesSum: 0, listenSum: 0, planned: 0,
      airSum: 0, airN: 0, loadSum: 0, loadN: 0, points: [], high: 0, bad: 0, windows: 0, scopes: 0, unknown: 0,
    };
    if (r.listen) c.scopes |= (r.scopes || 1);
    c.unknown += (r.unknownWindows || 0);
    c.planned += r.planned || 0;
    c.bad += r.rejected || 0;
    c.windows += r.windows || 0;
    if (r.listen) {
      c.samples += r.valid || 0;
      c.listenSum += r.listen;
      c.framesSum += r.frames || 0;
      if (r.estimated || !r.frames) { c.airSum += r.airUs || 0; c.airN += r.listen; }
      if (r.load) { c.loadSum += r.load[0] * r.load[2]; c.loadN += r.load[0]; }
      c.high += (r.rateUs || []).slice(7).reduce((x, y) => x + y, 0);
      c.points.push({ ts, frames: r.fps || 0, listen: r.listen, bucket: r.bucket });
    }
    chAgg.set(c.ch, c);
  }
  return { apList: [...aps.values()].sort((a, b) => b.avgRssi - a.avgRssi), chAgg };
}

function apSpansCh(ap, ch) {
  const c = ap.center0 || ap.primary;
  if (ch <= 14) return Math.abs(ch - c) <= ((ap.width || 20) >= 40 ? 4 : 2);
  return Math.abs(ch - c) < (ap.width || 20) / 10;
}

function renderApCards(apList, showBand = false) {
  if (!apList.length) return `<p class="muted">当前筛选范围内暂无 AP 数据。</p>`;
  return `<div class="apGrid">` + apList.map(a => {
    const col = a.avgRssi >= -60 ? "#0e9f6e" : a.avgRssi >= -75 ? "#d97706" : "#dc2626";
    const chTxt = a.width > 20 && a.center0 !== a.primary ? `${a.primary}(${a.center0})` : String(a.primary);
    return `<div class="apCard">` +
      `<div class="apTop"><span class="apSsid" title="${esc(a.ssid || "[隐藏 SSID]")}">${esc(a.ssid || "[隐藏 SSID]")}</span><span class="apRssi" style="color:${col}">${a.avgRssi} dBm</span></div>` +
      `<div class="mono muted">${esc(a.bssid)} · 信道 ${chTxt} · ${chFreq(a.primary)} MHz · ${a.width} MHz${a.probe ? " · 探针 " + esc(a.probe.slice(-4)) : ""}</div>` +
      `<div class="apMeta">` +
      (showBand ? `<span class="pill">${a.band === 24 ? "2.4" : "5"} GHz</span>` : "") +
      (a.countries.size > 1 ? `<span class="pill warn">冲突国家码 ${esc([...a.countries].sort().join(", "))}</span>` : "") +
      (a.country ? `<span class="pill cc">国家码 ${esc(a.country)}</span>` : "") +
      (a.gen >= 4 ? `<span class="pill">Wi-Fi ${a.gen}</span>` : "") +
      (a.sec != null ? `<span class="pill sec">${esc(fmtSec(a.sec))}</span>` : "") +
      (a.bssLoad != null ? `<span class="pill warn">负载 ${Math.round((a.bssLoad * 100) / 255)}%${a.stations != null ? " · " + a.stations + " 终端" : ""}</span>` : "") +
      (a.changes ? `<span class="pill">属性变化 ${a.changes} 次</span>` : "") +
      (a.count > 1 ? `<span class="pill">样本 ${a.count} · ${a.minRssi}~${a.maxRssi} dBm</span>` : "") +
      `</div></div>`;
  }).join("") + `</div>`;
}

function renderChannelRating(data, devices) {
  const q = wifiState.query;
  const sp = wifiState.spectrum;
  const allowed = getAllowedChannels(wifiState.band, devices, q.dfs);
  const recent = q.preset === "recent";
  const points = allowed.flatMap(ch => data.chAgg.get(ch)?.points || []);
  const end = recent ? (Number(sp?.query.until || 0) / 1000 || Math.max(0, ...points.map(p => p.ts))) : 0;
  const start = recent ? (Number(sp?.query.since || 0) / 1000 || Math.min(Infinity, ...points.map(p => p.ts))) : 0;
  const span = Math.max(1, end - start);
  const fresh = c => !recent || (c?.points.length && end - c.points[c.points.length - 1].ts <= span / 4);
  const sufficient = c => !!c && c.samples >= 3 && c.listenSum >= 1000000 && c.planned > 0 && c.listenSum / c.planned >= 0.5 && !c.bad && fresh(c);
  const scopes = allowed.reduce((mask, ch) => {
    const c = data.chAgg.get(ch);
    return sufficient(c) ? (mask | (c.scopes || 1)) : mask;
  }, 0);
  const comparable = scopes > 1 && !(scopes & (scopes - 1));

  const rated20 = allowed.map(ch => {
    let aps = 0, penalty = 0;
    for (const ap of data.apList) {
      let hit = false;
      for (const a of ap.footprints) {
        if (!apSpansCh(a, ch)) continue;
        hit = true;
        const share = a.n / ap.count;
        penalty += share * (a.primary === ch ? 2.4 : 1.5) * Math.max(0.2, (a.avgRssi + 100) / 55);
      }
      if (hit) aps++;
    }
    const agg = data.chAgg.get(ch);
    const avgFrames = agg?.listenSum ? agg.framesSum * 1e6 / agg.listenSum : 0;
    const avgAir = agg?.airN ? agg.airSum / agg.airN : 0;
    const avgLoad = agg?.loadN ? agg.loadSum / agg.loadN : 0;
    const coverage = agg?.planned ? Math.min(1, agg.listenSum / agg.planned) : 0;
    const high = agg?.listenSum ? (agg.high || 0) / agg.listenSum : 0;
    const eligible = sufficient(agg) && comparable && !sp?.meta?.overflow && !q.identity && !normCountryFilter(q.country);
    let rate = avgFrames;
    if (recent && eligible) {
      let n = 0, sum = 0;
      for (const p of agg.points) {
        const w = p.listen * Math.pow(2, 4 * (p.ts - end) / span);
        n += w; sum += w * p.frames;
      }
      if (n > 0) rate = sum / n;
    }
    penalty += Math.min(4, rate * (+q.weight || 1) / 40) + Math.min(3, avgAir * 10) + Math.min(2, avgLoad / 128);
    penalty += (q.preset === "peak" ? 4 : 1) * high + (1 - coverage);
    const stars = Math.max(0, Math.min(10, Math.round(10 - penalty)));
    return { ch, stars, eligible, expired: recent && agg?.samples && !fresh(agg), coverage, high, aps, avgFrames, avgAir, avgLoad, samples: agg?.samples || 0, unknown: agg?.unknown || 0 };
  });

  const best20 = rated20.filter(r => r.eligible).sort((a, b) => b.stars - a.stars || a.aps - b.aps).slice(0, 6).map(x => x.ch);
  const groupBest = (groups) => groups
    .filter(g => g.chs.every(c => rated20.some(r => r.ch === c && r.eligible)))
    .map(g => {
      const sub = g.chs.map(c => rated20.find(r => r.ch === c));
      return { center: g.center, stars: Math.min(...sub.map(s => s.stars)), aps: Math.max(...sub.map(s => s.aps)) };
    })
    .sort((a, b) => b.stars - a.stars || a.aps - b.aps).slice(0, 5).map(x => x.center);
  const b40 = wifiState.band === 5 ? groupBest([[36,40,38],[44,48,46],[52,56,54],[60,64,62],[100,104,102],[108,112,110],[116,120,118],[124,128,126],[132,136,134],[140,144,142],[149,153,151],[157,161,159]].map(([a,b,c]) => ({ chs: [a,b], center: c }))) : [];
  const b80 = wifiState.band === 5 ? groupBest([[36,40,44,48,42],[52,56,60,64,58],[100,104,108,112,106],[116,120,124,128,122],[132,136,140,144,138],[149,153,157,161,155]].map(x => ({ chs: x.slice(0,4), center: x[4] }))) : [];
  const b160 = wifiState.band === 5 ? groupBest([[36,40,44,48,52,56,60,64,50],[100,104,108,112,116,120,124,128,114]].map(x => ({ chs: x.slice(0,8), center: x[8] }))) : [];
  const starHtml = n => {
    const col = n >= 7 ? "#16a34a" : n >= 4 ? "#d97706" : "#dc2626";
    return `<span class="stars"><span style="color:${col}">${"★".repeat(n)}</span><span style="color:#cbd5e1">${"★".repeat(10 - n)}</span></span>`;
  };

  const banner = normCountryFilter(q.country)
    ? `<div class="bestBox">国家码筛选仅覆盖部分观测，已暂停全网空闲信道推荐。清空国家码后重新分析可恢复推荐。</div>`
    : `<div class="bestBox"><b>推荐空闲信道（对齐 PR11 选道评分算法）</b><br>` +
      ((!+q.width || q.width === "20") ? `<b>20 MHz：</b>${best20.join(", ") || "覆盖不足"}` : "") +
      (wifiState.band === 5
        ? ((!+q.width || q.width === "40") ? `<br><b>40 MHz（中心）：</b>${b40.join(", ") || "—"}` : "") +
          ((!+q.width || q.width === "80") ? `<br><b>80 MHz（中心）：</b>${b80.join(", ") || "—"}` : "") +
          ((!+q.width || q.width === "160") ? `<br><b>160 MHz（中心）：</b>${b160.join(", ") || "—"}` : "")
        : "") + `</div>`;

  return banner + table(
    ["信道评级", "信道", "重叠 AP 数", "帧/s", "空口估算", "平均 BSS Load", "确认 / 未知窗口", "计划覆盖 / 高负载"],
    rated20.map(r => [
      { __html: r.eligible ? starHtml(r.stars) : (r.expired ? "近期缺测" : "覆盖不足") },
      `${r.ch} (20 MHz)`,
      r.aps,
      r.samples ? r.avgFrames.toFixed(1) : "—",
      r.avgAir ? (r.avgAir * 100).toFixed(1) + "%" : "—",
      r.avgLoad ? Math.round((r.avgLoad * 100) / 255) + "%" : "—",
      `${r.samples} / ${r.unknown}`,
      r.samples ? `${Math.round(r.coverage * 100)}% / ${Math.round(r.high * 100)}%` : "—",
    ]),
  ) + `<p class="muted">采集范围：${comparable ? ["管理","控制","数据"].filter((_, i) => Math.log2(scopes) & (1 << i)).join("、") + "帧" : "未知或不一致，暂停推荐"}。至少 3 窗、1 秒监听、计划覆盖 ≥50% 且无拒绝窗。</p>`;
}

function computeCountryStats(apList, expectedCc) {
  const devCc = String(expectedCc || "").trim().toUpperCase().slice(0, 2);
  const map = new Map(), chMap = new Map(), conflicts = [];
  let totalSamples = 0, withCountry = 0, matchCount = 0, foreignCount = 0, dfsTotal = 0, edge24Total = 0;
  const envTotal = { all: 0, I: 0, O: 0, X: 0 };

  for (const a of apList) {
    const band = a.band || (a.primary <= 14 ? 24 : 5);
    const code = ccBase(a.country);
    const env = ccEnv(a.country);
    const cnt = Math.max(1, Number(a.count) || 1);
    totalSamples += cnt;
    if (code !== "__NONE__") {
      withCountry++;
      if (devCc && devCc !== "00") { if (code === devCc) matchCount++; else foreignCount++; }
      if (env === "I") envTotal.I++; else if (env === "O") envTotal.O++; else if (env === "X") envTotal.X++; else envTotal.all++;
    }
    const cset = [...a.countries].sort();
    if (cset.length > 1) conflicts.push({ bssid: a.bssid, ssid: a.ssid, primary: a.primary, band, countries: cset });
    const dfs = band === 5 && isDfsCh(a.primary);
    const edge24 = band === 24 && a.primary >= 12 && a.primary <= 14;
    if (dfs) dfsTotal++;
    if (edge24) edge24Total++;
    let g = map.get(code);
    if (!g) {
      g = {
        code, name: ccName(code), aps: 0, samples: 0, b24: 0, b5: 0, ssids: new Set(), hidden: 0,
        rssis: [], sumRssi: 0, minRssi: Infinity, maxRssi: -Infinity, strong: 0, mid: 0, weak: 0,
        chs: new Map(), dfs: 0, edge24: 0, unii: { "UNII-1": 0, "UNII-2": 0, "UNII-2e": 0, "UNII-3": 0 },
        widths: { 20: 0, 40: 0, 80: 0, 160: 0 }, gens: { 6: 0, 5: 0, 4: 0, 3: 0 },
        secs: { WPA3: 0, WPA2: 0, WPA: 0, OWE: 0, WEP: 0, OPEN: 0 },
        envs: { all: 0, I: 0, O: 0, X: 0 }, loadSum: 0, loadN: 0, staSum: 0, staN: 0,
      };
      map.set(code, g);
    }
    g.aps++; g.samples += cnt;
    if (band === 24) g.b24++; else g.b5++;
    if (a.hidden || !a.ssid) g.hidden++; else g.ssids.add(a.ssid);
    const rssi = Number.isFinite(a.avgRssi) ? a.avgRssi : -100;
    g.rssis.push(rssi); g.sumRssi += rssi;
    g.minRssi = Math.min(g.minRssi, Number.isFinite(a.minRssi) ? a.minRssi : rssi);
    g.maxRssi = Math.max(g.maxRssi, Number.isFinite(a.maxRssi) ? a.maxRssi : rssi);
    if (rssi >= -60) g.strong++; else if (rssi >= -75) g.mid++; else g.weak++;
    if (dfs) g.dfs++; if (edge24) g.edge24++;
    if (band === 5) { const ub = uniiBand(a.primary); if (ub) g.unii[ub]++; }
    if (g.widths[a.width] !== undefined) g.widths[a.width]++;
    const gn = a.gen >= 6 ? 6 : a.gen === 5 ? 5 : a.gen === 4 ? 4 : 3;
    g.gens[gn]++;
    const secStr = fmtSec(a.sec);
    if (secStr.includes("WPA3")) g.secs.WPA3++;
    else if (secStr === "OWE") g.secs.OWE++;
    else if (secStr.includes("WPA2")) g.secs.WPA2++;
    else if (secStr.includes("WPA")) g.secs.WPA++;
    else if (secStr === "WEP") g.secs.WEP++;
    else g.secs.OPEN++;
    if (code !== "__NONE__") { if (env === "I") g.envs.I++; else if (env === "O") g.envs.O++; else if (env === "X") g.envs.X++; else g.envs.all++; }
    if (a.bssLoad != null) { g.loadSum += Number(a.bssLoad); g.loadN++; }
    if (a.stations != null) { g.staSum += Number(a.stations); g.staN++; }
    const ch = Number(a.primary || 0);
    if (ch) {
      const gc = g.chs.get(ch) || { ch, aps: 0, sumRssi: 0 };
      gc.aps++; gc.sumRssi += rssi; g.chs.set(ch, gc);
      const cm = chMap.get(ch) || { ch, band, freq: chFreq(ch), isDfs: band === 5 && isDfsCh(ch), totalAps: 0, countries: new Map() };
      cm.totalAps++;
      const ce = cm.countries.get(code) || { code, aps: 0, sumRssi: 0 };
      ce.aps++; ce.sumRssi += rssi; cm.countries.set(code, ce); chMap.set(ch, cm);
    }
  }
  const totalAps = apList.length;
  const groups = [...map.values()].map(g => {
    const sorted = g.rssis.slice().sort((x, y) => x - y);
    const channels = [...g.chs.values()].map(c => ({ ...c, share: g.aps ? c.aps * 100 / g.aps : 0, avgRssi: c.sumRssi / c.aps })).sort((x, y) => y.aps - x.aps || x.ch - y.ch);
    return {
      ...g,
      share: totalAps ? g.aps * 100 / totalAps : 0,
      uniqueSsids: g.ssids.size,
      avgRssi: g.aps ? g.sumRssi / g.aps : -100,
      medianRssi: quantile(sorted, 0.5) ?? -100,
      p25Rssi: quantile(sorted, 0.25) ?? -100,
      p75Rssi: quantile(sorted, 0.75) ?? -100,
      channels, channelCount: channels.length, topCh: channels[0] || null,
      avgLoad: g.loadN ? g.loadSum / g.loadN : null,
      avgStations: g.staN ? g.staSum / g.staN : null,
      isMatch: devCc && g.code === devCc,
      isForeign: devCc && g.code !== "__NONE__" && g.code !== devCc,
    };
  });
  const sortFn = {
    aps: (a, b) => b.aps - a.aps || b.avgRssi - a.avgRssi,
    avgRssi: (a, b) => b.avgRssi - a.avgRssi || b.aps - a.aps,
    maxRssi: (a, b) => b.maxRssi - a.maxRssi || b.aps - a.aps,
    samples: (a, b) => b.samples - a.samples || b.aps - a.aps,
    channels: (a, b) => b.channelCount - a.channelCount || b.aps - a.aps,
  }[wifiState.countrySort] || ((a, b) => b.aps - a.aps);
  groups.sort(sortFn);
  const byChannel = [...chMap.values()].map(c => ({
    ...c,
    countries: [...c.countries.values()].map(e => ({ ...e, share: c.totalAps ? e.aps * 100 / c.totalAps : 0, avgRssi: e.sumRssi / e.aps })).sort((x, y) => y.aps - x.aps),
  })).sort((a, b) => a.ch - b.ch);
  const distinctCodes = groups.filter(g => g.code !== "__NONE__");
  return {
    totalAps, totalSamples, withCountry, withoutCountry: totalAps - withCountry,
    coverage: totalAps ? withCountry * 100 / totalAps : 0,
    distinctCount: distinctCodes.length,
    dominant: distinctCodes.slice().sort((a, b) => b.aps - a.aps)[0] || null,
    devCc, matchCount, foreignCount, envTotal, dfsTotal, edge24Total, conflicts, groups, byChannel,
  };
}

function renderCountryView(apList, devices) {
  const dev = devices.find(d => d.device_id === wifiState.query.device);
  const stats = computeCountryStats(apList, dev?.expected_country || "");
  const controls = `<div class="wBar"><div class="wSeg">` +
    `<button type="button" class="${wifiState.countryScope === "band" ? "on" : ""}" data-act="wCcScope:band">当前频段 (${wifiState.band === 24 ? "2.4G" : "5G"})</button>` +
    `<button type="button" class="${wifiState.countryScope === "all" ? "on" : ""}" data-act="wCcScope:all">全频段 (2.4+5G)</button></div>` +
    `<select data-act="wCcSort">` +
    [["aps","按 AP 数"],["avgRssi","按平均信号"],["maxRssi","按最强信号"],["samples","按样本数"],["channels","按覆盖信道"]]
      .map(([v, l]) => `<option value="${v}" ${wifiState.countrySort === v ? "selected" : ""}>${l}</option>`).join("") +
    `</select><button type="button" data-act="wCcExport:csv">导出 CSV</button><button type="button" data-act="wCcExport:json">导出 JSON</button></div>`;
  if (!stats.totalAps) return controls + `<p class="muted">暂无可用于国家码统计的 AP 数据。</p>`;

  const kpis = `<div class="kpiGrid">` +
    card("观测 AP / 样本", `${stats.totalAps} / ${stats.totalSamples}`, `携带率 ${stats.coverage.toFixed(1)}%（未携带 ${stats.withoutCountry}）`) +
    card("独立国家码", stats.distinctCount, stats.dominant ? `主导 ${stats.dominant.code} ${stats.dominant.name} (${stats.dominant.share.toFixed(1)}%)` : "暂无") +
    card("期望区域对照", stats.devCc ? `${stats.matchCount} 一致 / ${stats.foreignCount} 异区` : "未设定", stats.devCc ? `期望区域：${stats.devCc}` : "可在探针管理中设置期望国家码") +
    card("环境与特殊信道", `DFS ${stats.dfsTotal} · 12-14ch ${stats.edge24Total}`, `室内 I:${stats.envTotal.I} · 室外 O:${stats.envTotal.O} · 冲突 BSSID:${stats.conflicts.length}`) +
    `</div>`;

  const chartRows = wifiState.countryExpanded ? stats.groups : stats.groups.slice(0, 12);
  const charts = `<div class="ccCharts">${renderCountryBarSvg(chartRows, wifiState.countryScope === "all")}${renderCountryRssiSvg(chartRows)}</div>`;
  const distBar = `<div class="ccBox"><div class="wBar"><b>国家码 ↔ 信道分布</b><div class="wSeg">` +
    `<button type="button" class="${wifiState.countryDistMode === "byCountry" ? "on" : ""}" data-act="wCcDist:byCountry">按国家码看信道</button>` +
    `<button type="button" class="${wifiState.countryDistMode === "byChannel" ? "on" : ""}" data-act="wCcDist:byChannel">按信道看国家码</button></div></div>` +
    (wifiState.countryDistMode === "byCountry"
      ? stats.groups.map(g => `<div class="ccRow"><span class="ccLabel">${esc(g.code === "__NONE__" ? "未携带" : g.code)} (${g.aps})</span>` +
          g.channels.map(c => {
            const on = wifiState.countryFilter === g.code && wifiState.countryChFilter === c.ch;
            return `<button type="button" class="ccChip ${on ? "on" : ""}" data-act="wCcDrill:${esc(g.code + ":" + c.ch)}">ch${c.ch}${isDfsCh(c.ch) ? "*" : ""} · ${c.aps} (${c.share.toFixed(0)}%, ${Math.round(c.avgRssi)} dBm)</button>`;
          }).join("") + `</div>`).join("")
      : stats.byChannel.map(c => `<div class="ccRow"><span class="ccLabel">信道 ${c.ch}${c.isDfs ? " DFS" : ""} <small>${c.freq}M</small></span>` +
          `<div class="ccStack">${c.countries.map(e => `<i style="width:${e.share.toFixed(1)}%;background:${e.code === "__NONE__" ? "#94a3b8" : apColor(e.code)}"></i>`).join("")}</div>` +
          c.countries.map(e => {
            const on = wifiState.countryFilter === e.code && wifiState.countryChFilter === c.ch;
            return `<button type="button" class="ccChip ${on ? "on" : ""}" data-act="wCcDrill:${esc(e.code + ":" + c.ch)}">${esc(e.code === "__NONE__" ? "未携带" : e.code)} ${e.aps}</button>`;
          }).join("") + `</div>`).join("")) + `</div>`;

  const fmtDist = (obj, pairs) => pairs.filter(([k]) => obj[k]).map(([k, l]) => `${l}:${obj[k]}`).join(" / ") || "—";
  const detailTable = table(
    ["国家码", "AP (占比)", "2.4G / 5G", "样本", "SSID / 隐藏", "RSSI 均/中 (范围)", "强/中/弱", "信道数", "DFS/12-14", "5G 子频段", "带宽", "代际", "加密", "平均负载", "环境"],
    stats.groups.map(g => [
      { __html: `<button type="button" class="ccBtn ${wifiState.countryFilter === g.code && !wifiState.countryChFilter ? "on" : ""}" data-act="wCcFilter:${esc(g.code)}">${esc(g.code === "__NONE__" ? "未携带" : g.code + " · " + g.name)}</button>` + (g.isMatch ? ' <span class="pill cc">一致</span>' : g.isForeign ? ' <span class="pill warn">异区</span>' : "") },
      `${g.aps} (${g.share.toFixed(1)}%)`, `${g.b24} / ${g.b5}`, g.samples, `${g.uniqueSsids} / ${g.hidden}`,
      `${g.avgRssi.toFixed(1)} / ${g.medianRssi.toFixed(1)} (${g.minRssi}~${g.maxRssi})`,
      `${g.strong} / ${g.mid} / ${g.weak}`, g.channelCount + (g.topCh ? ` (Top ${g.topCh.ch})` : ""),
      `${g.dfs} / ${g.edge24}`,
      fmtDist(g.unii, [["UNII-1","U1"],["UNII-2","U2"],["UNII-2e","U2e"],["UNII-3","U3"]]),
      fmtDist(g.widths, [[20,"20"],[40,"40"],[80,"80"],[160,"160"]]),
      fmtDist(g.gens, [[6,"W6"],[5,"W5"],[4,"W4"],[3,"早期"]]),
      fmtDist(g.secs, [["WPA3","W3"],["WPA2","W2"],["WPA","W1"],["OWE","OWE"],["WEP","WEP"],["OPEN","开放"]]),
      g.avgLoad != null ? Math.round((g.avgLoad * 100) / 255) + "%" : "—",
      g.code === "__NONE__" ? "—" : [g.envs.all ? "通用:" + g.envs.all : "", g.envs.I ? "I:" + g.envs.I : "", g.envs.O ? "O:" + g.envs.O : "", g.envs.X ? "X:" + g.envs.X : ""].filter(Boolean).join(" "),
    ]),
  );

  let drill = "";
  if (wifiState.countryFilter || wifiState.countryChFilter) {
    const filtered = apList.filter(a => (!wifiState.countryFilter || ccBase(a.country) === wifiState.countryFilter) && (!wifiState.countryChFilter || a.primary === wifiState.countryChFilter));
    drill = `<div class="ccBox"><div class="wBar"><b>钻取结果：${esc(wifiState.countryFilter === "__NONE__" ? "未携带" : wifiState.countryFilter || "全部")}${wifiState.countryChFilter ? " · 信道 " + wifiState.countryChFilter : ""}（${filtered.length} AP）</b><button type="button" data-act="wCcClear">清除筛选</button></div>${renderApCards(filtered, true)}</div>`;
  }
  const conflictBox = stats.conflicts.length
    ? `<details><summary>检测到 ${stats.conflicts.length} 个广播多国家码的冲突 BSSID</summary>` +
      table(["BSSID", "SSID", "信道", "频段", "观测国家码"], stats.conflicts.map(c => [c.bssid, c.ssid || "[隐藏]", c.primary, c.band === 24 ? "2.4 GHz" : "5 GHz", c.countries.join(", ")])) + `</details>`
    : "";
  return controls + kpis + charts + distBar + detailTable + drill + conflictBox;
}

export function renderWifiAnalyzer(devices) {
  const q = wifiState.query;
  const sp = wifiState.spectrum;
  const sel = (k, label, opts) => `<label>${label}<select data-wquery="${k}">${opts.map(([v, l]) => `<option value="${esc(v)}" ${String(q[k]) === String(v) ? "selected" : ""}>${esc(l)}</option>`).join("")}</select></label>`;
  const inp = (k, label, type = "text", ph = "") => `<label>${label}<input data-wquery="${k}" type="${type}" value="${esc(q[k])}" placeholder="${esc(ph)}" /></label>`;
  const devOpts = [["", "全部探针"], ...devices.map(d => [d.device_id, (d.alias ? `${d.alias} (${d.device_id.slice(-4)})` : d.device_id)])];
  const boots = sp && !sp.query.utc ? [...new Set(sp.rows.map(r => r.boot))] : [];

  const filterHtml = `<div class="grid">` +
    sel("device", "探针设备", devOpts) +
    sel("range", "历史范围", [["utc","全部已同步"],["all","全部 · 按启动分开"],[900,"最近 15 分钟"],[3600,"最近 1 小时"],[21600,"最近 6 小时"],[86400,"最近 24 小时"],[604800,"最近 7 天"],["custom","自定义时间"]]) +
    sel("bucket", "时间桶", [["auto","自动"],[0,"全程"],[1,"1 秒"],[60,"1 分钟"],[900,"15 分钟"],[3600,"1 小时"],[86400,"1 天"]]) +
    sel("protocol", "协议", [[0,"全部"],[1,"Wi-Fi"],[2,"BLE"],[3,"802.15.4"],[4,"能量检测"]]) +
    sel("band", "频段过滤", [[0,"全部"],[24,"2.4 GHz"],[5,"5 GHz"]]) +
    inp("channel", "信道", "number", "留空不限") +
    inp("identity", "BSSID / BLE 地址", "text", "如 aa:bb:cc:dd:ee:ff") +
    inp("country", "国家码", "text", "如 CN / US / NONE") +
    (q.range === "custom" ? inp("from", "开始时间", "datetime-local") + inp("until", "结束时间", "datetime-local") : "") +
    (boots.length ? sel("boot", "查看启动 Boot", boots.map(b => [b, b])) : "") +
    sel("preset", "选道评分偏好", [["mean","平均空闲"],["peak","高峰稳定"],["recent","近期空闲"]]) +
    sel("weight", "活动权重", [[0.5,"低 ×0.5"],[1,"标准"],[2,"高 ×2"]]) +
    sel("dfs", "DFS 信道", [["no","排除"],["yes","包含"]]) +
    sel("width", "参考带宽", [[0,"全部"],[20,"20 MHz"],[40,"40 MHz"],[80,"80 MHz"],[160,"160 MHz"]]) +
    `</div><div class="wBar">` +
    `<button type="button" class="primary" data-act="wifiRun" ${wifiState.loading ? "disabled" : ""}>${wifiState.loading ? "分析中…" : "执行历史分析"}</button>` +
    (sp ? `<button type="button" data-act="wifiExportJson">导出聚合 JSON</button>` : "") +
    `<span class="muted">${esc(wifiState.note)}</span></div>`;

  const topTabs = `<div class="wBar"><div class="wSeg">` +
    ["接入点", "信道评级", "信道图", "时间图", "国家码统计"].map((t, i) =>
      `<button type="button" class="${wifiState.tab === i ? "on" : ""}" data-act="wTab:${i}">${t}</button>`
    ).join("") + `</div><div class="wSeg">` +
    `<button type="button" class="${wifiState.band === 24 ? "on" : ""}" data-act="wBand:24">2.4 GHz</button>` +
    `<button type="button" class="${wifiState.band === 5 ? "on" : ""}" data-act="wBand:5">5 GHz</button>` +
    `</div></div>`;

  let body = "";
  let details = "";
  if (sp) {
    const data = aggregateWifi();
    const ccData = wifiState.tab === 4 && wifiState.countryScope === "all" ? aggregateWifi(0) : data;
    body = wifiState.tab === 0 ? renderApCards(data.apList)
      : wifiState.tab === 1 ? renderChannelRating(data, devices)
      : wifiState.tab === 2 ? renderSpectrumSvg(data.apList, wifiState.band)
      : wifiState.tab === 3 ? renderTimeSvg(data, wifiState.timeMode, sp.query.bucket)
      : renderCountryView(ccData.apList, devices);

    const rows = spectrumRows();
    const heat = renderActivityHeatmap(rows, sp.query.utc, sp.query.bucket);
    details = `<details><summary>分桶明细与活动/ED 热力图 · ${rows.length} 组</summary>${heat}` +
      table(
        ["探针", "最早", "最晚", "类型", "信道 / 地址", "记录 / 快照", "RSSI 均值", "能量均值", "有效监听 s", "帧/s", "P50 / P90 / P95 区间", "拒绝 / 丢帧"],
        rows.slice(0, 500).map(r => [
          r.device ? r.device.slice(-4) : "—",
          fmtUs(r.first, sp.query.utc), fmtUs(r.last, sp.query.utc),
          REC_NAMES[r.type] || r.type, r.identity ? fmtMac(r.identity) : (r.channel || "—"),
          `${r.records} / ${r.snapshots}`,
          r.signal?.[2]?.toFixed(1) ?? "—", r.energy?.[2]?.toFixed(1) ?? "—",
          r.listen ? (r.listen / 1e6).toFixed(2) : "—", r.fps?.toFixed(2) ?? "—",
          r.listen ? [50, 90, 95].map(p => rateBand(r, p)).join(" / ") : "—",
          r.windows ? `${r.rejected} / ${r.dropped}` : "—",
        ]),
      ) + `</details>`;
  }

  return `<div class="card"><h2>Wi-Fi 频谱、选道与国家码历史分析</h2>${topTabs}${filterHtml}${body}${details}</div>`;
}

export function exportCountryStats(fmt, devices) {
  const data = wifiState.countryScope === "all" ? aggregateWifi(0) : aggregateWifi();
  const dev = devices.find(d => d.device_id === wifiState.query.device);
  const stats = computeCountryStats(data.apList, dev?.expected_country || "");
  if (fmt === "json") {
    downloadText("country-stats.json", JSON.stringify(stats.groups.map(g => ({ ...g, ssids: [...g.ssids], chs: undefined })), null, 2));
  } else {
    const hdr = ["code", "name", "aps", "share_pct", "band24", "band5", "samples", "avg_rssi", "median_rssi", "min_rssi", "max_rssi", "dfs", "edge24"];
    const lines = [hdr.join(","), ...stats.groups.map(g => [g.code, g.name, g.aps, g.share.toFixed(1), g.b24, g.b5, g.samples, g.avgRssi.toFixed(1), g.medianRssi.toFixed(1), g.minRssi, g.maxRssi, g.dfs, g.edge24].join(","))];
    downloadText("country-stats.csv", lines.join("\n"), "text/csv");
  }
}
