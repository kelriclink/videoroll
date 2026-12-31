import { request } from "../api.js";
import {
  Button, DataTable, EmptyState, Field, InlineNotice, Input, PageHeader, Section, SectionHeader,
  Select, TechnicalDetails, Textarea, el, pageStyles,
} from "../components/ui.js";
import { createRequestState } from "../lib/requestState.js";
import { createUnsavedChangesGuard } from "../lib/unsavedChanges.js";
import { beforeLeave } from "../router.js";
import { dateText as formatTime } from "../lib/displayTime.js";

const sourcesPath = "/youtube/sources";
const caption = (...children) => el("div", { className: "vr-caption" }, children);
const stack = (...children) => el("div", { className: "vr-stack" }, children);
const checkbox = (input, label) => el("label", { className: "yt-check" }, input, label);

function settingsFields() {
  return {
    license: Select({ name: "license", value: "authorized", "aria-label": "来源授权",
      children: Object.entries({ own: "自有", authorized: "已授权", cc: "知识共享 CC", unknown: "未知" }).map(([value, label]) => el("option", { value }, label)) }),
    proof_url: Input({ name: "proof_url", placeholder: "https://...", "aria-label": "授权证明链接" }),
    enabled: el("input", { name: "enabled", type: "checkbox", checked: true }),
    scan_interval_minutes: Input({ name: "scan_interval_minutes", type: "number", required: true, min: 1, max: 1440, value: 60 }),
    scan_limit: Input({ name: "scan_limit", type: "number", required: true, min: 1, max: 200, value: 20 }),
    auto_process: el("input", { name: "auto_process", type: "checkbox", checked: true }),
  };
}

function fieldValue(field) {
  if (field.type === "checkbox") return field.checked;
  if (field.type === "number") return field.valueAsNumber;
  return field.value;
}

function sourceLink(value) {
  try {
    const url = new URL(value);
    if (["https:", "http:"].includes(url.protocol) && !url.username && !url.password) {
      return el("a", { className: "vr-link", href: url.href, target: "_blank", rel: "noopener noreferrer" }, value);
    }
  } catch { /* 无效地址只显示为文本。 */ }
  return el("span", {}, value);
}

function scanSummary() {
  const status = el("span");
  const time = el("span", { className: "vr-caption" });
  const counts = el("div", { className: "vr-actions" });
  const errorText = el("pre", { className: "vr-error" });
  const error = TechnicalDetails({ summary: "查看异常详情", children: errorText });
  const stats = el("div");
  const history = TechnicalDetails({ summary: "累计统计", children: stats });
  const node = stack(el("div", { className: "vr-actions" }, status, time), counts, error, history);
  function update(source) {
    const running = source.scan_running;
    const failed = source.last_scan_error;
    const at = running ? source.last_scan_started_at : source.last_scan_finished_at ?? source.last_scan_started_at;
    status.textContent = running ? "扫描中" : failed ? "扫描异常" : at ? "已完成" : "未扫描";
    status.className = running || failed ? "vr-badge" : "vr-chip";
    status.dataset.tone = running ? "info" : failed ? "danger" : "neutral";
    time.textContent = at ? formatTime(at) : "";
    counts.hidden = running || !at;
    if (!counts.hidden) {
      counts.replaceChildren(...[["发现", source.last_scan_discovered_count], ["新建", source.last_scan_created_count],
        ["启动", source.last_scan_started_pipeline_count], ["去重", source.last_scan_skipped_duplicates]]
        .map(([label, count]) => el("span", {}, label, " ", el("strong", {}, count ?? "—"))));
    }
    error.hidden = running || !failed;
    errorText.textContent = failed ?? "";
    history.hidden = source.total_scan_count == null && !source.last_nonempty_scan_finished_at;
    if (!history.hidden) stats.replaceChildren(
      el("div", {}, `扫描 ${source.total_scan_count ?? "—"} · 失败 ${source.total_failed_scan_count ?? "—"}`),
      el("div", {}, `新建 ${source.total_created_count ?? "—"} · 启动 ${source.total_started_pipeline_count ?? "—"}`),
      el("div", {}, `最近有结果：${formatTime(source.last_nonempty_scan_finished_at)}（发现 ${source.last_nonempty_discovered_count ?? "—"}）`));
  }
  return { node, update };
}

function addPanel({ signal, feedback, reload, changed }) {
  const items = Textarea({ name: "source_url", rows: 5,
    placeholder: "https://www.youtube.com/@creator\nhttps://www.youtube.com/channel/UC...\nhttps://www.youtube.com/playlist?list=PL..." });
  const type = Select({ name: "source_type", children: [el("option", { value: "auto" }, "自动识别"),
    el("option", { value: "channel" }, "YouTube 频道"), el("option", { value: "playlist" }, "YouTube Playlist")] });
  const fields = settingsFields();
  const submit = Button({ type: "submit", tone: "primary", disabled: true, children: "添加 / 更新频道或播放列表" });
  items.addEventListener("input", () => { submit.disabled = !items.value.trim(); });
  const notice = el("div", { hidden: true });
  const group = el("fieldset", { className: "vr-stack" },
    Field({ label: "频道 / 播放列表链接或 ID（必填，每行一个）", children: items }),
    el("div", { className: "yt-options" },
      Field({ label: "来源类型", children: type }), Field({ label: "来源授权", children: fields.license }),
      Field({ label: "授权证明链接（可选）", children: fields.proof_url }),
      Field({ label: "扫描间隔（分钟）", children: fields.scan_interval_minutes }),
      Field({ label: "每次新建上限", children: fields.scan_limit })),
    el("div", { className: "vr-actions" }, checkbox(fields.enabled, "启用定时扫描"),
      checkbox(fields.auto_process, "扫描到新视频后直接进入自动模式")),
    caption(el("p", {}, "播放列表扫描会先获取完整条目，再按“每次新建上限”创建尚未入库的视频；下次扫描会自动跳过已有视频并继续补齐。"),
      el("p", {}, "扫描间隔、单次数量和自动模式与普通 YouTube 频道来源完全相同。自动模式会继续走下载 → 字幕/翻译 → 烧录 → 投稿。")),
    notice, el("div", {}, submit));
  const node = el("details", { className: "vr-section", open: true }, el("summary", {}, "添加订阅源"),
    el("form", { onInput: changed, onSubmit: add }, caption("支持频道主页、播放列表链接、@handle、UC...、PL...。"), group));
  const settings = () => ({ source_type: type.value === "auto" ? null : type.value,
    license: fields.license.value, proof_url: fields.proof_url.value.trim() || null, enabled: fields.enabled.checked,
    scan_interval_minutes: fields.scan_interval_minutes.valueAsNumber, scan_limit: fields.scan_limit.valueAsNumber,
    auto_process: fields.auto_process.checked });
  let baseline = JSON.stringify(settings());

  async function add(event) {
    event.preventDefault();
    if (group.disabled || signal.aborted) return;
    const inputs = [...new Set(items.value.split(/\r?\n/).map(value => value.trim()).filter(Boolean))];
    if (!inputs.length) {
      notice.hidden = false;
      notice.replaceChildren(InlineNotice({ tone: "danger", children: "请至少输入一个主页链接、@handle、频道 ID 或播放列表 ID。" }));
      items.focus();
      return;
    }
    const config = settings();
    group.disabled = true;
    notice.hidden = true;
    submit.textContent = "处理中...";
    const failures = [];
    try {
      for (const input of inputs) {
        if (signal.aborted) return;
        try {
          await request(sourcesPath, { method: "POST", json: { source_url: input, ...config }, signal });
        } catch (error) {
          failures.push({ input, message: error.message });
        }
      }
      if (signal.aborted) return;
      // 重试只提交失败项，避免重复更新已成功的订阅源。
      items.value = failures.map(item => item.input).join("\n");
      submit.disabled = !failures.length;
      if (failures.length < inputs.length) baseline = JSON.stringify(config);
      changed();
      if (failures.length) {
        notice.hidden = false;
        notice.replaceChildren(InlineNotice({ tone: "warning", title: "已保留失败项，可修改后重试。",
          children: el("pre", {}, failures.map(item => `${item.input}: ${item.message}`).join("\n")) }));
      }
      feedback.toast({ kind: failures.length ? "warning" : "success", title: "订阅源已处理",
        message: `已处理 ${inputs.length} 个输入，成功 ${inputs.length - failures.length} 个，失败 ${failures.length} 个。` });
      await reload();
    } finally {
      group.disabled = false;
      submit.textContent = "添加 / 更新频道或播放列表";
    }
  }
  return { node, dirty: () => items.value.trim() || JSON.stringify(settings()) !== baseline };
}

function sourceRow(initial, { signal, feedback, reload, changed, remove }) {
  let source = initial;
  const path = `${sourcesPath}/${encodeURIComponent(source.id)}`;
  const fields = { display_name: Input({ name: "display_name", placeholder: "显示名称", "aria-label": "显示名称" }), ...settingsFields() };
  const dirty = new Set();
  let busy = null;
  let awaitingScan = false;
  const type = caption();
  const link = el("div");
  const id = el("code", { className: "vr-caption" });
  const summary = scanSummary();
  const save = Button({ size: "xs", onClick: () => execute("save") });
  const scan = Button({ size: "xs", onClick: () => execute("scan") });
  const del = Button({ size: "xs", tone: "danger", onClick: () => execute("delete") });
  const problem = el("div", { className: "vr-error", role: "alert" });
  const node = el("tr", { "data-source": source.id },
    el("td", { className: "yt-creator" }, stack(fields.display_name, type)),
    el("td", { className: "yt-source" }, stack(link, id, Field({ label: "授权证明链接", children: fields.proof_url }))),
    el("td", { className: "yt-license" }, Field({ label: "来源授权", children: fields.license })),
    el("td", { className: "yt-schedule" }, stack(checkbox(fields.enabled, "启用定时扫描"),
      Field({ label: "扫描间隔（分钟）", children: fields.scan_interval_minutes }),
      Field({ label: "每次新建上限", children: fields.scan_limit }))),
    el("td", { className: "yt-auto" }, checkbox(fields.auto_process, "自动模式")),
    el("td", { className: "yt-summary" }, summary.node, problem),
    el("td", { className: "yt-actions" }, stack(save, scan, del)));

  function buttons() {
    save.disabled = Boolean(busy) || !dirty.size;
    scan.disabled = Boolean(busy || source.scan_running || awaitingScan);
    del.disabled = Boolean(busy);
    save.textContent = busy === "save" ? "保存中..." : "保存";
    scan.textContent = busy === "scan" || source.scan_running ? "扫描中..." : awaitingScan ? "待刷新" : "立即扫描";
    del.textContent = busy === "delete" ? "删除中..." : "删除";
  }

  function track(key) {
    if (busy !== "save" && fieldValue(fields[key]) === (source[key] ?? "")) dirty.delete(key);
    else dirty.add(key);
    buttons();
    changed();
  }
  for (const [key, field] of Object.entries(fields)) field.addEventListener("input", () => track(key));

  function update(next) {
    if (next.source_url !== source.source_url || !link.firstChild) link.replaceChildren(sourceLink(next.source_url));
    source = next;
    awaitingScan = false;
    type.textContent = source.source_type === "playlist" ? "YouTube Playlist" : "YouTube 频道";
    id.textContent = source.source_id;
    for (const [key, field] of Object.entries(fields)) {
      const value = source[key] ?? "";
      if (fieldValue(field) === value) {
        if (busy !== "save") dirty.delete(key);
      } else if (!dirty.has(key)) {
        if (field.type === "checkbox") field.checked = value;
        else field.value = value;
      }
    }
    summary.update(source);
    buttons();
  }

  async function execute(action) {
    if (busy || signal.aborted) return;
    if (action === "save" && (!dirty.size || !fields.scan_interval_minutes.reportValidity())) return;
    if (action !== "delete" && !fields.scan_limit.reportValidity()) return;
    busy = action;
    try {
      if (action === "delete") {
        const ok = await feedback.confirm({ title: "删除订阅源", tone: "danger", confirmLabel: "删除", signal,
          message: source.display_name || source.source_url || source.source_id });
        if (!ok || signal.aborted || !node.isConnected) return;
      }
      problem.textContent = "";
      buttons();
      if (action === "save") {
        const patch = Object.fromEntries([...dirty].map(key => [key, fieldValue(fields[key])]));
        await request(path, { method: "PATCH", json: patch, signal });
        if (signal.aborted) return;
        // 仅确认本次提交的值；等待响应时的新编辑仍属于草稿。
        source = { ...source, ...patch };
        for (const [key, value] of Object.entries(patch)) if (fieldValue(fields[key]) === value) dirty.delete(key);
        feedback.toast({ kind: "success", title: "订阅源已保存" });
      } else if (action === "scan") {
        const result = await request(`${path}/scan/start`, { method: "POST", signal,
          json: { limit: fields.scan_limit.valueAsNumber, auto_process: fields.auto_process.checked } });
        if (signal.aborted) return;
        awaitingScan = true;
        feedback.toast(result?.accepted === false
          ? { kind: "warning", title: "未启动新扫描", message: "请检查当前扫描状态。" }
          : { kind: "info", title: "扫描已启动", message: "扫描在后台执行，完成后会自动更新结果；无需重复点击。" });
      } else {
        await request(path, { method: "DELETE", signal });
        if (signal.aborted) return;
        remove(source.id);
      }
      changed();
      await reload();
    } catch (error) {
      if (!signal.aborted) problem.textContent = error.message;
    } finally {
      busy = null;
      if (action === "save" && !signal.aborted) {
        // 保存期间若把字段改回了最终服务器值，不再提示未保存。
        for (const key of dirty) if (fieldValue(fields[key]) === (source[key] ?? "")) dirty.delete(key);
        changed();
      }
      buttons();
    }
  }
  update(source);
  return { node, update, dirty };
}

export default function YouTubeSourcesPage({ root, signal, feedback }) {
  pageStyles(new URL("./YouTubeSourcesPage.css", import.meta.url), { signal });
  root.classList.add("yt-sources");
  const state = createRequestState(null, { signal });
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm, title: "有未保存的订阅源修改" });
  const rows = new Map();
  const refresh = Button({ children: "刷新", onClick: reload });
  const add = addPanel({ signal, feedback, reload, changed });
  const warning = el("div", { hidden: true });
  const empty = EmptyState({ children: "加载中..." });
  const body = el("tbody");
  const table = DataTable({ "aria-label": "已订阅来源", children: [
    el("thead", {}, el("tr", {}, ["名称", "来源", "授权", "扫描设置", "自动处理", "扫描状态", "管理"]
      .map(title => el("th", { scope: "col" }, title)))), body,
  ] });
  table.hidden = true;
  root.append(PageHeader({ title: "YouTube 频道 / 播放列表", actions: refresh,
    description: "订阅 YouTube 频道或 Playlist；播放列表会完整枚举，并按设置的数量分批创建任务。" }),
    add.node, Section({ className: "vr-stack", children: [SectionHeader({ title: "已订阅来源" }), warning, empty, table] }),
    Section({ className: "vr-caption", children: "启用定时扫描仅控制后台按间隔自动拉取；关闭后仍可点击“立即扫描”。新发现的视频会出现在“任务”页面的等待处理列表中。" }));

  function changed() {
    guard.setEnabled(add.dirty() || [...rows.values()].some(row => row.dirty.size));
  }
  function remove(id) {
    rows.get(id)?.node.remove();
    rows.delete(id);
    table.hidden = !rows.size;
    empty.hidden = Boolean(rows.size);
    empty.textContent = "暂无订阅源。";
  }
  function reload() {
    return state.run(async signal => {
      const data = await request(sourcesPath, { signal });
      if (!Array.isArray(data) || data.some(item => !item?.id || item.id === "." || item.id === "..")) {
        throw new TypeError("订阅源接口未返回有效列表");
      }
      return data;
    });
  }
  let timer, initialized = false;
  state.subscribe(({ loading, error, data }) => {
    refresh.disabled = loading;
    if (loading) return;
    warning.hidden = !error;
    if (error) {
      warning.replaceChildren(InlineNotice({ tone: "warning", title: "订阅源刷新失败",
        children: `${error.message}。${data ? "显示上次成功数据。" : "请点击刷新重试。"}` }));
      if (!data) empty.hidden = true;
      return;
    }
    if (!data) return;
    // Only choose the initial layout. Never collapse an editor on a poll.
    if (!initialized && data.length && !add.dirty() && !add.node.contains(document.activeElement)) add.node.open = false;
    initialized = true;
    const ids = new Set(data.map(source => source.id));
    for (const id of rows.keys()) if (!ids.has(id)) remove(id);
    for (const [index, source] of data.entries()) {
      let row = rows.get(source.id);
      if (row) row.update(source);
      else {
        row = sourceRow(source, { signal, feedback, reload, changed, remove });
        rows.set(source.id, row);
      }
      const current = body.children[index] ?? null;
      if (current === row.node) continue;
      if (row.node.isConnected && body.moveBefore) body.moveBefore(row.node, current);
      else body.insertBefore(row.node, current);
    }
    changed();
    table.hidden = !rows.size;
    empty.hidden = Boolean(rows.size);
    empty.textContent = "暂无订阅源。";
    // 扫描锁以服务器快照为准，轮询失败保留最后一次快照，下一轮自动恢复。
    const running = data.some(source => source.scan_running);
    if (running && !timer) timer = setInterval(() => { if (!state.state.loading) void reload(); }, 4000);
    if (!running && timer) {
      clearInterval(timer);
      timer = null;
    }
  });
  void reload();
  return () => clearInterval(timer);
}
