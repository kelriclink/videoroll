import { fetchJson } from "../http.js";
import { orchestratorUrl } from "../urls.js";

// Encode individual identifiers, not entire paths or query strings.
export function segment(value) {
  if (value == null || value === "" || value === "." || value === "..") {
    throw new TypeError("缺少有效的资源标识");
  }
  return encodeURIComponent(value);
}

// Each endpoint accepts { signal, timeoutMs, retries } after its business arguments.
function send(method, path, payload, { signal, timeoutMs, retries } = {}) {
  const init = { method, signal, timeoutMs, retries };
  if (payload instanceof FormData) {
    init.body = payload; // Browser supplies the multipart boundary.
  } else if (payload !== undefined) {
    init.headers = { "Content-Type": "application/json" };
    init.body = JSON.stringify(payload);
  }
  return fetchJson(orchestratorUrl(path), init);
}

export const get = (path, options) => send("GET", path, undefined, options);
export const post = (path, payload, options) => send("POST", path, payload, options);
export const put = (path, payload, options) => send("PUT", path, payload, options);
export const patch = (path, payload, options) => send("PATCH", path, payload, options);
export const remove = (path, options) => send("DELETE", path, undefined, options);
