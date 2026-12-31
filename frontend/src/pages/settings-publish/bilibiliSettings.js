import { HttpError, request } from "../../api.js";
import { Button, Field, InlineNotice, Input, Link, Section, SectionHeader, TechnicalDetails, Textarea, el } from "../../components/ui.js";
import { createRequestState } from "../../lib/requestState.js";

const endpoint = "/bilibili/publish/settings";
const isObject = value => value && typeof value === "object" && !Array.isArray(value);
const pretty = value => JSON.stringify(value, null, 2);
const template = data => ({ text: pretty(data.default_meta ?? {}), version: data.version ?? null });

// The form's base version is immutable while editing. A newer GET or a 409
// populates a separate remote snapshot; editing never dismisses the conflict.
export function bilibiliSettings({ signal, feedback, setDirty, showError }) {
  const state = createRequestState(null, { signal });
  let settings;
  let base;
  let conflict = false;
  let remote;
  let busy = false;
  let revision = 0;
  const workers = Input({ id: "bili-upload-workers", type: "number", min: 1, max: 8, step: 1, required: true, onInput: update });
  const saveWorkers = Button({ tone: "primary", children: "保存上传并发", onClick: () => write({ upload_workers: workers.valueAsNumber }) });
  const sync = el("input", { type: "checkbox", onChange: () => write({ subtitle_sync_enabled: sync.checked }) });
  const editor = Textarea({ rows: 18, spellcheck: "false", "aria-label": "默认投稿模板 JSON", onInput() { revision++; update(); } });
  const version = el("span", { className: "vr-chip" });
  const pending = el("p", { className: "publish-pending" }, "本地修改尚未保存；后台状态刷新不会覆盖此内容。");
  const save = Button({ tone: "primary", children: "保存模板", onClick: () => saveTemplate("save") });
  const reset = Button({ tone: "warning", children: "恢复默认", onClick: () => saveTemplate("reset") });
  const overwrite = Button({ tone: "danger", children: "确认覆盖服务器版本", onClick: () => saveTemplate("overwrite") });
  const reload = Button({ children: "重新加载服务器版本", onClick: async () => {
    const requestedAt = revision;
    if (!remote) await refresh();
    if (!remote || signal.aborted || busy || revision !== requestedAt) return;
    accept(remote);
    update();
  } });
  const remoteContent = el("pre");
  const remoteDetails = TechnicalDetails({ summary: "查看服务器版本", children: remoteContent });
  const conflictText = el("p");
  const alert = InlineNotice({ tone: "warning", title: "默认投稿模板版本冲突", children: [
    conflictText, remoteDetails, el("div", { className: "vr-actions" }, reload, overwrite),
  ] });
  const subtitle = el("div", {}, el("label", { className: "vr-actions" }, sync, "投稿后自动同步 SRT 字幕到 B 站"),
    el("p", { className: "vr-caption" }, "独立提交 P1/P2 简体中文字幕草稿，不影响已经成功的投稿。"));
  const upload = Section({ className: "vr-stack", children: [
    SectionHeader({ title: "B站分片上传并发", description: "单个视频使用 UPOS 多线程上传（1–8 路），默认 4 路。网络不稳定或被限流时建议降到 2–3 路。P1/P2 按顺序投稿。" }),
    el("div", { className: "vr-actions" }, el("label", { for: workers.id }, "分片连接数"), workers, saveWorkers),
    el("p", { className: "vr-caption" }, "仅影响 UPOS 分片 PUT；失败只重试受影响的分片，不自动重复提交整份稿件。"),
  ] });
  const meta = Section({ className: "vr-stack", children: [
    SectionHeader({ title: "默认投稿模板", description: "default_meta.json", actions: version }),
    Field({ label: "默认投稿模板 JSON", children: editor }), pending, alert,
    el("p", { className: "vr-caption" }, "这里只保存全局默认模板。实际投稿的分区（typeid）、标题、封面和 P1/P2 成品请在任务详情中确认；自动标题和封面策略见", Link({ to: "/settings/auto", children: "自动处理设置" }), "。"),
    el("div", { className: "vr-actions" }, save, reset),
  ] });

  function workersDirty() { return settings && workers.valueAsNumber !== (settings.upload_workers ?? 4); }
  function metaDirty() { return base && editor.value !== base.text; }
  function update() {
    const locked = !settings || busy;
    workers.disabled = editor.disabled = !settings;
    sync.disabled = locked;
    saveWorkers.disabled = locked || !workersDirty() || !workers.validity.valid;
    save.disabled = locked || conflict || !metaDirty();
    reset.disabled = locked || conflict;
    reload.disabled = locked || !conflict;
    overwrite.disabled = reload.disabled || !remote;
    pending.hidden = !metaDirty();
    alert.hidden = !conflict;
    version.textContent = base ? `编辑基线：${base.version ?? "无版本号"}` : "等待配置";
    if (conflict) {
      conflictText.textContent = remote ? `服务器版本：${remote.version ?? "未知"}。重新加载将放弃本地修改；也可以确认后覆盖。`
        : "暂未读取到远端模板，请重试加载。普通保存和恢复默认已暂停。";
      remoteDetails.hidden = !remote;
      remoteContent.textContent = remote?.text ?? "";
    }
    setDirty("settings", workersDirty() || metaDirty());
  }
  function accept(next) {
    base = next;
    if (editor.value !== next.text) editor.value = next.text;
    conflict = false;
    remote = null;
  }
  function merge(data) {
    if (!workersDirty() && workers.value !== String(data.upload_workers ?? 4)) workers.value = data.upload_workers ?? 4;
    settings = data;
    sync.checked = data.subtitle_sync_enabled ?? true;
    const next = template(data);
    if (conflict || metaDirty()) {
      if (conflict || next.version !== base.version || next.text !== base.text) {
        conflict = true;
        remote = next;
      }
    } else accept(next);
    update();
  }
  async function read() {
    const result = await state.run(async signal => {
      const data = await request(endpoint, { signal });
      if (!isObject(data?.default_meta)) throw new Error("服务器未返回有效的默认投稿模板，请重新加载。");
      return data;
    });
    if (!result || signal.aborted) return;
    showError("settings", result.error);
    if (!result.error) merge(result.data);
  }
  function refresh() { if (!busy) return read(); }

  async function saveTemplate(mode) {
    const force = mode === "overwrite";
    const restoring = mode === "reset";
    if (!base || busy || conflict !== force) return;
    if (restoring || force) {
      const confirmed = await feedback.confirm({ signal, tone: force ? "danger" : "warning",
        title: force ? "覆盖服务器模板" : "恢复默认模板",
        message: force ? "将用本地模板强制覆盖服务器最新版本，其他会话的修改可能丢失。确定覆盖吗？"
          : "将立即写入内置默认模板，覆盖当前 default_meta.json 和本地模板草稿。其他设置不变。",
        confirmLabel: force ? "覆盖" : "恢复默认" });
      if (!confirmed || signal.aborted || busy || conflict !== force) return;
    }
    let value;
    try { value = restoring ? {} : JSON.parse(editor.value); } catch { /* Show one actionable error below. */ }
    if (!isObject(value)) {
      feedback.toast({ kind: "error", title: "模板必须是有效的 JSON 对象" });
      editor.focus();
      return;
    }
    const version = force ? null : base.version;
    const match = force ? "*" : version;
    await write({ default_meta: value, version, force }, match == null ? {} : { "If-Match": String(match) });
  }

  async function write(json, headers) {
    if (busy || !settings || signal.aborted) return;
    busy = true;
    state.cancel();
    const submittedRevision = revision;
    update();
    try {
      const data = await request(endpoint, { method: "PUT", json, headers, signal });
      if (signal.aborted) return;
      if (json.default_meta) {
        const saved = template({ default_meta: data?.default_meta ?? json.default_meta, version: data?.version ?? json.version });
        if (submittedRevision === revision) accept(saved);
        else {
          base = saved;
          conflict = false;
          remote = null;
        }
      } else if (json.upload_workers != null) settings.upload_workers = json.upload_workers;
      else settings.subtitle_sync_enabled = json.subtitle_sync_enabled;
      feedback.toast({ kind: "success", title: json.default_meta ? "默认投稿模板已保存" : json.upload_workers ? "上传并发已保存" : "字幕同步设置已更新" });
      await read();
    } catch (error) {
      if (signal.aborted) return;
      if (json.default_meta && error instanceof HttpError && error.status === 409) {
        conflict = true;
        const current = error.body?.current ?? error.body;
        remote = isObject(current?.default_meta) && current.version != null ? template(current) : null;
        update();
        if (!remote) await read();
      } else {
        sync.checked = settings.subtitle_sync_enabled ?? true;
        feedback.toast({ kind: "error", title: "发布设置保存失败", message: error.message });
      }
    } finally {
      busy = false;
      if (!signal.aborted) update();
    }
  }
  update();
  return { subtitle, upload, meta, refresh };
}
