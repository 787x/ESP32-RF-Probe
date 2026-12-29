// Unified API client with Admin Bearer token support

const TOKEN_KEY = "probe_server_admin_token";

export function getToken() {
  return localStorage.getItem(TOKEN_KEY) || "";
}

export function setToken(tok) {
  if (tok) localStorage.setItem(TOKEN_KEY, tok.trim());
  else localStorage.removeItem(TOKEN_KEY);
}

export async function api(path, options = {}) {
  const headers = { ...(options.headers || {}) };
  const tok = getToken();
  if (tok) headers["Authorization"] = "Bearer " + tok;
  if (options.body && typeof options.body === "object" && !(options.body instanceof FormData)) {
    headers["Content-Type"] = "application/json";
    options.body = JSON.stringify(options.body);
  }
  const resp = await fetch(path, { ...options, headers });
  if (resp.status === 401) {
    throw new Error("未授权：请点击右上角「鉴权」输入管理令牌");
  }
  if (!resp.ok) {
    let msg = `HTTP ${resp.status}`;
    try {
      const err = await resp.json();
      if (err.detail) msg = String(err.detail);
    } catch {}
    throw new Error(msg);
  }
  const ct = resp.headers.get("content-type") || "";
  return ct.includes("application/json") ? resp.json() : resp.text();
}

export function buildQuery(params) {
  const sp = new URLSearchParams();
  for (const [k, v] of Object.entries(params)) {
    if (v !== undefined && v !== null && v !== "") sp.set(k, String(v));
  }
  const q = sp.toString();
  return q ? "?" + q : "";
}

export function exportUrl(params) {
  const tok = getToken();
  return "/api/v1/storage/export" + buildQuery({ ...params, token: tok || undefined });
}
