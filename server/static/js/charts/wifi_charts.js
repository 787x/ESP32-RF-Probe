// SVG chart renderers matching & extending firmware index.html

import { PALETTE, apColor, esc, fmtUs } from "../utils.js";

export function renderSpectrumSvg(apList, wifiBand) {
  const W = 860, H = 320, L = 46, R = 16, T = 20, B = 34;
  const minX = wifiBand === 24 ? 0 : 32;
  const maxX = wifiBand === 24 ? 15 : 181;
  const sx = (ch) => L + ((ch - minX) / (maxX - minX)) * (W - L - R);
  const sy = (dbm) => T + ((-20 - Math.max(-100, Math.min(-20, dbm))) / 80) * (H - T - B);
  let grid = "";
  for (let d = -20; d >= -100; d -= 10) {
    const y = sy(d);
    grid += `<line x1="${L}" y1="${y}" x2="${W - R}" y2="${y}" stroke="#283542" stroke-width="1"/>`;
    grid += `<text x="${L - 6}" y="${y + 4}" fill="#8ea3b0" font-size="11" text-anchor="end">${d}</text>`;
  }
  const ticks = wifiBand === 24 ? [1,2,3,4,5,6,7,8,9,10,11,12,13,14] : [36,48,60,100,112,124,136,149,161,173];
  for (const ch of ticks) {
    const x = sx(ch);
    grid += `<line x1="${x}" y1="${T}" x2="${x}" y2="${H - B}" stroke="#222e3a" stroke-width="1"/>`;
    grid += `<text x="${x}" y="${H - 12}" fill="#8ea3b0" font-size="11" text-anchor="middle">${ch}</text>`;
  }
  let shapes = "";
  for (const a of apList) {
    const col = apColor(a.bssid);
    const half = wifiBand === 24 ? (a.width >= 40 ? 4 : 2) : (a.width || 20) / 10;
    const x1 = sx(Math.max(minX, a.center0 - half));
    const x2 = sx(Math.min(maxX, a.center0 + half));
    const yTop = sy(a.avgRssi), yBot = sy(-100);
    const lbl = (a.ssid || "[隐藏]") + " " + a.primary + (a.width > 20 ? `(${a.center0})` : "");
    shapes += `<g><title>${esc(`${lbl} · ${a.bssid} · ${a.avgRssi} dBm · ${a.width} MHz${a.country ? " · " + a.country : ""}`)}</title>`;
    shapes += `<rect x="${x1.toFixed(1)}" y="${yTop.toFixed(1)}" width="${Math.max(4, x2 - x1).toFixed(1)}" height="${Math.max(2, yBot - yTop).toFixed(1)}" fill="${col}" fill-opacity="0.22" stroke="${col}" stroke-width="2" rx="3"/>`;
    shapes += `<text x="${((x1 + x2) / 2).toFixed(1)}" y="${Math.max(T + 10, yTop - 4).toFixed(1)}" fill="${col}" font-size="11" font-weight="600" text-anchor="middle">${esc(lbl.slice(0, 22))}</text></g>`;
  }
  return `<div class="svgBox"><svg viewBox="0 0 ${W} ${H}">${grid}${shapes}` +
    `<text x="14" y="${H / 2}" fill="#8ea3b0" font-size="11" transform="rotate(-90 14 ${H / 2})" text-anchor="middle">信号强度 (dBm)</text></svg></div>` +
    `<small class="muted">色块宽度按 AP 中心信道与带宽（20/40/80/160 MHz）绘制；悬停可查看国家码与 BSSID。</small>`;
}

export function renderTimeSvg(data, wifiTimeMode, bucketS) {
  const W = 860, H = 310, L = 48, R = 170, T = 18, B = 32;
  let series = [];
  if (wifiTimeMode === "rssi") {
    series = data.apList.filter(a => a.points.length).slice(0, 10).map(a => ({
      name: (a.ssid || "[隐藏]").slice(0, 16) + " ch" + a.primary,
      color: apColor(a.bssid),
      pts: a.points.map(p => ({ x: p.ts, bucket: p.bucket, y: p.rssi })),
    }));
  } else {
    series = [...data.chAgg.values()].filter(c => c.points.length)
      .sort((a, b) => b.framesSum - a.framesSum).slice(0, 8)
      .map((c, i) => ({
        name: `信道 ${c.ch} (${c.framesSum}帧)`,
        color: PALETTE[i % PALETTE.length],
        pts: c.points.map(p => ({ x: p.ts, bucket: p.bucket, y: p.frames })),
      }));
  }
  const bar = `<div class="wBar"><div class="wSeg">` +
    `<button type="button" class="${wifiTimeMode === "rssi" ? "on" : ""}" data-act="wTimeMode:rssi">AP 信号趋势 (dBm)</button>` +
    `<button type="button" class="${wifiTimeMode === "channel" ? "on" : ""}" data-act="wTimeMode:channel">信道趋势 (帧/s)</button>` +
    `</div></div>`;
  if (!series.length) return bar + `<p class="muted">暂无足够的时间序列样本，请选择合适的时间桶并点击分析。</p>`;

  const allX = series.flatMap(s => s.pts.map(p => p.x));
  let minX = Math.min(...allX), maxX = Math.max(...allX);
  if (maxX <= minX) maxX = minX + 1;
  const isUtc = minX >= 1e12;
  const fmtTickX = (v) => {
    if (isUtc) {
      const d = new Date(v), p = n => String(n).padStart(2, "0");
      return maxX - minX > 86400000
        ? `${p(d.getMonth() + 1)}-${p(d.getDate())} ${p(d.getHours())}:${p(d.getMinutes())}`
        : `${p(d.getHours())}:${p(d.getMinutes())}:${p(d.getSeconds())}`;
    }
    return (v / 1000).toFixed(0) + "s";
  };
  const minY = wifiTimeMode === "rssi" ? -100 : 0;
  const maxY = wifiTimeMode === "rssi" ? -20 : Math.max(10, ...series.flatMap(s => s.pts.map(p => p.y)));
  const sx = x => L + ((x - minX) / (maxX - minX)) * (W - L - R);
  const sy = y => T + ((maxY - Math.max(minY, Math.min(maxY, y))) / (maxY - minY)) * (H - T - B);
  let grid = "";
  for (let i = 0; i <= 4; i++) {
    const v = minY + ((maxY - minY) * i) / 4, y = sy(v);
    grid += `<line x1="${L}" y1="${y}" x2="${W - R}" y2="${y}" stroke="#283542" stroke-width="1"/>`;
    grid += `<text x="${L - 6}" y="${y + 4}" fill="#8ea3b0" font-size="11" text-anchor="end">${Math.round(v)}</text>`;
  }
  for (let i = 0; i <= 2; i++) {
    const vx = minX + ((maxX - minX) * i) / 2, x = sx(vx);
    const anchor = i === 0 ? "start" : i === 2 ? "end" : "middle";
    grid += `<text x="${x.toFixed(1)}" y="${H - 10}" fill="#8ea3b0" font-size="11" text-anchor="${anchor}">${esc(fmtTickX(vx))}</text>`;
  }
  let lines = "";
  const step = Number(bucketS || 0) * 1e6;
  series.forEach((s, idx) => {
    let prev = null;
    for (const p of s.pts) {
      if (prev && step && p.bucket - prev.bucket === step) {
        lines += `<line stroke="${s.color}" stroke-width="2" x1="${sx(prev.x).toFixed(1)}" y1="${sy(prev.y).toFixed(1)}" x2="${sx(p.x).toFixed(1)}" y2="${sy(p.y).toFixed(1)}"/>`;
      }
      lines += `<circle r="3" fill="${s.color}" cx="${sx(p.x).toFixed(1)}" cy="${sy(p.y).toFixed(1)}"><title>${esc(s.name + " · " + p.y.toFixed(1))}</title></circle>`;
      prev = p;
    }
    const ly = T + 14 + idx * 20;
    lines += `<rect x="${W - R + 10}" y="${ly - 8}" width="10" height="10" rx="2" fill="${s.color}"/>`;
    lines += `<text x="${W - R + 24}" y="${ly}" fill="#d6e2e8" font-size="11">${esc(s.name)}</text>`;
  });
  return bar + `<div class="svgBox"><svg viewBox="0 0 ${W} ${H}">${grid}${lines}</svg></div>`;
}

export function renderCountryBarSvg(rows, isAllScope) {
  const W = 560, L = 86, R = 82, T = 26, B = 24, RH = 24;
  const H = T + B + Math.max(1, rows.length) * RH;
  const maxAps = Math.max(1, ...rows.map(g => g.aps));
  const bw = W - L - R;
  const legend = isAllScope
    ? `<rect x="${L}" y="7" width="10" height="10" rx="2" fill="#38bdf8"/><text x="${L+14}" y="16" fill="#cbd5e1" font-size="11">2.4 GHz</text><rect x="${L+76}" y="7" width="10" height="10" rx="2" fill="#2dd4bf"/><text x="${L+90}" y="16" fill="#cbd5e1" font-size="11">5 GHz</text>`
    : `<rect x="${L}" y="7" width="10" height="10" rx="2" fill="#10b981"/><text x="${L+14}" y="16" fill="#cbd5e1" font-size="11">强 ≥-60</text><rect x="${L+72}" y="7" width="10" height="10" rx="2" fill="#f59e0b"/><text x="${L+86}" y="16" fill="#cbd5e1" font-size="11">中 -75~-61</text><rect x="${L+162}" y="7" width="10" height="10" rx="2" fill="#ef4444"/><text x="${L+176}" y="16" fill="#cbd5e1" font-size="11">弱 &lt;-75</text>`;
  const bars = rows.map((g, i) => {
    const y = T + i * RH + 4;
    const lbl = g.code === "__NONE__" ? "未携带" : g.code;
    const segs = isAllScope ? [[g.b24, "#38bdf8", "2.4G"], [g.b5, "#2dd4bf", "5G"]] : [[g.strong, "#10b981", "强"], [g.mid, "#f59e0b", "中"], [g.weak, "#ef4444", "弱"]];
    let cx = L;
    const rects = segs.filter(s => s[0] > 0).map(([n, col, t]) => {
      const w = (n / maxAps) * bw;
      const r = `<rect x="${cx.toFixed(1)}" y="${y}" width="${Math.max(2, w).toFixed(1)}" height="15" fill="${col}"><title>${esc(`${lbl} · ${t} ${n} AP`)}</title></rect>`;
      cx += w;
      return r;
    }).join("");
    return `<text x="${L - 8}" y="${y + 11}" fill="#d6e2e8" font-size="11" text-anchor="end">${esc(lbl)}</text>${rects}` +
      `<text x="${(cx + 6).toFixed(1)}" y="${y + 11}" fill="#9db2bf" font-size="11">${g.aps} (${g.share.toFixed(0)}%)</text>`;
  }).join("");
  return `<div class="svgBox"><svg viewBox="0 0 ${W} ${H}">${legend}${bars}</svg></div>`;
}

export function renderCountryRssiSvg(rows) {
  const W = 560, L = 76, R = 24, T = 26, B = 28, RH = 24;
  const H = T + B + Math.max(1, rows.length) * RH;
  const sx = v => L + ((Math.max(-100, Math.min(-20, v)) + 100) / 80) * (W - L - R);
  let grid = `<text x="${L}" y="15" fill="#9db2bf" font-size="11">RSSI 分布：须线 Min–Max · 箱体 P25–P75 · 竖线中位数 · 圆点均值</text>`;
  for (let d = -100; d <= -20; d += 20) {
    const x = sx(d);
    grid += `<line x1="${x}" y1="${T}" x2="${x}" y2="${H - B}" stroke="#283542" stroke-width="1"/>` +
      `<text x="${x}" y="${H - 10}" fill="#8ea3b0" font-size="11" text-anchor="middle">${d}</text>`;
  }
  const items = rows.map((g, i) => {
    const yc = T + i * RH + 12;
    const lbl = g.code === "__NONE__" ? "未携带" : g.code;
    const col = g.code === "__NONE__" ? "#94a3b8" : apColor(g.code);
    const xMin = sx(g.minRssi), xMax = sx(g.maxRssi), xP25 = sx(g.p25Rssi), xP75 = sx(g.p75Rssi), xMed = sx(g.medianRssi), xAvg = sx(g.avgRssi);
    return `<g><title>${esc(`${lbl} · Min ${g.minRssi} / P25 ${g.p25Rssi.toFixed(1)} / 中位 ${g.medianRssi.toFixed(1)} / 均值 ${g.avgRssi.toFixed(1)} / P75 ${g.p75Rssi.toFixed(1)} / Max ${g.maxRssi} dBm`)}</title>` +
      `<text x="${L - 8}" y="${yc + 4}" fill="#d6e2e8" font-size="11" text-anchor="end">${esc(lbl)}</text>` +
      `<line x1="${xMin.toFixed(1)}" y1="${yc}" x2="${xMax.toFixed(1)}" y2="${yc}" stroke="${col}" stroke-width="1.5"/>` +
      `<rect x="${xP25.toFixed(1)}" y="${yc - 6}" width="${Math.max(3, xP75 - xP25).toFixed(1)}" height="12" fill="${col}" fill-opacity="0.35" stroke="${col}" rx="2"/>` +
      `<line x1="${xMed.toFixed(1)}" y1="${yc - 7}" x2="${xMed.toFixed(1)}" y2="${yc + 7}" stroke="#fff" stroke-width="2"/>` +
      `<circle cx="${xAvg.toFixed(1)}" cy="${yc}" r="3" fill="#fde047"/></g>`;
  }).join("");
  return `<div class="svgBox"><svg viewBox="0 0 ${W} ${H}">${grid}${items}</svg></div>`;
}

export function renderActivityHeatmap(rows, utc, bucketS) {
  const cells = rows.filter(r => r.type === 8 && r.listen);
  const step = Number(bucketS || 0) * 1e6;
  if (!cells.length || !step) return "";
  const hourly = utc && step === 3600e6;
  const first = Math.min(...cells.map(r => r.bucket));
  const last = Math.max(...cells.map(r => r.bucket));
  const bins = Math.max(1, Math.min(96, 1 + Math.floor((last - first) / step)));
  const stride = Math.max(1, Math.ceil((1 + (last - first) / step) / bins));
  const lanes = new Map();
  for (const r of cells) {
    const day = hourly ? new Date(r.bucket / 1000).toISOString().slice(0, 10) : "";
    const ed = r.protocol === 4;
    if (ed && !r.energy) continue;
    const id = `${day} · ${r.device ? r.device.slice(-4) + " " : ""}P${r.protocol}/ch${r.channel}${ed ? " ED" : ""}`;
    const lane = lanes.get(id) || Array(hourly ? 24 : bins).fill(null);
    const index = hourly ? new Date(r.bucket / 1000).getUTCHours() : Math.min(bins - 1, Math.floor((r.bucket - first) / step / stride));
    const bin = lane[index] ??= { frames: 0, listen: 0, time: r.bucket, ed };
    bin.frames += ed ? r.energy[0] * r.energy[2] : r.frames;
    bin.listen += ed ? r.energy[0] : r.listen;
    lanes.set(id, lane);
  }
  let html = `<p class="muted">日期 · 协议 / 信道 · ${hourly ? "UTC 00–23 时" : esc(fmtUs(first, utc) + " 至 " + fmtUs(last, utc) + "，每格 " + stride + " 桶")} · 绿→红表示帧率升高（ED 按 −100 至 −30 dBm），灰色缺测</p><div class="scroll">`;
  for (const [id, lane] of [...lanes].sort()) {
    html += `<div style="white-space:nowrap;margin:2px 0"><b class="mono" style="display:inline-block;min-width:140px">${esc(id)}</b> ` +
      lane.map(b => {
        const rate = b ? b.frames * (b.ed ? 1 : 1e6) / b.listen : null;
        const color = b
          ? `hsl(${Math.max(0, Math.min(165, b.ed ? 165 * (-30 - rate) / 70 : 165 - 23 * Math.log2(1 + rate)))} 60% 45%)`
          : "#dae2e8";
        return `<span style="display:inline-block;width:10px;height:18px;margin-right:1px;border-radius:2px;background:${color}" title="${esc(b ? fmtUs(b.time, utc) + " · " + rate.toFixed(2) + (b.ed ? " dBm" : " 帧/s") : "缺测")}"></span>`;
      }).join("") + `</div>`;
  }
  return html + `</div>`;
}

export function renderCsiSubcarrierSvg(item) {
  if (!item || !item.amplitudes?.length) return `<p class="muted">该 CSI 样本未包含原始 IQ 数据（仅含平方和摘要）。</p>`;
  const W = 820, H = 240, L = 46, R = 16, T = 18, B = 28;
  const amps = item.amplitudes;
  const maxA = Math.max(1, ...amps);
  const sx = i => L + (i / Math.max(1, amps.length - 1)) * (W - L - R);
  const sy = v => T + ((maxA - v) / maxA) * (H - T - B);
  const d = amps.map((v, i) => `${i ? "L" : "M"}${sx(i).toFixed(1)},${sy(v).toFixed(1)}`).join(" ");
  let grid = "";
  for (let i = 0; i <= 4; i++) {
    const v = (maxA * i) / 4, y = sy(v);
    grid += `<line x1="${L}" y1="${y}" x2="${W - R}" y2="${y}" stroke="#283542" stroke-width="1"/>`;
    grid += `<text x="${L - 6}" y="${y + 4}" fill="#8ea3b0" font-size="11" text-anchor="end">${v.toFixed(0)}</text>`;
  }
  return `<div class="svgBox"><svg viewBox="0 0 ${W} ${H}">${grid}<path d="${d}" fill="none" stroke="#38bdf8" stroke-width="2"/>` +
    `<text x="${W / 2}" y="${H - 6}" fill="#8ea3b0" font-size="11" text-anchor="middle">子载波序号 (0..${amps.length - 1}) · 幅度 |I+jQ|</text></svg></div>`;
}
