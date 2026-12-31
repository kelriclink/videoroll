// Single public entry point. Cookie/session handling and optional per-process
// credentials live in lib/http; never put tokens in routes, hrefs or storage.
import { fetchJson, fetchText } from "./lib/http.js";
import { orchestratorUrl, RUST_V2_API_URL, RUST_V2_ENABLED } from "./lib/urls.js";

export { fetchJson, fetchText, HttpError, setApiToken } from "./lib/http.js";
export { ORCHESTRATOR_URL, orchestratorUrl } from "./lib/urls.js";
export { desktopApi } from "./lib/api/desktop.js";
export { publishApi } from "./lib/api/publish.js";
export { renderManagementApi, systemOverview, systemResources } from "./lib/api/renderManagement.js";
export { subtitleApi } from "./lib/api/subtitle.js";
export { tasksApi } from "./lib/api/tasks.js";
export { translateApi } from "./lib/api/translate.js";

/** API-relative path, no /api prefix. Use json for JSON, body for FormData. */
export function request(path, options) {
  return send(orchestratorUrl("/"), path, options);
}

// The opt-in test console is independent of the full UI's v1 preview switch.
export function rustV2Request(path, options) {
  if (!RUST_V2_ENABLED) throw new Error("Rust V2 测试控制台未启用");
  return send(`${RUST_V2_API_URL}/`, path, options);
}

function send(base, path, { json, query, response = "json", ...init } = {}) {
  const prefix = new URL(base, location.href);
  const url = new URL(`.${path}`, prefix);
  if (!path.startsWith("/") || path.startsWith("//") || !url.pathname.startsWith(prefix.pathname)) {
    throw new TypeError("需要以 / 开头的 API 相对路径");
  }
  if (query) {
    const entries = query instanceof URLSearchParams ? query : Object.entries(query);
    for (const [key, value] of entries) if (value != null) url.searchParams.append(key, value);
  }
  if (json !== undefined) {
    if (init.body != null) throw new TypeError("json 和 body 不能同时提供");
    init.headers = new Headers(init.headers);
    init.headers.set("Content-Type", "application/json");
    init.body = JSON.stringify(json);
    init.method ??= "POST";
  }
  return (response === "text" ? fetchText : fetchJson)(url.href, init);
}

export const authApi = {
  status: () => request("/auth/status", { timeoutMs: 10000, cache: "no-store" }),
  setup: (password, bootstrapSecret) => request("/auth/setup", {
    json: { password }, headers: { "X-Videoroll-Admin-Bootstrap": bootstrapSecret }, redirect: "error",
  }),
  login: password => request("/auth/login", { json: { password }, redirect: "error" }),
  logout: () => request("/auth/logout", { method: "POST" }),
};

async function list(path, query, signal) {
  const items = await request(path, { query, timeoutMs: 10000, signal });
  if (!Array.isArray(items)) throw new TypeError(`${path} 未返回列表`);
  return items;
}

export const dashboardApi = {
  videos: ({ signal } = {}) => list("/videos/converted", { limit: 8 }, signal),
  alerts: ({ signal } = {}) => list("/operations/alerts", { status: "active", limit: 8 }, signal),
  discovery: ({ signal, force = false } = {}) => request("/bilibili/discovery", {
    query: force ? { refresh: true } : undefined, timeoutMs: 30000, signal,
  }),
};
