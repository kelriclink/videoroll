import { request } from "../api.js";
import { Button, Field, InlineNotice, Input, Metric, PageHeader, Section, SectionHeader, TechnicalDetails, el, pageStyles } from "../components/ui.js";
import { createRequestState } from "../lib/requestState.js";
import { createUnsavedChangesGuard } from "../lib/unsavedChanges.js";
import { beforeLeave } from "../router.js";
import { actions, caption, text, warning } from "./render-tools/dom.js";
import { brokerPanel, taskTable } from "./render-tools/queueView.js";

const base = "/subtitle/task_queue";
const isDubbing = t => t.stage === "dubbing" || t.stage === "waiting_dubbing";
const indexed = items => new Map(items.map(t => [t.task_id, t]));
const validBroker = data => Array.isArray(data?.queues) && data.queues.every(q => typeof q?.name === "string")
  && (data.warnings == null || Array.isArray(data.warnings));

// Job events only describe a subset of a row. Never merge a previous attempt
// into a new one, and never infer queue membership from a terminal event.
function patchJob(item, event) {
  const d = event.data;
  const subtitle = event.name.startsWith("subtitle_job.");
  const id = d.id ?? event.entity_id;
  if (!item || !id || id !== (subtitle ? item.subtitle_job_id : item.render_job_id)) return null;
  if (Date.parse(d.updated_at) < Date.parse(item.updated_at)) return item;
  const running = d.status === "running";
  return { ...item, state: d.status, stage: running ? (subtitle ? "subtitle" : "render") : item.stage,
    progress: Number.isFinite(d.progress) ? d.progress : item.progress,
    error_message: running ? null : item.error_message,
    historical_error: typeof d.error_message === "string" ? d.error_message : item.historical_error,
    waiting_reason: running && item.gpu_admission_wait_ms == null ? null : item.waiting_reason,
    updated_at: d.updated_at ?? item.updated_at };
}

function pausedNotice({ pause_info: info }, running) {
  const automatic = info?.source === "repeated_error";
  return InlineNotice({ title: automatic ? "重复错误触发自动暂停" : running ? "正在安全暂停处理队列" : "处理队列已暂停", children: [
    automatic && el("p", {}, `阶段 ${info.stage} 在 ${info.window_seconds} 秒内有 ${info.count} 个不同任务报告相同错误。请检查任务错误后手动恢复。`),
    "不再领取新任务。可恢复任务保留原工作流及断点，已开始的外部投稿或远程执行安全结算后停止。点击“恢复全部任务”继续。",
  ] });
}

export default function RenderQueuePage({ root, signal, feedback, realtime }) {
  pageStyles(new URL("./RenderQueuePage.css", import.meta.url), { signal });
  root.classList.add("rq");
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm });
  const queue = createRequestState(null, { signal }), broker = createRequestState(null, { signal });
  const view = { paused: false, dubbingOnly: false };
  let settings, tasks = new Map(), dubbing = new Map(), explicitDubbing, running, queued;
  let snapshot = null, brokerError, dirty = false, saving = false, pausing = false;
  let frame, refreshTimer, pendingRead = false, dubbingRemoved = false;
  const changed = new Set(), duringRead = new Map();
  const table = taskTable(view), health = brokerPanel();
  const issue = el("div", { hidden: true }), notice = el("div", { hidden: true });
  const pause = Button({ tone: "primary", disabled: true, children: "暂停全部任务", onClick: togglePause });
  const refresh = Button({ children: "刷新", onClick: reload });
  const input = Input({ type: "number", step: 1, min: 1, max: 16, required: true, disabled: true, onInput() {
    dirty = input.value !== String(settings.download_concurrency);
    controls();
  } });
  const save = Button({ tone: "primary", children: "保存", disabled: true, onClick: saveConcurrency });
  const scheduler = caption(), slots = caption(), title = el("span"), status = caption("加载中…");
  const showAll = Button({ hidden: true, children: "查看全部", onClick: toggleDubbing });
  const values = [0, 1, 2, 3, 4].map(() => el("span", {}, "—"));
  const dubStats = caption();
  const filter = el("button", { className: "rq-dubbing", type: "button", "aria-pressed": false, onClick: toggleDubbing },
    Metric({ label: "中文配音（点击查看）", value: values[4] }), dubStats);
  const current = Section({ className: "vr-stack rq-current", children: [
    SectionHeader({ title, description: "仅显示正在处理或等待处理的业务阶段，并按任务去重。", actions: showAll }), status, table.node,
  ] });
  root.append(PageHeader({ title: "处理队列", description: "查看正在执行和等待处理的业务阶段。底层调度器、作业 ID 与原始错误放在技术详情中。",
    actions: [pause, refresh] }), notice, issue,
    Section({ className: "vr-stack", children: [el("div", { className: "rq-metrics" },
      ["正在处理", "等待处理", "正在下载", "等待下载"].map((label, i) => Metric({ label, value: values[i], tone: i ? "neutral" : "info" })), filter,
      actions(Field({ label: "同时下载任务上限", children: input }), save)),
    TechnicalDetails({ summary: "调度器信息", children: [scheduler, slots, "任务优先级只在创建或恢复工作流时映射到调度器；已提交执行不会伪装成可实时重排。"] }),
    ] }), health.node, current);

  function controls() {
    pause.disabled = !settings || pausing;
    text(pause, pausing ? "正在保存…" : view.paused ? "恢复全部任务" : "暂停全部任务");
    save.disabled = !dirty || saving;
    input.disabled = !settings || saving;
    text(save, saving ? "保存中…" : "保存");
    guard.setEnabled(dirty);
  }
  async function togglePause() {
    if (!settings || pausing) return;
    pausing = true;
    controls();
    try {
      const paused = !view.paused;
      await request(`${base}/pause`, { method: "PUT", json: { paused }, signal });
      if (signal.aborted) return;
      feedback.toast({ kind: "success", title: paused ? "已请求暂停调度" : "已请求恢复调度" });
      await readQueue();
    } catch (error) {
      if (!signal.aborted) feedback.toast({ kind: "error", title: "暂停状态未能更新", message: error.message });
    } finally { pausing = false; controls(); }
  }
  async function saveConcurrency() {
    if (saving || !dirty || !input.reportValidity()) return;
    saving = true;
    controls();
    try {
      await request(`${base}/settings`, { method: "PUT", json: { max_concurrent: input.valueAsNumber }, signal });
      if (signal.aborted) return;
      dirty = false;
      feedback.toast({ kind: "success", title: "设置已保存，新下载任务自动按此并发数调度" });
      await readQueue();
    } catch (error) {
      if (!signal.aborted) feedback.toast({ kind: "error", title: "下载设置保存失败", message: error.message });
    } finally { saving = false; controls(); }
  }

  function toggleDubbing() {
    view.dubbingOnly = !view.dubbingOnly;
    renderList();
    current.scrollIntoView({ block: "start", behavior: "smooth" });
  }
  function renderList() {
    const only = view.dubbingOnly;
    const rows = only ? dubbing : tasks;
    text(title, only ? "当前配音任务" : "当前任务");
    showAll.hidden = !only;
    filter.setAttribute("aria-pressed", String(only));
    table.node.hidden = !rows.size;
    text(status, !settings ? queue.state.error ? "暂无可用数据" : "加载中…" : rows.size ? "" : only ? "暂无正在处理或等待的配音任务" : "暂无");
    table.sync([...rows.values()]);
  }

  const dubCounts = { running: 0, queued: 0, ready: 0 };
  function countDub(item, delta) {
    const key = item.local_render_ready ? "ready" : item.state;
    if (Object.hasOwn(dubCounts, key)) dubCounts[key] += delta;
  }
  function showCounts() {
    text(values[0], running);
    text(values[1], queued);
    text(values[4], dubbing.size);
    const gpu = settings.dubbing_slots ?? 1, cpu = settings.dubbing_cpu_extra ?? 0;
    text(dubStats, `配音运行 ${dubCounts.running} / ${gpu + cpu} · GPU 准入 ${gpu} · CPU 额外 ${cpu} · 等待配音 ${dubCounts.queued} · P2 渲染 ${dubCounts.ready}`);
  }
  function applyJob(event) {
    const id = event.data.task_id;
    const old = tasks.get(id), next = patchJob(old, event);
    if (!next) return false;
    if (old === next) return true;
    tasks.set(id, next);
    running += Number(next.state === "running") - Number(old.state === "running");
    queued += Number(next.state === "queued") - Number(old.state === "queued");
    const dub = dubbing.get(id);
    if (dub) {
      const updated = explicitDubbing ? patchJob(dub, event) : isDubbing(next) ? next : null;
      if (updated || !explicitDubbing) {
        countDub(dub, -1);
        if (updated) { dubbing.set(id, updated); countDub(updated, 1); }
        else { dubbing.delete(id); dubbingRemoved = true; }
      }
    }
    changed.add(id);
    return true;
  }
  function flush() {
    frame = undefined;
    if (!changed.size) return;
    showCounts();
    if (view.dubbingOnly && dubbingRemoved) renderList();
    else for (const id of changed) {
      const row = (view.dubbingOnly ? dubbing : tasks).get(id);
      if (row) table.update(row);
    }
    dubbingRemoved = false;
    changed.clear();
  }

  async function readQueue() {
    duringRead.clear();
    const result = await queue.run(async signal => {
      const data = await request(base, { query: { limit: 2000 }, signal });
      const valid = items => Array.isArray(items) && items.every(t => typeof t?.task_id === "string" && t.task_id);
      if (!valid(data?.tasks) || (data.dubbing_tasks != null && !valid(data.dubbing_tasks)) || !data.settings ||
        !Number.isFinite(data.running_count) || !Number.isFinite(data.queued_count)) throw new Error("队列快照格式错误");
      return data;
    });
    if (!result || signal.aborted) return;
    if (pendingRead) { pendingRead = false; scheduleRead(); }
    warning(issue, result.error, settings ? "处理队列未能刷新，已保留最后一次成功读取的状态" : "处理队列未能读取");
    if (result.error) { if (!settings) renderList(); return; }
    const data = result.data;
    settings = data.settings;
    view.paused = settings.paused === true;
    running = data.running_count;
    queued = data.queued_count;
    tasks = indexed(data.tasks);
    explicitDubbing = Array.isArray(data.dubbing_tasks);
    dubbing = indexed(explicitDubbing ? data.dubbing_tasks : data.tasks.filter(isDubbing));
    dubCounts.running = dubCounts.queued = dubCounts.ready = 0;
    for (const item of dubbing.values()) countDub(item, 1);
    // An HTTP read can finish after a more recent progress frame.
    for (const event of duringRead.values()) applyJob(event);
    duringRead.clear();
    changed.clear();
    dubbingRemoved = false;
    if (!dirty && input.value !== String(settings.download_concurrency)) input.value = settings.download_concurrency ?? "";
    controls();
    notice.hidden = !view.paused;
    if (view.paused) notice.replaceChildren(pausedNotice(settings, running));
    text(values[2], `${settings.active_downloads ?? "—"} / ${settings.download_concurrency ?? "—"}`);
    text(values[3], settings.pending_downloads);
    text(scheduler, `调度器：${settings.scheduler ?? "—"}`);
    text(slots, `字幕 Worker 槽位：${settings.subtitle_worker_slots ?? "—"}`);
    showCounts();
    renderList();
    health.update(snapshot, settings.scheduler, brokerError);
  }

  function showBroker(data, error) {
    if (data && !(Date.parse(data.observed_at) < Date.parse(snapshot?.observed_at))) snapshot = data;
    brokerError = error;
    health.update(snapshot, settings?.scheduler, error);
  }
  async function readBroker() {
    const result = await broker.run(async signal => {
      const data = await request(`${base}/broker`, { signal });
      if (!validBroker(data)) throw new Error("无效的队列指标");
      return data;
    });
    if (result && !signal.aborted) showBroker(result.error ? null : result.data, result.error);
  }
  function reload() { void readQueue(); void readBroker(); }
  function scheduleRead() {
    if (refreshTimer) return;
    refreshTimer = setTimeout(() => {
      refreshTimer = undefined;
      if (queue.state.loading) pendingRead = true;
      else void readQueue();
    }, 250);
  }
  function eventReceived(event) {
    const { data, name } = event;
    if (name === "queue.broker.snapshot" && validBroker(data)) {
      broker.cancel();
      showBroker(data);
      scheduleRead();
    } else if (name.startsWith("subtitle_job.") || name.startsWith("render_job.")) {
      if (name.endsWith(".deleted") || !["running", "queued"].includes(data.status)) return scheduleRead();
      if (queue.state.loading) {
        const key = `${data.task_id}:${data.id ?? event.entity_id}`;
        const previous = duringRead.get(key);
        if (!(Date.parse(data.updated_at) < Date.parse(previous?.data.updated_at))) duringRead.set(key, event);
      }
      if (!applyJob(event)) return scheduleRead();
      frame ??= requestAnimationFrame(flush);
    } else if (["task.updated", "task.deleted", "task_queue.changed"].includes(name)) scheduleRead();
  }
  renderList();
  showBroker(null);
  reload();
  realtime.subscribe(["queue"], eventReceived, reload, { signal });
  const timer = setInterval(() => { if (!queue.state.loading) void readQueue(); }, 5000);
  return () => { clearInterval(timer); clearTimeout(refreshTimer); cancelAnimationFrame(frame); };
}
