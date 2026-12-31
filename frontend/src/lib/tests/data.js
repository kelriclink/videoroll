// Run only in a fresh, otherwise empty same-origin test page (default /api):
// await (await import('/src/lib/tests/data.js')).runDataTests()
// No build, network requests, browser storage, or external test framework.
import { fetchJson, fetchText, HttpError, setApiToken } from "../http.js";
import { toWebSocketUrl } from "../urls.js";
import { desktopApi } from "../api/desktop.js";
import { publishApi } from "../api/publish.js";
import { renderManagementApi, systemOverview } from "../api/renderManagement.js";
import { subtitleApi } from "../api/subtitle.js";
import { tasksApi } from "../api/tasks.js";
import { translateApi } from "../api/translate.js";
import { createRealtime } from "../realtime.js";
import { createRequestState, createDirtyFieldState, applyServerValue, editDirtyField, loadSlices } from "../requestState.js";
import { createUnsavedChangesGuard } from "../unsavedChanges.js";
import { taskPresentation, presentTaskError } from "../taskPresentation.js";
import { jobStatusLabel } from "../executionPresentation.js";
import { subtitleProgress } from "../subtitleProgress.js";
import { normalizeYouTubeSubtitleMode } from "../youtubeSubtitles.js";
import { createYouDubOperationKey } from "../dubbingOperationKey.js";
import { buildBilibiliMultipartParts } from "../publish.js";

function assert(value, message) {
  if (!value) throw new Error(message);
}

async function failure(promise) {
  try { await promise; } catch (error) { return error; }
  throw new Error("Expected a rejection");
}

async function transport() {
  const original = globalThis.fetch;
  const calls = [];
  let respond = () => new Response(null, { status: 204 });
  globalThis.fetch = async (url, init) => {
    calls.push({ url, ...init });
    return respond(init);
  };
  try {
    assert(await desktopApi.createGrant({ resource_id: "a" }) === undefined, "204 without a body");
    assert(calls[0].url === "/api/desktop/grants" && calls[0].credentials === "include", "cookie default");
    await publishApi.appendP2("t", "p", "d");
    assert(calls.at(-1).body === '{"dubbing_job_id":"d"}', "append P2 JSON body");
    await subtitleApi.resume("t");
    assert(calls.at(-1).method === "POST" && !calls.at(-1).body, "bodyless subtitle resume");
    await translateApi.saveModelProvider("a /b", {});
    assert(calls.at(-1).method === "PUT" && calls.at(-1).url.endsWith("/a%20%2Fb"), "provider path");
    await renderManagementApi.executions({ workerId: "a&b", limit: 5 });
    assert(calls.at(-1).url.endsWith("?limit=5&worker_id=a%26b"), "execution query");
    await tasksApi.uploadVideo("t", new File(["video"], "demo.mp4"));
    assert(calls.at(-1).body.get("file").name === "demo.mp4" && !calls.at(-1).headers.has("Content-Type"), "multipart boundary");
    respond = () => new Response("tail", { status: 206 });
    assert(await tasksApi.assetText("t", "log", 400) === "tail" && calls.at(-1).headers.get("Range") === "bytes=-400", "log tail");

    respond = () => new Response('{"detail":" conflict ","version":2}', { status: 409 });
    const conflict = await failure(fetchJson("/api/tasks"));
    assert(conflict instanceof HttpError && conflict.detail === "conflict" && conflict.body.version === 2, "structured HTTP errors");
    const textError = await failure(fetchText("/api/tasks"));
    assert(textError.body === textError.detail && textError.status === 409, "raw text errors");
    respond = () => new Response("<!doctype html>");
    assert(await failure(fetchJson("/api/tasks")) instanceof SyntaxError, "reject SPA fallback");

    let attempts = 0;
    respond = () => ++attempts === 1 ? new Response("busy", { status: 503 }) : new Response("{}");
    assert((await failure(tasksApi.stop("t", { retries: 2 }))).status === 503 && attempts === 1, "no write retries");
    attempts = 0;
    await tasksApi.get("t", { retries: 1 });
    assert(attempts === 2, "explicit transient read retry");
    respond = ({ signal }) => new Promise((_, reject) => {
      signal.addEventListener("abort", () => reject(signal.reason), { once: true });
    });
    assert((await failure(systemOverview({ timeoutMs: 5 }))).name === "TimeoutError", "read deadline");
    const page = new AbortController();
    const pending = systemOverview({ signal: page.signal });
    page.abort();
    assert((await failure(pending)).name === "AbortError", "page cancellation");

    respond = () => new Response("{}");
    setApiToken("test-only");
    const key = "x-videoroll-v2-internal-token";
    await fetchJson("/api/system/overview");
    assert(calls.at(-1).headers.has(key) && calls.at(-1).redirect === "error", "auth scope and redirect policy");
    for (const url of ["/api/v1/tasks", "/api/ready", "/api/live", "/api/system/1", "/api/channel/x", "/api-other", "https://other.invalid/api/tasks"]) {
      await fetchJson(url);
      assert(!calls.at(-1).headers.has(key), `unexpected credential for ${url}`);
    }
    setApiToken("test-only", "bearer");
    await tasksApi.get("t");
    assert(calls.at(-1).headers.get("Authorization") === "Bearer test-only", "opt-in bearer");
  } finally {
    setApiToken(null);
    globalThis.fetch = original;
  }
}

function subscriptions() {
  assert(toWebSocketUrl("/api/ws/events", "https://example.test") === "wss://example.test/api/ws/events", "WSS URL");
  const sockets = [];
  const client = createRealtime({ openSocket() {
    const socket = {
      readyState: 1, sent: [],
      send(raw) { this.sent.push(JSON.parse(raw)); },
      emit(frame) { this.onmessage({ data: JSON.stringify(frame) }); },
      close(code) { this.readyState = 3; this.onclose({ code }); },
    };
    sockets.push(socket);
    return socket;
  } });
  const page = new AbortController();
  let events = 0;
  let resyncs = 0;
  try {
    const off = client.subscribe(["tasks", "queue"], () => events++, () => resyncs++, { signal: page.signal });
    client.subscribe(["queue", "agents"], () => events++, () => resyncs++, { signal: page.signal });
    const first = sockets[0];
    assert(sockets.length === 1 && first.sent.length === 0, "wait for ready, one shared socket");
    first.emit({ type: "ready" });
    assert(first.sent[0].topics.join() === "agents,queue,tasks", "sorted topic union");
    first.emit({ type: "heartbeat" });
    assert(first.sent.at(-1).op === "pong", "heartbeat");
    first.emit({ type: "event", topics: ["tasks", "queue"], name: "task.deleted" });
    first.emit({ type: "resync_required", topics: ["agents"] });
    assert(events === 2 && resyncs === 1, "topic intersection and single dispatch");
    off(); off();
    assert(first.sent.at(-1).topics.join() === "agents,queue", "idempotent unsubscribe");
    first.close(4401);
    assert(client.status === "offline", "auth failure stops reconnecting");
    client.reconnect();
    sockets[1].emit({ type: "ready" });
    first.emit({ type: "resync_required" });
    assert(client.status === "connected" && resyncs === 2, "reconnect resync and stale frame rejection");
  } finally {
    page.abort();
  }
  assert(client.status === "idle" && sockets.at(-1).readyState === 3, "release last socket");
}

async function pageState() {
  const page = new AbortController();
  const store = createRequestState(null, { signal: page.signal });
  let finish;
  const old = store.run(() => new Promise((resolve) => { finish = resolve; }));
  await store.run(() => "new");
  finish("old");
  assert((await old) === undefined && store.state.data === "new", "ignore stale completion");
  await store.run(() => { throw new Error("unavailable"); });
  assert(store.state.data === "new" && store.state.error.message === "unavailable", "keep last good data");
  const slices = await loadSlices(() => 1, { broken() { throw new Error("broken"); }, ok: () => 2 });
  assert(slices.core.ok && slices.optional.ok.value === 2 && !slices.optional.broken.ok, "partial failure isolation");
  const draft = applyServerValue(editDirtyField(createDirtyFieldState("server", 1), "local"), "changed", 2);
  assert(draft.value === "local" && draft.conflict.serverVersion === 2, "preserve dirty edits");

  let check;
  let prompts = 0;
  const guard = createUnsavedChangesGuard({
    signal: page.signal,
    beforeLeave(fn) { check = fn; return () => { check = null; }; },
    confirm: async () => { prompts++; return false; },
  });
  try {
    assert(check() === true, "clean guard");
    guard.setEnabled(true);
    const decisions = await Promise.all([check(), check()]);
    assert(prompts === 1 && decisions.every((ok) => !ok), "single pending confirmation");
  } finally {
    page.abort();
  }
  assert(!check, "guard disposal");
}

function helpers() {
  assert(taskPresentation("FAILED").needsAttention && taskPresentation("PUBLISHED").terminal, "task flags");
  assert(presentTaskError("model_not_found").title === "翻译模型当前不可用", "task error");
  assert(jobStatusLabel("new_state") === "状态未知", "unknown job");
  assert(normalizeYouTubeSubtitleMode(null, false) === "off", "legacy preference");
  assert(subtitleProgress({ stage: "subtitle", state: "running", subtitle_progress: 94 }) === "正在排版并生成字幕", "subtitle stage");
  assert(new Set(Array.from({ length: 25 }, createYouDubOperationKey)).size === 25, "unique dubbing keys");
  const assets = ["video_final", "video_raw", "video_dubbed"].map((kind, i) => ({ task_id: "t", kind, storage_key: `k${i}` }));
  const job = { task_id: "t", status: "succeeded", output: { video_key: "k2", subtitle_video_key: "k1" } };
  const parts = buildBilibiliMultipartParts([job], assets).video_parts;
  assert(parts.map((part) => part.video.key).join() === "k0,k2", "P1/P2 raw input");
  let rejected = false;
  try { buildBilibiliMultipartParts([{ ...job, task_id: "other" }], assets); } catch { rejected = true; }
  assert(rejected, "reject foreign P2");
}

export async function runDataTests() {
  await transport();
  subscriptions();
  await pageState();
  helpers();
  return "PASS: transport, subscriptions, page state, helpers";
}
