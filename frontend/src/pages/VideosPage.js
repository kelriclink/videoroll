import { orchestratorUrl, request, tasksApi } from "../api.js";
import StatusBadge from "../components/StatusBadge.js";
import {
  Button, ButtonLink, EmptyState, InlineNotice, Input, Link, MoreMenu, PageHeader, PaginationControls,
  Section, TableToolbar, el, menuItemClass, pageStyles,
} from "../components/ui.js";
import { createRequestState } from "../lib/requestState.js";
import { playoutCache } from "./list-pages/playout.js";
import { PAGE_SIZE, dateText, keyedTable, taskPath, validId, validTask } from "./list-pages/rows.js";

const assetId = item => item.final_asset.id;
const fileName = key => key?.split("/").at(-1) || key || "—";
const videoTitle = item => item.display_title?.trim() || item.task.display_title?.trim() || fileName(item.final_asset.storage_key);
const menuButton = (text, onClick, danger = false) => el("button", { type: "button", onClick,
  className: `${menuItemClass}${danger ? " vr-error" : ""}` }, text);

function matches({ task, display_title, final_asset, cover_asset }, query) {
  return !query || [task.id, task.status, task.source_type, task.source_url, task.display_title,
    display_title, final_asset.storage_key, cover_asset?.storage_key].some(value => value?.toLowerCase().includes(query));
}

function bytes(value) {
  if (!Number.isFinite(value) || value < 0) return "—";
  const units = ["B", "KB", "MB", "GB", "TB"];
  let unit = 0;
  while (value >= 1024 && unit < units.length - 1) { value /= 1024; unit++; }
  return `${value.toFixed(value >= 100 || !unit ? 0 : 1)} ${units[unit]}`;
}

function workdirSummary(result, cleanup) {
  const errors = result.errors ?? [];
  const start = cleanup ? `临时目录清理完成：删除 ${result.deleted_dirs} 个目录，释放 ${bytes(result.deleted_bytes)}；当前仍`
    : `临时目录扫描完成：共 ${result.scanned_dirs} 个目录，占用 ${bytes(result.total_bytes)}；`;
  const preview = errors.length ? `错误：${errors.slice(0, 2).join("；")}${errors.length > 2 ? `；其余 ${errors.length - 2} 条错误请查看日志。` : ""}` : "";
  return `${start}可回收 ${result.reclaimable_dirs} 个，预计释放 ${bytes(result.reclaimable_bytes)}。${preview} 工作目录：${result.work_dir}`;
}

function deleteSummary(total, failures) {
  const success = `批量删除完成：成功 ${total - failures.length} 个`;
  if (!failures.length) return `${success}。`;
  const extra = failures.length > 3 ? `；其余 ${failures.length - 3} 个失败项请重试。` : "";
  return `${success}，失败 ${failures.length} 个。${failures.slice(0, 3).join("；")}${extra}`;
}

function validateList(data) {
  // Never build a delete target from a mismatched task or a non-final asset.
  function valid(item) {
    if (!validTask(item?.task) || !validId(item.final_asset?.id)) return false;
    const { task, final_asset: asset, cover_asset: cover } = item;
    return (!asset.kind || asset.kind === "video_final") && (!asset.task_id || asset.task_id === task.id)
      && (!cover || (validId(cover.id) && cover.id !== asset.id))
      && [item.display_title, asset.storage_key, cover?.storage_key].every(value => value == null || typeof value === "string");
  }
  if (!Array.isArray(data) || !data.every(valid) || new Set(data.map(assetId)).size !== data.length) {
    throw new Error("视频成品列表格式不正确");
  }
  return data;
}

export default function VideosPage({ root, signal, feedback }) {
  pageStyles(new URL("./VideosPage.css", import.meta.url), { signal });
  root.classList.add("videos-page");
  const state = createRequestState(null, { signal });
  const selected = new Set();
  const adding = new Set();
  const visibleByTask = new Map();
  const playout = playoutCache(signal, updatePlayout);
  let busy = false;
  let items = null;
  let filtered = [];
  let pageItems = [];
  let page = 0;
  let term = "";

  const meta = el("span", { role: "status" });
  const search = Input({ type: "search", placeholder: "搜索标题、文件名、来源链接、任务 ID", "aria-label": "搜索视频成品",
    onInput: event => { if (!event.isComposing) filter(); }, onCompositionend: filter });
  const clear = Button({ hidden: true, size: "xs", tone: "ghost", children: "清除", onClick: () => {
    search.value = ""; filter(); search.focus();
  } });
  const refresh = Button({ children: "刷新", onClick: reload });
  const scan = menuButton("扫描临时目录", () => maintain(false));
  const cleanup = menuButton("清理临时目录", () => maintain(true));
  const count = el("strong", { role: "status" });
  const cancel = Button({ size: "xs", tone: "ghost", children: "取消选择", onClick: () => { selected.clear(); syncControls(); } });
  const remove = Button({ size: "xs", tone: "danger", children: "删除选中",
    onClick: () => deleteVideos(items.filter(item => selected.has(assetId(item))), true) });
  const selection = InlineNotice({ className: "vr-between", children: [count, el("div", { className: "vr-actions" }, cancel, remove)] });
  const notice = el("div", { hidden: true });
  const actionError = el("div", { hidden: true });
  const deletion = el("div", { hidden: true });
  const maintenance = el("div", { hidden: true });
  const empty = EmptyState({ children: "没有匹配的视频" });
  const pagination = el("div");
  const all = el("input", { type: "checkbox", "aria-label": "选择当前页", title: "选择当前页", onChange: () => {
    for (const item of pageItems) select(assetId(item), all.checked);
    syncControls();
  } });
  const table = keyedTable("视频成品", [all, "视频", "任务", "状态", "来源", "生成时间", "操作"], assetId, videoRow);
  root.append(PageHeader({ title: "视频成品", description: "集中管理最终视频、播控投放、下载与存储清理。",
    actions: ButtonLink({ to: "/tasks/new", tone: "primary", children: "新建任务" }) }),
  Section({ className: "vr-stack", children: [
    TableToolbar({ title: "内容库", description: "最近生成的 video_final，可直接加入播控或进入任务继续处理。搜索范围为最近 200 条。", meta,
      actions: [refresh, MoreMenu({ label: "维护操作", children: [scan, cleanup] })],
      filters: el("div", { className: "vr-actions videos-search" }, search, clear) }),
    selection, notice, actionError, deletion, maintenance, empty, table.wrap, pagination,
  ] }));

  function videoRow(initial) {
    const id = assetId(initial);
    const checkbox = el("input", { type: "checkbox", onChange: () => { select(id, checkbox.checked); syncControls(); } });
    const video = el("td");
    const taskCell = el("td");
    const status = el("td");
    const source = el("td");
    const created = el("td");
    const compactDate = el("div", { className: "vr-caption videos-date" });
    const controls = el("div", { className: "vr-actions" });
    const row = el("tr", { "data-asset-id": id }, el("td", {}, checkbox), video, taskCell, status, source, created, el("td", {}, controls));
    const slot = el("div");
    const deleteButton = menuButton("删除视频", () => deleteVideos([item], false), true);
    let item;
    function update(next) {
      const prev = item;
      item = next;
      const { task, final_asset: asset, cover_asset: cover } = item;
      const to = taskPath(task.id);
      const title = videoTitle(item);
      const key = asset.storage_key;
      if (!prev || prev.task.id !== task.id || videoTitle(prev) !== title || prev.final_asset.storage_key !== key) {
        checkbox.setAttribute("aria-label", `选择 ${title}`);
        video.replaceChildren(Link({ to, className: "vr-title-link vr-truncate", title, children: title }), compactDate);
        if (key) video.append(el("details", { className: "videos-path" },
          el("summary", { className: "vr-truncate", title: key }, title === fileName(key) ? "查看文件路径" : fileName(key)), el("code", {}, key)));
      }
      if (prev?.task.status !== task.status || !prev) status.replaceChildren(StatusBadge({ status: task.status }));
      if (!prev || prev.task.source_type !== task.source_type || prev.task.source_url !== task.source_url) {
        source.replaceChildren(el("div", { className: "vr-caption" }, task.source_type),
          el("div", { className: "vr-truncate", title: task.source_url }, task.source_url || "—"));
      }
      if (!prev || prev.final_asset.created_at !== asset.created_at) compactDate.textContent = created.textContent = dateText(asset.created_at);
      if (!prev || prev.task.id !== task.id || prev.cover_asset?.id !== cover?.id) {
        taskCell.replaceChildren(Link({ to, title: task.id, children: el("code", {}, task.id.slice(0, 8)) }));
        const stream = orchestratorUrl(`${to}/assets/${encodeURIComponent(id)}/stream`);
        const download = (asset, label) => el("a", { className: menuItemClass, href: tasksApi.assetDownloadUrl(task.id, asset.id) }, label);
        controls.replaceChildren(ButtonLink({ size: "xs", href: stream, target: "_blank", rel: "noopener noreferrer", children: "播放" }), slot,
          MoreMenu({ children: [download(asset, "下载视频"), cover && download(cover, "下载封面"),
            Link({ to, className: menuItemClass, children: "查看任务" }), deleteButton] }));
      }
    }
    function renderPlayout() {
      const taskId = item.task.id;
      const entry = playout.get(taskId);
      const link = entry?.links?.get(id);
      if (link) {
        slot.replaceChildren(ButtonLink({ to: "/playout", className: "videos-ready", size: "xs", title: link.relative_media_path, children: "已加入播控" }));
      } else {
        const pending = adding.has(id);
        slot.replaceChildren(Button({ size: "xs", tone: entry?.error ? "warning" : "secondary", title: entry?.error,
          disabled: busy || state.state.loading || !entry || pending,
          children: pending ? "加入中…" : !entry ? "查询播控…" : entry.error ? "播控未知，重查" : "加入播控",
          onClick: () => entry.error ? playout.retry(taskId) : addToPlayout(item) }));
      }
    }
    function sync() {
      row.classList.toggle("videos-selected", selected.has(id));
      checkbox.checked = selected.has(id);
      checkbox.disabled = busy;
      deleteButton.disabled = busy || state.state.loading || adding.size > 0;
      const button = slot.querySelector("button");
      if (button) button.disabled = busy || state.state.loading || !playout.get(item.task.id) || adding.has(id);
    }
    return { row, update, renderPlayout, sync };
  }

  function select(id, checked) {
    if (checked) selected.add(id);
    else selected.delete(id);
  }
  function syncControls() {
    const locked = busy || state.state.loading || adding.size > 0;
    refresh.disabled = remove.disabled = locked;
    scan.disabled = cleanup.disabled = busy || adding.size > 0;
    cancel.disabled = busy;
    selection.hidden = !selected.size;
    count.textContent = `已选择 ${selected.size} 个视频`;
    const n = pageItems.filter(item => selected.has(assetId(item))).length;
    all.checked = n > 0 && n === pageItems.length;
    all.indeterminate = n > 0 && !all.checked;
    all.disabled = busy || !pageItems.length;
    table.views.forEach(view => view.sync());
  }
  function showMeta() {
    const ready = pageItems.filter(item => playout.get(item.task.id)?.links?.has(assetId(item))).length;
    const loading = state.state.loading;
    const text = items ? `共 ${items.length} 条 · 筛选后 ${filtered.length} 条 · 当前页 ${ready} 条已加入播控${loading ? " · 刷新中…" : ""}`
      : loading ? "加载中…" : "";
    if (meta.textContent !== text) meta.textContent = text;
  }
  function updatePlayout(taskId) {
    for (const id of visibleByTask.get(taskId) ?? []) table.views.get(id).renderPlayout();
    showMeta();
  }
  function filter() {
    clear.hidden = !search.value;
    const next = search.value.trim().toLowerCase();
    if (next === term) return;
    term = next;
    page = 0;
    showPage();
  }
  function showPage(reset = false) {
    filtered = (items ?? []).filter(item => matches(item, term));
    page = Math.max(0, Math.min(page, Math.ceil(filtered.length / PAGE_SIZE) - 1));
    pageItems = filtered.slice(page * PAGE_SIZE, (page + 1) * PAGE_SIZE);
    visibleByTask.clear();
    for (const item of pageItems) {
      const id = item.task.id;
      if (!visibleByTask.has(id)) visibleByTask.set(id, []);
      visibleByTask.get(id).push(assetId(item));
    }
    table.show(pageItems);
    playout.show(visibleByTask.keys(), reset);
    table.views.forEach(view => view.renderPlayout());
    empty.hidden = !items || filtered.length > 0;
    pagination.hidden = !items;
    pagination.replaceChildren(PaginationControls({ page, pageSize: PAGE_SIZE, totalItems: filtered.length, currentCount: pageItems.length,
      onPrev: () => { page--; showPage(); }, onNext: () => { page++; showPage(); } }));
    syncControls();
    showMeta();
  }
  function fail(title, error) {
    actionError.hidden = false;
    actionError.replaceChildren(InlineNotice({ tone: "danger", title, children: error.message }));
    feedback.toast({ kind: "error", title, message: error.message });
  }
  async function addToPlayout(item) {
    const id = assetId(item);
    const taskId = item.task.id;
    const entry = playout.get(taskId);
    if (busy || state.state.loading || entry?.error || !entry?.links || entry.links.has(id) || adding.has(id)) return;
    adding.add(id);
    actionError.hidden = true;
    syncControls();
    table.views.get(id)?.renderPlayout();
    try {
      const link = await tasksApi.addToPlayout(taskId, id, { signal });
      if (signal.aborted) return;
      if (link?.asset_id !== id || (link.task_id && link.task_id !== taskId)) throw new Error("播控回执与视频不匹配，请重查");
      entry.links.set(id, link);
      feedback.toast({ kind: "success", title: "已加入播控", message: link.relative_media_path });
    } catch (error) {
      if (signal.aborted) return;
      fail("加入播控失败", error);
      // A disconnected POST may already have succeeded. Recheck, never replay it.
      entry.error = "请先重新查询播控状态";
    } finally {
      if (!signal.aborted) {
        adding.delete(id);
        syncControls();
        updatePlayout(taskId);
      }
    }
  }

  async function maintain(clean) {
    if (busy || adding.size) return;
    busy = true;
    syncControls();
    try {
      if (clean && !await feedback.confirm({ title: "清理临时目录", tone: "warning", confirmLabel: "清理", signal,
        message: "确定清理可安全回收的临时目录吗？不会删除运行中的任务目录。" })) return;
      if (signal.aborted) return;
      actionError.hidden = maintenance.hidden = true;
      const result = clean ? await request("/maintenance/workdir/cleanup", { method: "POST", signal })
        : await request("/maintenance/workdir", { signal });
      if (signal.aborted) return;
      maintenance.hidden = false;
      maintenance.replaceChildren(InlineNotice({ tone: result.errors?.length ? "warning" : "info", children: workdirSummary(result, clean) }));
    } catch (error) {
      if (!signal.aborted) fail(clean ? "清理临时目录失败" : "扫描临时目录失败", error);
    } finally {
      busy = false;
      if (!signal.aborted) syncControls();
    }
  }

  async function deleteVideos(targets, batch) {
    if (busy || state.state.loading || adding.size || !targets.length) return;
    busy = true;
    syncControls();
    try {
      const scope = batch ? `选中的 ${targets.length} 个最终视频（包括其他页和当前筛选隐藏的选中项）` : `最终视频“${videoTitle(targets[0])}”`;
      if (!await feedback.confirm({ title: "删除最终视频", tone: "danger", confirmLabel: "删除", signal,
        message: `确定删除${scope}吗？仅删除 video_final，不删除任务或封面。` }) || signal.aborted) return;
      actionError.hidden = deletion.hidden = true;
      const removed = new Set();
      const failures = [];
      // Cap outstanding writes and stop starting new ones immediately on unmount.
      for (let index = 0; index < targets.length; index += 4) {
        const chunk = targets.slice(index, index + 4);
        const results = await Promise.allSettled(chunk.map(item => tasksApi.deleteAsset(item.task.id, assetId(item), { signal })));
        if (signal.aborted) return;
        results.forEach((result, i) => {
          const item = chunk[i];
          if (result.status === "fulfilled") {
            removed.add(assetId(item));
            selected.delete(assetId(item));
          } else failures.push(`${videoTitle(item)}: ${result.reason.message ?? result.reason}`);
        });
      }
      if (batch) {
        const message = deleteSummary(targets.length, failures);
        deletion.hidden = false;
        deletion.replaceChildren(InlineNotice({ tone: failures.length ? "warning" : "success", children: message }));
        feedback.toast({ kind: failures.length ? "warning" : "success", title: "删除操作完成", message });
      } else if (failures.length) fail("删除视频失败", new Error(failures[0]));
      else feedback.toast({ kind: "success", title: "已删除最终视频" });
      // A failed follow-up GET must not resurrect successfully deleted assets.
      items = items.filter(item => !removed.has(assetId(item)));
      showPage();
      await reload();
    } finally {
      busy = false;
      if (!signal.aborted) syncControls();
    }
  }

  function reload() {
    return state.run(async signal => validateList(await request("/videos/converted", { query: { limit: 200 }, signal })));
  }
  state.subscribe(({ loading, error, data }) => {
    refresh.textContent = loading && items ? "刷新中…" : "刷新";
    notice.hidden = !error;
    if (error) notice.replaceChildren(InlineNotice({ tone: "warning", children: `读取视频成品失败：${error.message}${items ? "。显示上次成功数据。" : ""}` }));
    else notice.replaceChildren();
    if (!loading && !error) {
      items = data;
      const allowed = new Set((items ?? []).map(assetId));
      for (const id of selected) if (!allowed.has(id)) selected.delete(id);
      showPage(true);
    } else {
      syncControls();
      showMeta();
    }
  });
  void reload();
}
