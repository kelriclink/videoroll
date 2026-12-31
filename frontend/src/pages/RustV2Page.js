// This opt-in console never sends a request to the production API.
import { rustV2Request as api } from "../api.js";
import { Button, InlineNotice, Input, Metric, PageHeader, Section, SectionHeader, el, pageStyles } from "../components/ui.js";
import { createRequestState, loadSlices } from "../lib/requestState.js";
import { createUnsavedChangesGuard } from "../lib/unsavedChanges.js";
import { beforeLeave } from "../router.js";
import { actions, caption, date, keyedList, text, warning } from "./render-tools/dom.js";
import { subtitlePanel, timeline } from "./render-tools/v2Review.js";

const segment = encodeURIComponent;
const noPublish = () => ({ auto_publish: false, auto_publish_platforms: [] });

function age(seconds) {
  if (!Number.isFinite(seconds)) return "—";
  if (seconds < 60) return `${Math.floor(seconds)} 秒`;
  return seconds < 3600 ? `${Math.floor(seconds / 60)} 分` : `${(seconds / 3600).toFixed(1)} 小时`;
}

function auditView(data) {
  return [el("div", { className: "v2-metrics" },
    Metric({ label: "原版路由声明", value: data.legacy_route_declarations }), Metric({ label: "原版前端 API 引用", value: data.frontend_url_references }),
    Metric({ label: "Rust 原生适配入口", value: data.native_v1_adapters }), Metric({ label: "已完成全面契约验收", value: data.fully_verified_legacy_routes })),
  el("div", { className: "v2-grid" }, data.services?.map(s => el("div", { className: "v2-card" }, el("strong", {}, s.service),
    caption(`原版 ${s.declared_routes} · Rust 适配 ${s.native_adapters} · 待核查 ${s.requires_contract_verification}`)))),
  ...(data.warnings ?? []).map(message => InlineNotice({ tone: "warning", children: message }))];
}

export default function RustV2Page({ root, signal, feedback }) {
  root.classList.add("v2");
  pageStyles(new URL("./RustV2Page.css", import.meta.url), { signal });
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm });
  const drafts = new Set();
  function dirty(key, changed) {
    if (changed) drafts.add(key);
    else drafts.delete(key);
    guard.setEnabled(!!drafts.size);
  }
  const main = createRequestState(null, { signal }), audit = createRequestState(null, { signal }), lookup = createRequestState(null, { signal });
  let connected = false, busy = false, selected, tasks, sources;
  let savedTranslate = true, savedDub = false;
  const pipelines = new Map();
  const options = { signal, feedback, connected: () => connected, busy: () => busy, dirty, write };
  const jobs = timeline(options), subtitles = subtitlePanel(options);
  const connection = el("span"), issue = el("div", { hidden: true }), auditBody = el("div", { className: "vr-stack" }, caption("等待测试接口连接…"));
  const metrics = Section({ className: "v2-metrics" });
  const url = Input({ type: "url", required: true, placeholder: "YouTube 单个视频链接（需有授权）", "aria-label": "YouTube 视频链接", onInput: edit });
  const translate = el("input", { type: "checkbox", checked: true, onChange: edit });
  const dub = el("input", { type: "checkbox", onChange: edit });
  const create = Button({ tone: "primary", children: "创建隔离任务", onClick: importTask });
  const taskList = el("div"), sourceList = el("div"), scanResult = caption();
  const taskEmpty = caption("任务记录尚未就绪。"), sourceEmpty = caption("来源列表尚未就绪。");
  const taskRows = keyedList(taskList, taskRow), sourceRows = keyedList(sourceList, sourceRow);
  const title = el("strong"), problem = el("p", { className: "vr-error" }), workflows = actions();
  const detail = el("div", { className: "v2-card vr-stack", hidden: true }, title, problem, workflows, jobs.node);
  root.append(PageHeader({ title: "Rust 2.0 开发控制台", description: "独立的 V2 PostgreSQL 工作流与 Worker。此页面不是当前生产调度器的替代品。",
    actions: Button({ children: "刷新", onClick: reload }) }),
  InlineNotice({ tone: "warning", children: ["开发预览：投稿默认关闭。未部署隔离的 Rust API 前，不应操作实际生产任务。 ", connection] }), issue,
  Section({ className: "vr-stack", children: [SectionHeader({ title: "原版 API / 前端迁移核查", description: "此处使用源码审计清单，Rust 原生适配不代表全部行为已经通过原版契约验收。未完成的功能不会自动转发到旧服务。" }), auditBody] }),
  metrics, Section({ className: "vr-stack", children: [SectionHeader({ title: "V2 测试任务" }), actions(url, create),
    actions(el("label", {}, translate, " 翻译"), el("label", {}, dub, " 自动配音（需独立 YouDub）"), caption("自动投稿：关闭"))] }),
  Section({ className: "vr-stack", children: [SectionHeader({ title: "任务记录" }), taskEmpty, taskList, detail] }), subtitles.node,
  Section({ className: "vr-stack", children: [SectionHeader({ title: "YouTube 来源扫描" }), sourceEmpty, sourceList, scanResult] }));

  function edit() {
    dirty("import", !!url.value || translate.checked !== savedTranslate || dub.checked !== savedDub);
    create.disabled = busy || !connected || !url.value.trim();
  }
  function controls() {
    text(connection, `连接状态：${connected ? "已连接" : "未连接"}`);
    url.disabled = translate.disabled = dub.disabled = busy;
    edit();
    for (const row of taskRows.rows.values()) row.controls();
    for (const row of sourceRows.rows.values()) row.controls();
    jobs.controls();
    subtitles.controls();
  }
  function showMetrics(data) {
    metrics.replaceChildren(...[["待处理", data?.pending], ["就绪", data?.runnable], ["执行中", data?.active], ["租约过期", data?.expired_leases],
      ["外部待核实", data?.unknown_outcome], ["最长等待", age(data?.oldest_pending_seconds)]].map(([label, value]) => Metric({ label, value: value ?? "—" })));
  }
  function showSelection() {
    detail.hidden = !selected;
    if (!selected) return;
    const item = tasks?.find(task => task.id === selected);
    text(title, `当前任务：${item?.source_url || selected}`);
    text(problem, item?.error_message ?? "");
  }
  async function parity() {
    const result = await audit.run(signal => api("/parity", { signal }));
    if (!result || signal.aborted) return;
    auditBody.replaceChildren(...(result.data ? auditView(result.data) : [caption("未能读取 Rust 原生迁移审计接口。"), Button({ children: "重试核查", onClick: parity })]));
  }
  async function reload() {
    const result = await main.run(signal => loadSlices(() => api("/queue", { signal }), {
      tasks: () => api("/tasks", { query: { limit: 60 }, signal }), sources: () => api("/youtube/sources", { query: { limit: 100 }, signal }),
    }));
    if (!result || signal.aborted) return;
    const { core, optional } = result.data;
    const errors = [];
    if (core.ok && core.value && Number.isFinite(core.value.pending)) showMetrics(core.value);
    else errors.push(`队列：${core.error?.message ?? "无效快照"}`);
    if (optional.tasks.ok && Array.isArray(optional.tasks.value)) {
      tasks = optional.tasks.value;
      taskRows.sync(tasks);
      text(taskEmpty, "尚无 V2 任务");
      taskEmpty.hidden = !!tasks.length;
      showSelection();
    } else errors.push(`任务：${optional.tasks.error?.message ?? "无效列表"}`);
    if (optional.sources.ok && Array.isArray(optional.sources.value)) {
      sources = optional.sources.value;
      sourceRows.sync(sources);
      text(sourceEmpty, "还没有录入频道或播放列表");
      sourceEmpty.hidden = !!sources.length;
    } else errors.push(`来源：${optional.sources.error?.message ?? "无效列表"}`);
    const wasConnected = connected;
    connected = !errors.length;
    warning(issue, errors.join("；"), "Rust API 不可用，请检查测试环境的 V2 反向代理和管理员会话");
    controls();
    if (connected && !wasConnected) { void parity(); subtitles.poll(); jobs.poll(); }
  }

  async function write(path, json, success) {
    if (busy || signal.aborted || !connected) return;
    busy = true;
    root.setAttribute("aria-busy", "true");
    controls();
    try {
      const result = await api(path, { method: "POST", json, signal });
      if (signal.aborted) return;
      await success(result);
      if (signal.aborted) return;
      feedback.toast({ kind: "success", title: "隔离控制台操作已提交" });
      await reload();
    } catch (error) {
      if (!signal.aborted) feedback.toast({ kind: "error", title: "隔离控制台操作未完成", message: error.message });
    } finally {
      busy = false;
      root.removeAttribute("aria-busy");
      if (!signal.aborted) controls();
    }
  }
  async function importTask() {
    if (!url.reportValidity() || !await jobs.canLeave()) return;
    await write("/auto/youtube", { url: url.value.trim(), source_license: "authorized", configuration: {
      subtitle: { translate_enabled: translate.checked }, dubbing: { enabled: dub.checked }, ...noPublish(),
    } }, result => {
      if (!result?.task?.id) throw new Error("创建响应缺少任务 ID，请先刷新任务记录核实结果。");
      url.value = "";
      savedTranslate = translate.checked;
      savedDub = dub.checked;
      dirty("import", false);
      void selectTask(result.task.id, result.workflow?.id);
    });
  }
  async function start(id) {
    if (!await jobs.canLeave()) return;
    await write("/workflows/start", { task_id: id, configuration: noPublish() }, result => {
      if (!result?.id || (result.task_id != null && result.task_id !== id)) throw new Error("工作流响应与任务不匹配，请刷新后核实。");
      void selectTask(id, result.id);
    });
  }
  function selectWorkflow(taskId, workflowId) {
    if (selected !== taskId || !workflowId) return;
    pipelines.set(taskId, workflowId);
    workflows.replaceChildren();
    jobs.select(workflowId);
  }
  async function selectTask(id, workflowId = pipelines.get(id)) {
    lookup.cancel();
    selected = id;
    showSelection();
    if (workflowId) return selectWorkflow(id, workflowId);
    jobs.select(null);
    workflows.replaceChildren(caption("正在读取工作流…"));
    const result = await lookup.run(signal => api(`/tasks/${segment(id)}/workflows`, { signal }));
    if (!result || signal.aborted || id !== selected) return;
    if (result.error || !Array.isArray(result.data) || result.data.some(w => !w?.id || (w.task_id != null && w.task_id !== id))) {
      workflows.replaceChildren(caption(result.error?.message ?? "工作流列表无效"), Button({ children: "重试", onClick: () => selectTask(id) }));
    } else if (!result.data.length) workflows.replaceChildren(caption("没有已记录的 V2 工作流，可以从此任务启动新流程。"));
    else workflows.replaceChildren(...result.data.map(w => Button({ children: `工作流 ${w.id.slice(0, 8)} · ${w.state}`, onClick: () => {
      if (!busy) selectWorkflow(id, w.id);
    } })));
  }
  function taskRow({ id }) {
    async function open() {
      if (id !== selected && await jobs.canLeave() && !signal.aborted && !busy) void selectTask(id);
      detail.scrollIntoView({ block: "nearest" });
    }
    const name = Button({ className: "v2-name vr-truncate", tone: "ghost", size: "xs", onClick: open });
    const timestamp = caption(), status = el("span", { className: "vr-chip" });
    const show = Button({ size: "xs", children: "详情", onClick: open });
    const run = Button({ size: "xs", children: "启动", onClick: () => start(id) });
    return { node: actions(name, timestamp, status, show, run), controls() {
      show.disabled = name.disabled = busy;
      run.disabled = busy || !connected || pipelines.has(id);
    }, update(task) {
      name.title = task.source_url || id;
      text(name, name.title);
      text(timestamp, date(task.created_at));
      text(status, task.status);
      run.hidden = task.status !== "CREATED";
    } };
  }
  function sourceRow({ id }) {
    const name = el("span", { className: "v2-name vr-truncate" }), status = caption();
    const scan = Button({ size: "xs", children: "扫描", onClick: () => {
      text(scanResult, "");
      void write(`/youtube/sources/${segment(id)}/scan`, undefined, result => {
        text(scanResult, `发现 ${result.discovered} 条，新建 ${result.created} 条，重复 ${result.duplicated} 条，启动 ${result.pipelines_started} 条。`);
      });
    } });
    return { node: actions(name, status, scan), controls() { scan.disabled = busy || !connected; }, update(source) {
      name.title = source.display_name || source.source_id;
      text(name, name.title);
      text(status, `${source.enabled ? "启用" : "禁用"} · ${source.auto_process ? "自动处理" : "仅记录"} · 最近发现 ${source.last_scan_discovered_count}`);
    } };
  }
  controls();
  showMetrics();
  void reload();
  const timer = setInterval(() => {
    if (busy) return;
    if (!main.state.loading) void reload();
    jobs.poll();
  }, 6000);
  const subtitleTimer = setInterval(() => { if (!busy) subtitles.poll(); }, 15_000);
  return () => { clearInterval(timer); clearInterval(subtitleTimer); };
}
