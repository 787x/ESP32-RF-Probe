// Shared formatting, Wi-Fi/country/RSSI helpers matching firmware index.html

export const PALETTE = [
  "#38bdf8", "#34d399", "#fbbf24", "#f87171", "#a78bfa",
  "#fb7185", "#2dd4bf", "#facc15", "#60a5fa", "#c084fc",
];

export const REC_NAMES = [
  "Wi-Fi 帧", "AP", "CSI", "BLE", "802.15.4", "ED",
  "统计", "状态", "信道", "丢失", "归档", "诊断",
];

export const COUNTRY_NAMES = {
  CN: "中国大陆", US: "美国", JP: "日本", TW: "中国台湾", HK: "中国香港", MO: "中国澳门",
  DE: "德国", GB: "英国", KR: "韩国", SG: "新加坡", AU: "澳大利亚", FR: "法国", CA: "加拿大",
  NL: "荷兰", SE: "瑞典", CH: "瑞士", IT: "意大利", ES: "西班牙", RU: "俄罗斯", IN: "印度",
  BR: "巴西", VN: "越南", TH: "泰国", MY: "马来西亚", ID: "印度尼西亚", PH: "菲律宾", NZ: "新西兰",
  PL: "波兰", FI: "芬兰", NO: "挪威", DK: "丹麦", AT: "奥地利", BE: "比利时", IE: "爱尔兰",
  MX: "墨西哥", AE: "阿联酋", SA: "沙特", ZA: "南非", EU: "欧盟", "00": "全球默认",
};

export function esc(v) {
  return String(v ?? "")
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;");
}

export function fmtMac(hex) {
  const s = String(hex || "").replace(/[^0-9a-fA-F]/g, "").toLowerCase();
  if (s.length !== 12) return s || "—";
  return s.match(/.{2}/g).join(":");
}

export function hexToUtf8(hex) {
  if (!hex) return "";
  if (!/^[0-9a-fA-F]+$/.test(hex) || hex.length % 2) return hex;
  try {
    const bytes = new Uint8Array(hex.length / 2);
    for (let i = 0; i < bytes.length; i++) bytes[i] = parseInt(hex.slice(i * 2, i * 2 + 2), 16);
    return new TextDecoder("utf-8", { fatal: false }).decode(bytes).replace(/\0+$/, "");
  } catch {
    return hex;
  }
}

export function fmtSec(sec) {
  if (sec == null) return "—";
  const v = Number(sec);
  if (v & 8) return (v & 4) ? "WPA3/WPA2" : "WPA3";
  if (v & 16) return "OWE";
  if (v & 4) return (v & 2) ? "WPA/WPA2" : "WPA2";
  if (v & 2) return "WPA";
  if (v & 1) return "WEP";
  return "开放";
}

export function chFreq(ch) {
  const c = Number(ch);
  if (c >= 1 && c <= 13) return 2407 + c * 5;
  if (c === 14) return 2484;
  if (c >= 36 && c <= 177) return 5000 + c * 5;
  if (c >= 11 && c <= 26) return 2405 + (c - 11) * 5;
  return 0;
}

export function apColor(seed) {
  let h = 2166136261;
  const s = String(seed || "");
  for (let i = 0; i < s.length; i++) h = Math.imul(h ^ s.charCodeAt(i), 16777619);
  return PALETTE[Math.abs(h) % PALETTE.length];
}

export function isDfsCh(ch) {
  return ch >= 52 && ch <= 144;
}

export function uniiBand(ch) {
  if (ch >= 36 && ch <= 48) return "UNII-1";
  if (ch >= 52 && ch <= 64) return "UNII-2";
  if (ch >= 100 && ch <= 144) return "UNII-2e";
  if (ch >= 149 && ch <= 177) return "UNII-3";
  return "";
}

export function ccBase(raw) {
  const s = String(raw || "").trim().toUpperCase();
  return s.length >= 2 ? s.slice(0, 2) : "__NONE__";
}

export function ccEnv(raw) {
  const s = String(raw || "").trim().toUpperCase();
  return s.length === 3 && "IOX".includes(s[2]) ? s[2] : "";
}

export function ccName(code) {
  if (code === "__NONE__") return "未携带";
  return COUNTRY_NAMES[code] || code;
}

export function normCountryFilter(v) {
  return String(v || "").trim().toUpperCase();
}

export function matchCountryFilter(rawCountry, filter) {
  const f = normCountryFilter(filter);
  if (!f) return true;
  const c = String(rawCountry || "").trim().toUpperCase();
  if (f === "NONE") return !c;
  if (!c) return false;
  return f.length === 2 ? c.slice(0, 2) === f : c === f;
}

export function quantile(sorted, q) {
  if (!sorted.length) return null;
  const pos = (sorted.length - 1) * q;
  const lo = Math.floor(pos), hi = Math.ceil(pos);
  return sorted[lo] + (sorted[hi] - sorted[lo]) * (pos - lo);
}

export function rateBand(r, percentile) {
  if (!r.listen || !Array.isArray(r.rateUs)) return "—";
  let sum = 0;
  for (let i = 0; i < r.rateUs.length; i++) {
    sum += r.rateUs[i];
    if (sum * 100 >= percentile * r.listen) {
      return i === 0 ? "<1" : i === 11 ? "≥1024" : (1 << (i - 1)) + "–<" + (1 << i);
    }
  }
  return "—";
}

export function fmtTimeSec(ts) {
  if (!ts) return "—";
  return new Date(ts * 1000).toLocaleString();
}

export function fmtUs(us, utc = true) {
  if (us == null) return "—";
  return utc ? new Date(Number(us) / 1000).toLocaleString() : (Number(us) / 1e6).toFixed(1) + " s";
}

export function fmtBytes(b) {
  const n = Number(b || 0);
  if (n >= 1024 * 1024) return (n / (1024 * 1024)).toFixed(2) + " MiB";
  if (n >= 1024) return (n / 1024).toFixed(1) + " KiB";
  return n + " B";
}

export function card(label, val, sub = "") {
  return `<div class="kpi"><div class="kLabel">${esc(label)}</div><div class="kVal">${esc(val)}</div><div class="kSub">${esc(sub)}</div></div>`;
}

export function table(headers, rows) {
  if (!rows.length) return `<p class="muted">暂无数据</p>`;
  return `<div class="scroll"><table><thead><tr>${headers.map(h => `<th>${esc(h)}</th>`).join("")}</tr></thead><tbody>` +
    rows.map(r => `<tr>${r.map(c => `<td>${c && typeof c === "object" && "__html" in c ? c.__html : esc(c)}</td>`).join("")}</tr>`).join("") +
    `</tbody></table></div>`;
}

export function downloadText(filename, text, mime = "application/json") {
  const blob = new Blob([text], { type: mime });
  const url = URL.createObjectURL(blob);
  const a = document.createElement("a");
  a.href = url;
  a.download = filename;
  a.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}
