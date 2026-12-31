import { request } from "../api.js";
import { Button, Field, Input, PageHeader, Section, SectionHeader, el, pageStyles } from "../components/ui.js";
import { createRequestState } from "../lib/requestState.js";
import { configItem, mountSaveBar } from "./settings-system/form.js";

const path = "/settings/storage";
const cleanupPath = "/maintenance/storage/cleanup-terminal";
const gib = bytes => `${(bytes / 1073741824).toFixed(2)} GiB`;
const flag = (value, yes, no) => value === true ? yes : value === false ? no : "未知";

function progressText(progress) {
  const phase = progress.phase === "youdub" ? "正在回收配音缓存" : "正在扫描共享存储";
  const bytes = (progress.deleted_bytes ?? 0) + (progress.youdub_bytes ?? 0);
  return `${phase} · 已扫描 ${progress.scanned_tasks ?? 0} 个任务，匹配 ${progress.matched_tasks ?? 0} 个共享任务，` +
    `删除 ${progress.deleted_objects ?? 0} 个对象，配音缓存 ${progress.youdub_cleaned_tasks ?? 0} 个，估计释放 ${gib(bytes)}。`;
}

function cleanupSummary(result) {
  if (!Number.isSafeInteger(result?.deleted_objects)) throw new Error("未收到有效的清理结果");
  const text = [`已匹配 ${result.matched_tasks ?? "—"} 个任务、${result.matched_assets ?? "—"} 条资产记录、${result.matched_subtitles ?? "—"} 条字幕记录。`,
    `删除 ${result.deleted_objects} 个对象、${result.deleted_assets ?? "—"} 条资产记录、${result.deleted_subtitles ?? "—"} 条字幕记录。`];
  if (Number.isFinite(result.deleted_bytes)) text.push(`估计释放 ${gib(result.deleted_bytes)}。`);
  if (result.native_deleted_objects != null) text.push(`原生对象 ${result.native_deleted_objects} 个。`);
  if (result.youdub_cleaned_tasks != null) text.push(`配音缓存 ${result.youdub_cleaned_tasks} 个任务。`);
  if (result.youdub_deleted_dirs != null) text.push(`清理配音目录 ${result.youdub_deleted_dirs} 个。`);
  if (result.pending_objects) text.push(`仍有 ${result.pending_objects} 个对象等待重试。`);
  return text.join(" ");
}

export default function SettingsStoragePage({ root, signal, feedback }) {
  pageStyles(new URL("./SettingsStoragePage.css", import.meta.url), { signal });
  root.classList.add("settings-storage");
  const state = createRequestState(null, { signal });
  const progress = createRequestState(null, { signal });
  let snapshot;
  let saving = false;
  let cleaning = false;
  let timer;
  const error = el("p", { className: "vr-error", role: "alert" });
  const refresh = Button({ children: "刷新", onClick: reload });
  const current = el("div", { className: "storage-config" }, "加载中…");
  const failedHours = el("span", {}, "未知");
  const days = Input({ name: "asset_ttl_days", type: "number", required: true, min: 0, max: 3650, step: 1, disabled: true,
    onInput: () => saveBar(dirty(), saving) });
  const limit = el("span", {}, "后端限定数量的");
  const permission = el("p", { className: "storage-permission", role: "status" });
  const cleanup = Button({ tone: "danger", disabled: true, children: "清理一批已结束任务资源", onClick: cleanBatch });
  const report = el("p", { className: "storage-report", role: "status" });
  root.append(
    PageHeader({ title: "存储", description: "设置共享文件存储的资源自动清理保留时间。" }), error,
    Section({ className: "vr-stack", children: [
      SectionHeader({ title: "当前配置", actions: refresh }), current,
      el("p", { className: "vr-caption" }, "提示：", el("code", {}, "asset_ttl_days"),
        " 控制已发布和永久取消任务的资源保留期；失败任务使用独立保留期（", failedHours,
        "）。任务记录和发布记录会保留；手动清理不受保留天数限制。"),
    ] }),
    Section({ className: "vr-stack", children: [
      SectionHeader({ title: "资源保留策略", description: "修改后通过页面底部保存栏提交；0 表示永久保留。" }),
      Field({ label: "资源保留天数（0 = 永久保留）", children: days }),
    ] }),
    Section({ className: "storage-danger vr-stack", children: [
      el("strong", {}, "危险操作 · 不可撤销"), el("h2", {}, "立即清理已结束任务资源"),
      el("p", {}, "分批删除符合安全条件的已发布、失败或永久取消任务的共享存储文件，包括原视频、成品、字幕、日志和元数据；保留任务、发布和去重记录。每次最多处理 ",
        limit, " 个共享存储任务及同等数量的已完成配音缓存；保留可恢复、正在使用、发布保护期内或存在共享引用的资源。"),
      permission, el("div", { className: "vr-actions" }, cleanup, report),
    ] }));
  const saveBar = mountSaveBar({ root, signal, feedback, message: "离开当前页面会丢失尚未保存的存储保留策略。",
    dirtyLabel: "有未保存的存储策略修改", onSave: save, onDiscard: discard });

  function dirty() {
    return Boolean(snapshot) && days.valueAsNumber !== snapshot.asset_ttl_days;
  }

  function update() {
    const { loading, error } = state.state;
    const enabled = snapshot?.capabilities?.terminal_cleanup_enabled;
    refresh.disabled = saving || loading;
    days.disabled = !snapshot;
    cleanup.disabled = cleaning || saving || loading || Boolean(error) || enabled !== true;
    cleanup.textContent = cleaning ? "清理中…" : "清理一批已结束任务资源";
    permission.hidden = enabled === true && !error;
    permission.textContent = error ? "无法核实最新清理权限，请刷新后重试。" : enabled === false
      ? "后端尚未授权手动清理，请联系部署管理员启用该权限。" : "尚未取得后端清理权限，暂不可执行。";
    if (snapshot) saveBar(dirty(), saving);
  }

  function showSettings({ asset_ttl_days: ttl, capabilities: caps }) {
    current.replaceChildren(
      configItem("资源保留时间", ttl === 0 ? "永久保留" : `${ttl} 天`),
      configItem("原生资源定时回收（已发布 / 永久取消）", flag(caps?.native_published_retention_enabled, "已启用", "永久保留")),
      configItem("手动终态资源清理权限", flag(caps?.terminal_cleanup_enabled, "已启用", "后端未授权")),
      configItem("历史目录定时扫描配置", flag(caps?.legacy_scheduled_cleanup_configured, "已配置开启", "已关闭")));
    failedHours.textContent = Number.isFinite(caps?.failed_retention_hours) ? `${caps.failed_retention_hours} 小时` : "未知";
    limit.textContent = caps?.manual_cleanup_batch_limit ?? "后端限定数量的";
  }

  async function reload() {
    error.textContent = "";
    if (!snapshot) current.textContent = "加载中…";
    const pending = state.run(async signal => {
      const data = await request(path, { query: { include_capabilities: true }, signal });
      if (!Number.isInteger(data?.asset_ttl_days) || data.asset_ttl_days < 0 || data.asset_ttl_days > 3650) {
        throw new Error("存储保留天数无效");
      }
      return data;
    });
    update();
    const result = await pending;
    if (!result || signal.aborted) return;
    if (result.error) {
      error.textContent = `读取存储配置失败：${result.error.message}${snapshot ? "。显示上次已知配置。" : ""}`;
      if (!snapshot) current.textContent = "暂无可用配置，请刷新重试。";
    } else {
      // Re-check at response time, including the automatic refresh after cleanup.
      if (!dirty()) days.value = result.data.asset_ttl_days;
      snapshot = result.data;
      showSettings(snapshot);
    }
    update();
  }

  function discard() {
    days.value = snapshot.asset_ttl_days;
    error.textContent = "";
    update();
  }

  async function save() {
    if (saving || !dirty() || !days.reportValidity() || signal.aborted) return;
    const submitted = days.valueAsNumber;
    saving = true;
    state.cancel();
    error.textContent = "";
    update();
    try {
      await request(path, { method: "PUT", json: { asset_ttl_days: submitted }, signal });
      if (signal.aborted) return;
      // A successful PUT is not undone by a failed reread. Only commit the
      // submitted value, never edits typed while the write was in flight.
      snapshot = { asset_ttl_days: submitted };
      showSettings(snapshot);
      feedback.toast({ kind: "success", title: "存储保留策略已保存" });
      await reload();
    } catch (reason) {
      if (!signal.aborted) error.textContent = `保存存储配置失败：${reason.message}`;
    } finally {
      saving = false;
      if (!signal.aborted) update();
    }
  }

  async function poll() {
    if (progress.state.loading || signal.aborted || !cleaning) return;
    const result = await progress.run(signal => request(cleanupPath, { signal, cache: "no-store" }));
    if (!signal.aborted && cleaning && result && !result.error && result.data?.active === true) {
      report.textContent = progressText(result.data);
    }
  }

  function stopPolling() {
    clearInterval(timer);
    progress.cancel();
  }

  async function cleanBatch() {
    if (cleanup.disabled) return;
    const confirmed = snapshot;
    const ok = await feedback.confirm({ title: "清理一批已结束任务资源", tone: "danger", confirmLabel: "确认清理", signal,
      message: `本次最多处理 ${limit.textContent} 个共享存储任务及同等数量的已完成配音缓存，不受保留天数限制。永久删除符合安全条件的文件，保留任务、发布和去重记录。此操作不可撤销。` });
    if (!ok || signal.aborted || cleanup.disabled || confirmed !== snapshot) return;
    cleaning = true;
    report.textContent = "正在等待本批清理结果…";
    update();
    try {
      // Only this one POST is authoritative. A missing/inactive progress sample
      // must never finish the batch, retry it, or start another one.
      const pending = request(cleanupPath, { method: "POST", signal });
      void poll();
      timer = setInterval(poll, 2000);
      const result = await pending;
      if (signal.aborted) return;
      report.textContent = cleanupSummary(result);
      feedback.toast({ kind: "success", title: "本批资源清理已完成", message: `删除对象 ${result.deleted_objects} 个。` });
      if (!saving) void reload();
    } catch (reason) {
      if (!signal.aborted) report.textContent = `未能确认本批资源清理结果：${reason.message}。请先核实清理状态，不要重复提交。`;
    } finally {
      stopPolling();
      cleaning = false;
      if (!signal.aborted) update();
    }
  }

  void reload();
  return stopPolling;
}
