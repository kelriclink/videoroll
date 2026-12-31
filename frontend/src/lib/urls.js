// Set VIDEOROLL_CONFIG before importing the app. No build-time environment required.
const config = globalThis.VIDEOROLL_CONFIG ?? {};
const setting = (name) => config[name] ?? config[`VITE_${name}`];
const enabled = (name) => [true, "true"].includes(setting(name));
function urlSetting(name, fallback) {
  const value = setting(name);
  return typeof value === "string" && value.trim() ? value.trim() : fallback;
}

export const RUST_NATIVE_DEPLOYMENT = enabled("RUST_NATIVE_DEPLOYMENT");
export const RUST_V2_ENABLED = enabled("RUST_V2_UI");
export const RUST_V2_API_URL = urlSetting("RUST_V2_API_URL", "/rust-v2/api/v2").replace(/\/+$/, "");
export const RUST_V2_FULL_UI_PREVIEW = enabled("RUST_V2_FULL_UI");
// Never silently fall back to the production router in preview mode.
export const ORCHESTRATOR_URL = RUST_V2_FULL_UI_PREVIEW
  ? urlSetting("RUST_V2_LEGACY_API_URL", "/rust-v2/api/v1")
  : urlSetting("ORCHESTRATOR_URL", "/api");
export const FFPLAYOUT_URL = urlSetting("FFPLAYOUT_URL", "/playout/");
export const HATCHET_DASHBOARD_URL = urlSetting("HATCHET_DASHBOARD_URL", "/workflow-ui/");

export function orchestratorUrl(path) {
  return `${ORCHESTRATOR_URL.replace(/\/+$/, "")}/${path.replace(/^\/+/, "")}`;
}

export function toWebSocketUrl(httpUrlOrPath, origin = "http://localhost:8000") {
  const url = new URL(httpUrlOrPath, origin);
  if (url.protocol === "https:") url.protocol = "wss:";
  else if (url.protocol === "http:") url.protocol = "ws:";
  return url.href;
}

export function orchestratorWebSocketUrl(path = "/ws/events") {
  return toWebSocketUrl(orchestratorUrl(path), globalThis.location?.href);
}
