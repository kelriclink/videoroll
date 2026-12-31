import { renderManagementApi as api, systemOverview, systemResources } from "../api.js";
import { Button, ButtonLink, Metric, PageHeader, Section, SectionHeader, el, pageStyles } from "../components/ui.js";
import { createRequestState, loadSlices } from "../lib/requestState.js";
import { createUnsavedChangesGuard } from "../lib/unsavedChanges.js";
import { beforeLeave } from "../router.js";
import { caption, keyedList, text, warning } from "./render-tools/dom.js";
import { executionPanel } from "./render-tools/executions.js";
import { admission, localNode } from "./render-tools/localNode.js";
import { activeStates, available } from "./render-tools/telemetry.js";
import { enrollmentPanel, workerCard } from "./render-tools/workers.js";

function remoteAdmission(worker) {
  if (worker.stale === true || worker.enabled === false || worker.credential_active === false || worker.status === "offline") return "offline";
  if (worker.draining === true || worker.status === "draining") return "draining";
  if (worker.status === "paused") return "paused";
  if (worker.stale !== false || worker.enabled !== true || worker.credential_active !== true || worker.draining !== false
    || !["online", "idle", "busy"].includes(worker.status)) return "unknown";
  return "online";
}

function metrics({ local_render: local } = {}, workers, executions) {
  // A fresh heartbeat is observable even while admission is paused/disabled.
  // available_slots is arithmetic headroom, not permission to claim a job.
  const online = workers?.filter(w => w.stale === false) ?? [];
  const active = executions && local?.admitted != null ? executions.filter(e => activeStates.has(e.state)).length + local.admitted : null;
  const cutoff = Date.now() - 3600_000;
  const failures = executions && local?.failures_1h != null ? executions.filter(e => ["failed", "lost"].includes(e.state) && Date.parse(e.finished_at ?? e.heartbeat_at ?? e.started_at) >= cutoff).length + local.failures_1h : null;
  const schedulable = online.filter(w => remoteAdmission(w) === "online");
  const { state } = admission(local);
  const capacity = schedulable.reduce((n, w) => n + w.max_concurrency, state === "online" ? local.capacity : 0);
  const free = schedulable.reduce((n, w) => n + available(w), state === "online" ? Math.max(0, local.capacity - local.admitted) : 0);
  const known = workers && state !== "unknown" && !workers.some(w => remoteAdmission(w) === "unknown")
    && schedulable.every(w => Number.isInteger(w.max_concurrency) && w.max_concurrency >= 0 && Number.isFinite(available(w)) && available(w) >= 0
      && (w.available_slots != null || (Number.isInteger(w.active_jobs) && w.active_jobs >= 0)))
    && (state !== "online" || (Number.isInteger(local.capacity) && local.capacity >= 0 && Number.isInteger(local.admitted) && local.admitted >= 0))
    && Number.isFinite(free) && Number.isFinite(capacity);
  const count = online.length + Number(local?.online === true);
  const paused = online.filter(w => remoteAdmission(w) === "paused").length, draining = online.filter(w => remoteAdmission(w) === "draining").length;
  return [Metric({ label: "在线节点", value: !workers || workers.some(w => typeof w.stale !== "boolean") || typeof local?.online !== "boolean" ? "未知" : `${count} / ${workers.length + 1}`, tone: count ? "success" : "warning",
    detail: `按心跳统计，不代表可接单 · 远端暂停 ${paused} · 排空 ${draining}` }),
    Metric({ label: "已领取任务", value: active ?? "—", detail: "含等待硬件的任务", tone: active ? "info" : "neutral" }),
    Metric({ label: "空闲 / 可调度并发", value: known ? `${free} / ${capacity}` : "未知", tone: known && !capacity ? "warning" : "neutral",
      detail: known ? capacity ? "仅统计可接收新任务的节点" : "暂无可调度容量" : "节点或准入采样不完整" }),
    Metric({ label: "近 1 小时异常", value: failures ?? "—", tone: failures == null ? "neutral" : failures ? "danger" : "success", detail: "远端仅统计最近读取的执行记录" })];
}

export default function RenderManagementPage({ root, signal, feedback, realtime }) {
  root.classList.add("rm");
  pageStyles(new URL("./RenderManagementPage.css", import.meta.url), { signal });
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm });
  const changes = new Set();
  function dirty(key, value) {
    if (value) changes.add(key);
    else changes.delete(key);
    guard.setEnabled(changes.size > 0);
  }
  const remote = createRequestState(null, { signal }), local = createRequestState(null, { signal });
  let workers, records, connection, overview, sample, writing = false;
  const options = { signal, act, dirty, busy: () => writing, drafts: new Map() };
  options.pair = enrollmentPanel(options);
  const executions = executionPanel(options);
  const host = localNode({ signal, feedback, onDirty: value => dirty("gpu", value) });
  const grid = el("div", { className: "rm-grid" });
  const cards = keyedList(grid, row => workerCard(options, row.item.id));
  const localIssue = el("div", { hidden: true }), remoteIssue = el("div", { hidden: true }), empty = caption("读取远程节点…");
  const counts = Section({ className: "rm-metrics" });
  root.append(PageHeader({ title: "渲染节点", description: "管理渲染容量、当前任务和 GPU 分配。任务顺序与优先级仍在处理队列中管理。",
    actions: [ButtonLink({ to: "/queue/render", children: "处理队列" }), Button({ children: "刷新", onClick: reload })] }),
  remoteIssue, counts, Section({ className: "vr-stack", children: [SectionHeader({ title: "节点", description: "“停止接收新任务”不会中断当前渲染；关闭节点会阻止它领取后续任务。" }),
    localIssue, host.node, empty, grid] }), executions.node, options.pair.node);

  function showCounts() {
    counts.replaceChildren(...metrics(overview, workers, records));
    text(empty, workers ? `暂无远程渲染节点。${admission(overview?.local_render).label}。可通过下方配对功能添加节点。` : "远程节点尚未就绪。");
  }
  function showRemote() {
    const byWorker = new Map();
    for (const item of records ?? []) {
      if (!activeStates.has(item.state)) continue;
      if (!byWorker.has(item.worker_id)) byWorker.set(item.worker_id, []);
      byWorker.get(item.worker_id).push(item);
    }
    cards.sync((workers ?? []).map(item => ({ item, executions: byWorker.get(item.id) ?? [] })), row => row.item.id);
    empty.hidden = !!workers?.length;
    executions.update(records);
    options.pair.update(connection);
    showCounts();
  }

  async function act(title, send, confirm) {
    if (writing || signal.aborted) return;
    writing = true;
    showRemote();
    try {
      if (confirm && !await feedback.confirm({ ...confirm, signal })) return;
      if (signal.aborted) return;
      const result = await send();
      if (signal.aborted) return;
      feedback.toast({ kind: "success", title });
      // Invalidate any read started before this write, even on a slow network.
      await readRemote();
      return result ?? true;
    } catch (error) {
      if (!signal.aborted) feedback.toast({ kind: "error", title: "渲染管理操作未完成", message: error.message });
    } finally {
      writing = false;
      if (!signal.aborted) showRemote();
    }
  }

  async function readRemote() {
    const result = await remote.run(signal => loadSlices(() => api.workers({ signal }), {
      records: () => api.executions({ signal, limit: 100 }), connection: () => api.connection({ signal }),
    }));
    if (!result || signal.aborted) return;
    const { core, optional } = result.data;
    const errors = [];
    const validList = value => Array.isArray(value) && value.every(item => typeof item?.id === "string" && item.id);
    if (core.ok && validList(core.value)) workers = core.value;
    else errors.push(`远程节点：${core.error?.message ?? "无效列表"}`);
    if (optional.records.ok && validList(optional.records.value)) records = optional.records.value;
    else errors.push(`执行记录：${optional.records.error?.message ?? "无效列表"}`);
    if (optional.connection.ok && typeof optional.connection.value?.server_url === "string") connection = optional.connection.value;
    else errors.push(`节点接口：${optional.connection.error?.message ?? "无效配置"}`);
    warning(remoteIssue, errors.join("；"), "渲染管理部分数据未能刷新，已保留成功快照");
    showRemote();
  }
  function acceptSample(next) {
    if (next && !(Date.parse(next.sampled_at) < Date.parse(sample?.sampled_at))) sample = next;
  }
  async function readLocal() {
    const result = await local.run(signal => loadSlices(() => systemOverview({ signal }), { resources: () => systemResources({ signal }) }));
    if (!result || signal.aborted) return;
    const { core, optional } = result.data;
    if (core.ok && core.value) overview = core.value;
    if (optional.resources.ok) acceptSample(optional.resources.value);
    warning(localIssue, core.error ?? optional.resources.error, "部分采样失败；以下可能是最近一次成功的快照，请参考采样时间。");
    host.update(overview);
    host.resources(sample);
    showCounts();
  }
  function reload() { void readRemote(); void readLocal(); }
  host.update();
  showRemote();
  reload();
  realtime.subscribe(["resources"], event => {
    if (event.name !== "system.resources.sample") return;
    acceptSample(event.data);
    host.resources(sample);
  }, reload, { signal });
  const remoteTimer = setInterval(() => { if (!remote.state.loading && !writing) void readRemote(); }, 3000);
  const localTimer = setInterval(() => { if (!local.state.loading) void readLocal(); }, 5000);
  return () => { clearInterval(remoteTimer); clearInterval(localTimer); };
}
