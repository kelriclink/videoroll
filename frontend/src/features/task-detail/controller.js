import { publishApi, renderManagementApi, request, subtitleApi, tasksApi, translateApi } from "../../api.js";
import { createRequestState } from "../../lib/requestState.js";
import { createUnsavedChangesGuard } from "../../lib/unsavedChanges.js";
import { beforeLeave } from "../../router.js";

const snapshot = ["task", "assets", "subtitles", "jobs", "batches", "download"];
const names = {
  task: "任务", assets: "媒体资产", subtitles: "字幕记录", jobs: "投稿记录", batches: "投稿批次", download: "下载进度",
  review: "审核", accounts: "社交账号", platforms: "启用平台", dub: "配音记录", engine: "配音引擎", draft: "投稿草稿",
  playout: "播控", models: "语音模型", profile: "自动配置", translation: "翻译配置", providers: "模型服务",
  render: "渲染遥测", alerts: "告警", quality: "质量报告", context: "翻译上下文",
};
const lists = new Set(["assets", "subtitles", "jobs", "batches", "dub", "playout", "render", "alerts", "models", "providers", "accounts"]);
const entities = new Map([["asset", "assets"], ["subtitle_job", "subtitles"], ["publish_job", "jobs"], ["publish_batch", "batches"]]);
const byDate = (a, b) => (Date.parse(b.created_at) - Date.parse(a.created_at)) || String(b.id).localeCompare(String(a.id));
const older = (next, current) => Date.parse(next?.updated_at) < Date.parse(current?.updated_at);

// One controller per mount, never per tab. Each slice owns its request generation;
// journal only the WS changes concurrent with that slice's HTTP snapshot.
export function createTaskController({ root, params: { taskId: id }, signal: pageSignal, feedback, realtime }) {
  const scope = new AbortController();
  const { signal } = scope;
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm, title: "任务仍有未保存的修改" });
  const dirty = new Set();
  const states = new Map();
  const journals = new Map();
  const listeners = [];
  const pending = new Set();
  const timers = [];
  const loaded = new Set();
  const data = { tab: "overview", busy: false, errors: {}, task: null };
  for (const name of lists) data[name] = [];
  const loaders = {
    task: tasksApi.get, assets: tasksApi.assets, subtitles: tasksApi.subtitleJobs, jobs: tasksApi.publishJobs,
    batches: tasksApi.publishBatches, review: tasksApi.publishReview, download: tasksApi.youtubeDownloadProgress,
    dub: tasksApi.dubbingJobs, playout: tasksApi.playoutAssets, draft: publishApi.getDraft,
    quality: subtitleApi.quality, context: subtitleApi.translationContext,
    accounts: (_, opts) => publishApi.accounts(opts), platforms: (_, opts) => publishApi.platformSettings(opts),
    engine: (_, opts) => request("/settings/dubbing", opts), profile: (_, opts) => subtitleApi.autoProfile(opts),
    models: (_, opts) => subtitleApi.models(opts), providers: (_, opts) => translateApi.modelProviders(opts),
    translation: (_, opts) => subtitleApi.translationSettings(opts),
    render: (taskId, opts) => renderManagementApi.executions({ taskId, limit: 30, ...opts }),
    alerts: (task_id, opts) => request("/operations/alerts", { query: { status: "active", task_id, limit: 50 }, ...opts }),
  };
  const available = key => loaded.has(key) && !data.errors[key];
  const ready = () => !signal.aborted && available("task") && !!data.task;
  const youtube = () => data.task?.source_type === "youtube" && !!data.task.source_url?.trim();
  const assets = kind => data.assets.filter(asset => asset.kind === kind);
  const controller = { id, data, signal, feedback, names, watch, set, load, refresh, write, mark, assets, youtube, available, ready, start, dispose };

  function mark(group, changed) {
    if (changed) dirty.add(group);
    else dirty.delete(group);
    guard.setEnabled(dirty.size > 0);
  }
  function watch(keys, fn) {
    listeners.push({ keys: keys.split(" "), fn });
  }
  function notify(key) {
    if (signal.aborted) return;
    if (!pending.size) queueMicrotask(() => {
      if (signal.aborted) return;
      const changes = new Set(pending);
      pending.clear();
      for (const { keys, fn } of listeners) if (keys.some(k => changes.has(k))) fn(changes);
    });
    pending.add(key);
  }
  function put(key, value) {
    if (signal.aborted) return;
    const changed = JSON.stringify(value) !== JSON.stringify(data[key]) || !loaded.has(key);
    data[key] = value;
    loaded.add(key);
    if (data.errors[key]) { delete data.errors[key]; notify("errors"); }
    if (changed) notify(key);
  }
  // Explicit writes supersede stale GETs for the same entity only.
  function set(key, value) {
    states.get(key)?.cancel();
    journals.delete(key);
    put(key, value);
  }
  function end(message) {
    dispose();
    controller.onDeleted(message);
  }
  function normalize(key, value) {
    if (key === "task" && (value?.id !== id || !value.status)) throw new Error("任务 ID 或状态不正确");
    if (lists.has(key)) {
      if (!Array.isArray(value)) throw new Error("接口没有返回列表");
      value = value.filter(row => row && typeof row === "object" && (row.task_id == null || row.task_id === id));
      if (["subtitles", "dub", "jobs", "batches", "assets"].includes(key)) {
        value = value.filter(row => row.id && (key !== "assets" || typeof row.storage_key === "string"));
        if (key === "subtitles") {
          // Mirrors of a retried job share its id. Count a job at most once;
          // distinct ids can legitimately be queued and running in parallel.
          const latest = new Map();
          for (const job of value) {
            const previous = latest.get(job.id);
            if (!previous || older(previous, job)) latest.set(job.id, job);
          }
          value = [...latest.values()];
        }
        value.sort(byDate);
      }
    } else if (value?.task_id != null && value.task_id !== id) throw new Error("返回数据不属于此任务");
    if (key === "platforms" && !value?.platforms) throw new Error("平台配置不可用");
    if (key === "draft" && (!value || !("meta" in value))) throw new Error("投稿草稿格式错误");
    return value;
  }
  async function load(key, force = false) {
    if (signal.aborted) return;
    if (!states.has(key)) states.set(key, createRequestState(null, { signal }));
    const state = states.get(key);
    if (state.state.loading && !force) return;
    const patches = [];
    journals.set(key, patches);
    const result = await state.run(async signal => normalize(key, await loaders[key](id, { signal })));
    if (!result || signal.aborted || journals.get(key) !== patches) return;
    journals.delete(key);
    if (result.error) {
      if (key === "task" && result.error.status === 404) return end("任务不存在或已被删除");
      data.errors[key] = result.error.message;
      notify("errors");
      return;
    }
    let next = result.data;
    if (["task", "download"].includes(key) && older(next, data[key])) next = data[key];
    if (key === "subtitles") {
      // A delayed replica may still report an earlier status for the same id.
      const current = new Map(data.subtitles.map(row => [row.id, row]));
      next = next.map(row => older(row, current.get(row.id)) ? current.get(row.id) : row);
    }
    for (const apply of patches) next = apply(next);
    put(key, next);
    return next;
  }
  function refresh(keys = snapshot) {
    return Promise.all(keys.map(key => load(key, true)));
  }
  function patch(key, apply) {
    journals.get(key)?.push(apply);
    if (loaded.has(key)) {
      const next = apply(data[key]);
      if (next !== data[key]) { data[key] = next; notify(key); }
    }
  }
  function receive({ name, data: row, entity_id }) {
    if (signal.aborted || !row || (row.task_id != null && row.task_id !== id)) return;
    const itemId = row.id ?? entity_id;
    if (name === "task.deleted" && itemId === id) return end("任务已被删除");
    if (name === "task.updated" && itemId === id) return patch("task", task => older(row, task) ? task : { ...task, ...row, id });
    if (name === "youtube_download.progress" && (row.task_id ?? entity_id) === id) {
      return patch("download", current => older(row, current) ? current : row);
    }
    if (name === "log.updated") return controller.scheduleLog();
    const [entity, verb] = name.split(".");
    const key = entities.get(entity);
    const remove = verb === "deleted";
    if (!key || !itemId || (!remove && (verb !== "updated" || row.task_id !== id))) return;
    const previous = data[key].find(entry => entry.id === itemId);
    if (!remove && older(row, previous)) return;
    patch(key, rows => {
      const current = rows.find(entry => entry.id === itemId);
      const others = rows.filter(entry => entry.id !== itemId);
      if (remove) return others;
      if (older(row, current)) return rows;
      const next = { ...current, ...row, id: itemId };
      if (key === "assets" && !next.storage_key) return rows;
      return [...others, next].sort(byDate);
    });
    if (key === "jobs" && (remove || (row.platform ?? previous?.platform) === "bilibili")) {
      patch("task", task => {
        if (!remove && row.upload_active) return { ...task, bilibili_upload: { job_id: itemId, progress: row.upload_progress } };
        if ((remove || row.upload_active === false) && task.bilibili_upload?.job_id === itemId) return { ...task, bilibili_upload: null };
        return task;
      });
    }
  }
  async function write(title, operation, confirm) {
    if (data.busy || !ready()) return;
    set("busy", true);
    try {
      if (confirm && !await feedback.confirm({ title, tone: "warning", ...confirm, signal })) return;
      if (!ready()) return;
      const message = await operation();
      if (!signal.aborted && message !== false) feedback.toast({ kind: "success", title, message });
    } catch (error) {
      if (signal.aborted) return;
      feedback.toast({ kind: "error", title: "操作未完成", message: error.message });
      void refresh();
      controller.scheduleLog();
    } finally {
      if (!signal.aborted) set("busy", false);
    }
  }
  function start() {
    controller.reload = () => refresh(Object.keys(loaders).filter(key => !["engine", "quality", "context"].includes(key)
      || (key === "engine" ? data.tab === "subtitle" : states.has(key))));
    const resync = () => refresh();
    realtime.subscribe([`task:${id}`], receive, resync, { signal });
    void controller.reload();
    timers.push(setInterval(() => load("render"), 3000), setInterval(() => {
      void load("dub");
      if (data.tab === "subtitle") void load("engine");
    }, 5000), setInterval(() => {
      void load("alerts");
      if (data.task?.scheduling && data.tab === "overview" && !document.hidden) snapshot.forEach(key => load(key));
    }, 30000));
    watch("tab", () => { if (data.tab === "subtitle") void load("engine"); });
    watch("busy errors task", () => {
      for (const node of root.querySelectorAll("[data-write]")) node.disabled = data.busy || !ready() || node.dataset.blocked === "true";
    });
    for (const { keys } of listeners) keys.forEach(notify);
  }
  function dispose() {
    scope.abort();
    timers.forEach(clearInterval);
    listeners.length = 0;
    journals.clear();
    pageSignal.removeEventListener("abort", dispose);
  }
  pageSignal.addEventListener("abort", dispose, { once: true });
  return controller;
}
