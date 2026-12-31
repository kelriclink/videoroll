import { request, subtitleApi, tasksApi } from "../api.js";
import StatusBadge from "../components/StatusBadge.js";
import {
  Button, ButtonLink, EmptyState, InlineNotice, Input, Link, MoreMenu, PageHeader,
  PaginationControls, Section, TableToolbar, TechnicalDetails, el, menuItemClass, pageStyles,
} from "../components/ui.js";
import { createRequestState } from "../lib/requestState.js";
import { presentTaskError, taskDisplayLabel } from "../lib/taskPresentation.js";
import { PAGE_SIZE, dateText, keyedTable, taskPath, validTask } from "./list-pages/rows.js";

const filters = ["", "CREATED", "INGESTED", "DOWNLOADED", "AUDIO_EXTRACTED", "ASR_DONE", "TRANSLATED", "SUBTITLE_READY",
  "RENDERED", "READY_FOR_REVIEW", "APPROVED", "PUBLISHING", "PUBLISHED", "FAILED", "CANCELED"];

function taskTitle(task) {
  const name = task.display_title?.trim();
  if (name && name !== "未命名视频") return name;
  try {
    const source = new URL(task.source_url);
    const parts = source.pathname.split("/").filter(Boolean);
    if (task.source_type === "youtube") {
      const video = source.searchParams.get("v") || (source.hostname === "youtu.be" || ["shorts", "live", "embed"].includes(parts[0]) ? parts.at(-1) : null);
      if (video) return `YouTube · ${video}`;
    } else if (parts.length) return decodeURIComponent(parts.at(-1));
  } catch { /* No usable public URL. */ }
  return `视频任务 · ${task.id.slice(0, 8)}`;
}
const stoppable = new Set(["CREATED", "INGESTED", "DOWNLOADED", "AUDIO_EXTRACTED", "ASR_DONE", "TRANSLATED",
  "SUBTITLE_READY", "RENDERED", "READY_FOR_REVIEW", "APPROVED"]);

const actions = {
  subtitle: {
    label: "继续字幕", title: "继续字幕任务", confirmLabel: "继续", success: "已提交继续任务",
    message: "将尝试从已保存的字幕进度继续。请先确认失败发生在字幕阶段，且源文件仍可用。",
    send: subtitleApi.resume, summary: result => result.job_id,
  },
  download: {
    label: "重试下载", title: "重试 YouTube 下载", confirmLabel: "重试", success: "已重新下载",
    message: "会重新拉取视频、元信息和封面。", send: tasksApi.youtubeDownload,
  },
  auto: {
    label: "启动自动", title: "启动 YouTube 自动模式", confirmLabel: "启动", tone: "warning", success: "已提交自动任务",
    message: "会继续执行下载、字幕、压制和自动投稿。",
    send: (id, { signal }) => request(`${taskPath(id)}/actions/auto_youtube_start`, { method: "POST", signal }),
    summary: result => result.pipeline_job_id,
  },
  stop: {
    label: "停止", title: "停止任务", confirmLabel: "停止", tone: "danger", success: "任务已停止",
    message: "停止后不会再启动后续字幕或渲染步骤；正在执行的工作会在当前安全检查点暂停。", send: tasksApi.stop,
  },
  resume: {
    label: "恢复", title: "恢复任务", confirmLabel: "恢复", success: "任务已恢复",
    message: "将从停止前的阶段继续，已保存的字幕和渲染产物会被复用。", send: tasksApi.resume,
  },
};

function recentSummary(result) {
  const parts = [`${result.window_hours} 小时内命中 ${result.matched_count} 个失败任务`, `已提交 ${result.resumed_count} 个`];
  if (result.skipped_count) parts.push(`跳过 ${result.skipped_count} 个`);
  if (result.failed_count) parts.push(`失败 ${result.failed_count} 个`);
  const details = result.results.filter(item => item.status !== "queued" && item.detail?.trim()).slice(0, 3)
    .map(item => `${item.task_id.slice(0, 8)}: ${item.detail}`);
  return [`${parts.join("，")}。`, ...details].join("\n");
}

const bulkActions = [
  {
    title: "恢复最近失败任务", endpoint: "resume_failed_recent", confirmLabel: "继续", tone: "warning", success: "批量恢复已处理",
    message: "恢复最近 24 小时内可以安全继续的失败任务。系统会跳过缺少源文件或不适合自动恢复的任务。", summary: recentSummary,
  },
  {
    title: "恢复全部已停止任务", endpoint: "resume_stopped", confirmLabel: "全部恢复", tone: "warning", success: "已恢复停止任务",
    message: "会恢复所有通过“停止”操作暂停的任务。",
  },
  {
    label: "停止全部可停止任务", title: "停止全部任务", endpoint: "stop_all", confirmLabel: "停止全部", tone: "danger", success: "已处理停止请求",
    message: "会停止所有可暂停的处理任务；正在执行的工作会在当前安全检查点暂停。为避免重复发布，正在投稿提交的任务不在此操作范围。",
  },
];

function taskRow({ id }, mobile, run, isBusy) {
  const to = taskPath(id);
  const status = el("td");
  const title = Link({ to, className: "vr-title-link vr-truncate" });
  const type = el("div", { className: "vr-caption" });
  const url = el("div", { className: "vr-truncate" });
  const error = el("div");
  const created = el("td");
  const buttons = el("div", { className: "vr-actions" });
  const row = el("tr", { "data-task-id": id },
    el("td", {}, Link({ to, title: id, children: el("code", {}, id.slice(0, 8)) })), status,
    el("td", { className: "tasks-source" }, title, type, url, error), created, el("td", {}, buttons));
  let task;
  function updateBusy() {
    for (const button of buttons.querySelectorAll("[data-action]")) button.disabled = isBusy(id);
  }
  function showActions() {
    const youtube = task.source_type === "youtube" && Boolean(task.source_url?.trim());
    const retry = task.status === "FAILED" && youtube;
    const primary = task.status === "FAILED" ? actions.subtitle
      : youtube && ["INGESTED", "DOWNLOADED"].includes(task.status) ? actions.auto : null;
    function action(config, menu = false) {
      const attrs = { "data-action": config.label, onClick: () => run(config, task) };
      return menu ? el("button", { type: "button", className: menuItemClass, ...attrs }, config.label)
        : Button({ size: "xs", tone: config === actions.stop ? "danger" : "secondary", children: config.label, ...attrs });
    }
    buttons.replaceChildren();
    if (!primary || mobile.matches) buttons.append(ButtonLink({ to, size: "xs", children: "详情" }));
    if (primary) buttons.append(action(primary));
    if (mobile.matches && retry) buttons.append(action(actions.download));
    if (task.status === "CANCELED") buttons.append(action(actions.resume));
    if (stoppable.has(task.status)) buttons.append(action(actions.stop));
    if (!mobile.matches && primary) buttons.append(MoreMenu({ children: [
      Link({ to, className: menuItemClass, children: "查看详情" }), retry && action(actions.download, true),
    ] }));
    updateBusy();
  }
  function update(next) {
    const prev = task;
    task = next;
    if (!prev || prev.status !== task.status) status.replaceChildren(StatusBadge({ status: task.status }));
    if (!prev || prev.display_title !== task.display_title || prev.source_url !== task.source_url || prev.source_type !== task.source_type) title.title = title.textContent = taskTitle(task);
    if (!prev || prev.created_at !== task.created_at) created.textContent = dateText(task.created_at);
    if (!prev || prev.source_type !== task.source_type) type.textContent = task.source_type;
    if (!prev || prev.source_url !== task.source_url) url.title = url.textContent = task.source_url || "—";
    if (!prev || prev.status !== task.status || prev.source_type !== task.source_type || prev.source_url !== task.source_url) showActions();
    if (prev?.error_message === task.error_message && prev?.error_code === task.error_code) return;
    const presentation = presentTaskError(task.error_message, task.error_code);
    const open = error.querySelector("details")?.open;
    error.replaceChildren();
    if (presentation) error.append(
      el("div", { className: "vr-error", title: presentation.detail }, presentation.title),
      TechnicalDetails({ open, children: [el("p", {}, presentation.detail), el("p", {}, presentation.actionHint),
        el("pre", {}, task.error_message || task.error_code)] }));
  }
  return { row, update, updateBusy, showActions, get task() { return task; } };
}

export default function TasksPage({ root, query, navigate, signal, feedback }) {
  pageStyles(new URL("./TasksPage.css", import.meta.url), { signal });
  root.classList.add("tasks-page");
  const state = createRequestState(null, { signal });
  const mobile = matchMedia("(max-width: 767px)");
  const busy = new Set();
  let bulkBusy = false;
  let confirming = false;
  let cursors = [];
  let status = query.get("status") || "";
  let term = "";
  let timer;
  const table = keyedTable("任务列表", ["ID", "状态", "来源", "创建时间", "操作"], task => task.id,
    task => taskRow(task, mobile, run, id => bulkBusy || busy.has(id)));
  mobile.addEventListener("change", () => table.views.forEach(view => view.showActions()), { signal });
  const bulkButtons = bulkActions.map(config => el("button", { type: "button", onClick: () => run(config),
    className: `${menuItemClass}${config.tone === "danger" ? " vr-error" : ""}` }, config.label || config.title));
  const meta = el("span", { role: "status" });
  const refresh = Button({ children: "刷新", onClick: reload });
  const search = Input({ type: "search", "aria-label": "搜索任务", placeholder: "搜索标题、链接、ID、错误信息",
    onCompositionstart: () => clearTimeout(timer), onCompositionend: debounce,
    onInput: event => { if (!event.isComposing) debounce(); } });
  const statuses = filters.map(value => Button({ children: value ? taskDisplayLabel(value) : "全部", size: "xs", onClick: () => changeStatus(value) }));
  const notice = el("div", { hidden: true });
  const actionError = el("div", { hidden: true });
  const empty = EmptyState({ children: "没有匹配的任务" });
  const pagination = el("div");
  root.append(PageHeader({ title: "任务", description: "查看处理状态，停止或恢复单个任务，也可批量停止与恢复。", actions: [
    MoreMenu({ label: "批量操作（全局）", trigger: "批量操作（全局）", children: bulkButtons }), ButtonLink({ to: "/tasks/new", tone: "primary", children: "新建任务" }),
  ] }), Section({ className: "vr-stack", children: [
    TableToolbar({ title: "任务列表", description: "按创建时间从新到旧排列，可搜索全部历史任务。", meta, actions: refresh,
      filters: [search, el("div", { className: "vr-actions", role: "group", "aria-label": "任务状态" }, statuses)] }),
    notice, actionError, empty, table.wrap, pagination,
  ] }));

  function setBusy(id, value) {
    if (id) {
      if (value) busy.add(id);
      else busy.delete(id);
      table.views.get(id)?.updateBusy();
    } else {
      bulkBusy = value;
      table.views.forEach(view => view.updateBusy());
    }
    for (const button of bulkButtons) button.disabled = bulkBusy || busy.size > 0;
  }

  async function run(config, task) {
    const id = task?.id;
    if (confirming || bulkBusy || (id ? busy.has(id) : busy.size)) return;
    confirming = true;
    const scope = task ? `${task.display_title?.trim() || "任务"}（${id.slice(0, 8)}）` : "全局操作，不限于当前页或筛选结果。";
    const ok = await feedback.confirm({ ...config, message: `${scope}\n${config.message}`, signal });
    confirming = false;
    if (!ok || signal.aborted) return;
    // Another row's completed action may have refreshed this task during confirmation.
    const current = table.views.get(id)?.task;
    if (task && (current?.status !== task.status || current?.source_url !== task.source_url || current?.source_type !== task.source_type)) {
      feedback.toast({ kind: "warning", title: "任务已变化，请重新确认" });
      return;
    }
    setBusy(id, true);
    actionError.hidden = true;
    try {
      const result = task ? await config.send(id, { signal })
        : await request(`/tasks/actions/${config.endpoint}`, { method: "POST", signal });
      if (signal.aborted) return;
      const message = config.summary ? config.summary(result) : !task ? `已处理 ${result.changed_count} / ${result.matched_count} 个任务。` : "";
      feedback.toast({ kind: config.summary === recentSummary ? "info" : "success", title: config.success, message });
      await reload();
    } catch (error) {
      if (signal.aborted) return;
      actionError.hidden = false;
      actionError.replaceChildren(InlineNotice({ tone: "danger", title: `${config.title}失败`, children: error.message }));
    } finally {
      if (!signal.aborted) setBusy(id, false);
    }
  }

  async function changeStatus(next) {
    if (status === next) return;
    const params = new URLSearchParams(query);
    if (next) params.set("status", next);
    else params.delete("status");
    if (!await navigate(params.size ? `/tasks?${params}` : "/tasks", { shallow: true }) || signal.aborted) return;
    status = next;
    cursors = [];
    void reload();
  }
  function debounce() {
    clearTimeout(timer);
    timer = setTimeout(() => {
      if (term === search.value.trim()) return;
      term = search.value.trim();
      cursors = [];
      void reload();
    }, 300);
  }
  function reload() {
    const params = { limit: PAGE_SIZE + 1, status: status || undefined, q: term || undefined, cursor: cursors.at(-1) };
    return state.run(async signal => {
      const rows = await request("/tasks", { query: params, signal });
      if (!Array.isArray(rows) || rows.some(task => !validTask(task))
        || new Set(rows.map(task => task.id)).size !== rows.length) throw new Error("任务列表格式不正确");
      return { rows, params };
    });
  }
  state.subscribe(({ loading, data, error }) => {
    refresh.disabled = loading;
    refresh.textContent = loading && data ? "刷新中…" : "刷新";
    statuses.forEach((button, index) => {
      const active = filters[index] === status;
      button.setAttribute("aria-pressed", String(active));
      button.dataset.tone = active ? "primary" : "secondary";
    });
    // Never label an earlier query's results as belonging to a new cursor or filter.
    const same = data && data.params.cursor === cursors.at(-1) && (data.params.status || "") === status && (data.params.q || "") === term;
    const rows = same ? data.rows.slice(0, PAGE_SIZE) : [];
    const last = rows.at(-1);
    meta.textContent = same ? `第 ${cursors.length + 1} 页，本页 ${rows.length} 条${loading ? "，刷新中…" : ""}` : loading ? "加载中…" : "";
    notice.hidden = !error;
    if (error) notice.replaceChildren(InlineNotice({ tone: "warning", children: `读取任务失败：${error.message}${same ? "。显示上次成功数据。" : ""}` }));
    else notice.replaceChildren();
    empty.hidden = !same || rows.length > 0;
    if (!loading && !error) table.show(rows);
    table.wrap.hidden = !rows.length;
    pagination.hidden = !same && !cursors.length;
    pagination.replaceChildren(PaginationControls({ page: cursors.length, pageSize: PAGE_SIZE, currentCount: rows.length,
      disabled: loading, hasNext: same && data.rows.length > PAGE_SIZE && Boolean(last?.created_at),
      onPrev: () => { cursors.pop(); void reload(); },
      onNext: () => {
        // Never round the server's microsecond timestamp through Date.
        cursors.push(`${last.created_at}|${last.id}`);
        void reload();
      },
    }));
  });
  void reload();
  return () => clearTimeout(timer);
}
