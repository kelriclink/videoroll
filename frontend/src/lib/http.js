import { ORCHESTRATOR_URL, RUST_NATIVE_DEPLOYMENT } from "./urls.js";

export class HttpError extends Error {
  constructor(response, detail, body) {
    const status = `${response.status} ${response.statusText}`.trim();
    super(detail ? `${status} - ${detail}` : status);
    this.name = "HttpError";
    this.status = response.status;
    this.statusText = response.statusText;
    this.detail = detail;
    this.body = body;
  }
}

// Session cookies are the default. Optional API credentials never enter URLs or storage.
let credential = null;
const internalHeader = "x-videoroll-v2-internal-token";
export function setApiToken(token, mode = "internal") {
  const value = token?.trim();
  credential = !value ? null : mode === "bearer"
    ? ["Authorization", `Bearer ${value}`]
    : [internalHeader, value];
}

// The legacy nginx gateway shares /api with Hatchet and ffplayout. Match the
// decoded, slash-normalized path, not the query or an untrusted string prefix.
const hatchet = /^\/api\/(?:ready$|live$|v1(?:\/|$))/;
const playout = /^\/api\/(?:channel(?:\/|$)|channels$|global$|control\/|file\/|log\/|playlist\/|playout\/|presets\/|program\/|setup$|text\/|user(?:\/|$)|users$|generate-uuid$|system\/\d+$)/;

function isOrchestrator(target) {
  const base = new URL(ORCHESTRATOR_URL, globalThis.location?.href ?? "http://localhost:8000/");
  if (!["http:", "https:"].includes(target.protocol) || target.origin !== base.origin) return false;
  const prefix = base.pathname.replace(/\/+$/, "");
  let path;
  try { path = decodeURIComponent(target.pathname).replace(/\/+/g, "/"); } catch { return false; }
  if (path.includes("\\") || path.split("/").some((part) => part === "." || part === "..")) return false;
  if (prefix === "/api" && ((!RUST_NATIVE_DEPLOYMENT && hatchet.test(path)) || playout.test(path))) return false;
  return path === prefix || path.startsWith(`${prefix}/`);
}

function authOptions(url, init) {
  const headers = new Headers(init.headers);
  if (credential && !headers.has("Authorization") && !headers.has(internalHeader)) {
    const target = new URL(url, globalThis.document?.baseURI ?? globalThis.location?.href ?? "http://localhost:8000/");
    if (isOrchestrator(target)) {
      headers.set(...credential);
      url = target.href; // Pin the destination across retries, even if the document base changes.
    }
  }
  // Custom token headers, unlike Authorization, can survive cross-origin redirects.
  if (headers.has(internalHeader) || headers.has("Authorization")) init.redirect = "error";
  return { url, options: { credentials: "include", ...init, headers } };
}

function responseError(response, text) {
  let body = text || null;
  try { body = JSON.parse(text); } catch { /* plain text or proxy error */ }
  const detail = [body?.detail, body?.message, body?.error, text]
    .find((item) => typeof item === "string" && item.trim());
  return new HttpError(response, detail?.trim() ?? "", body);
}

function delay(ms, signal) {
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      signal.removeEventListener("abort", cancel);
      resolve();
    }, ms);
    function cancel() {
      clearTimeout(timer);
      reject(signal.reason);
    }
    signal.addEventListener("abort", cancel, { once: true });
  });
}

const transientStatuses = new Set([408, 429, 502, 503, 504]);

/**
 * RequestInit plus { timeoutMs, retries }. A single deadline includes response
 * consumption and backoff. Never automatically replay writes, uploads or actions.
 */
async function request(url, { signal, timeoutMs, retries = 0, ...init }, asJson) {
  const method = (init.method ?? "GET").toUpperCase();
  const read = method === "GET" || method === "HEAD";
  const retryLimit = read && Number.isSafeInteger(retries) ? Math.min(retries, 3) : 0;
  // Long-running writes (media upload/download, model operations) opt into a deadline.
  timeoutMs ??= read ? 30_000 : 0;
  const controller = new AbortController();
  const cancel = () => controller.abort(signal.reason);
  if (signal?.aborted) throw signal.reason;
  const target = authOptions(url, { ...init, signal: controller.signal });
  signal?.addEventListener("abort", cancel, { once: true });
  const timer = timeoutMs > 0 ? setTimeout(() => {
    controller.abort(new DOMException("请求超时", "TimeoutError"));
  }, timeoutMs) : undefined;
  try {
    for (let attempt = 0; ; attempt++) {
      try {
        controller.signal.throwIfAborted();
        const response = await fetch(target.url, target.options);
        const text = await response.text();
        controller.signal.throwIfAborted();
        if (!response.ok) {
          if (!asJson) throw new HttpError(response, text, text || null);
          throw responseError(response, text);
        }
        if (!asJson) return text;
        if (response.status === 204 || response.status === 205 || method === "HEAD") return undefined;
        if (/^\s*</.test(text)) throw new SyntaxError("API 返回了网页而不是 JSON，请检查网关与 API 地址");
        return JSON.parse(text);
      } catch (error) {
        controller.signal.throwIfAborted();
        const transient = error instanceof TypeError || transientStatuses.has(error?.status);
        if (attempt >= retryLimit || !transient) throw error;
        await delay(250 * 2 ** attempt, controller.signal);
      }
    }
  } finally {
    clearTimeout(timer);
    signal?.removeEventListener("abort", cancel);
  }
}

export function fetchJson(url, init = {}) {
  return request(String(url), init, true);
}

export function fetchText(url, init = {}) {
  return request(String(url), init, false);
}
