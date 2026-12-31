import { request, tasksApi } from "../api.js";
import { Button, ButtonLink, Field, InlineNotice, Input, Link, PageHeader, Section, Select, Textarea, el, pageStyles } from "../components/ui.js";
import { createUnsavedChangesGuard } from "../lib/unsavedChanges.js";
import { beforeLeave } from "../router.js";

export function parseYouTubeUrlLines(text) {
  return [...new Set(text.split(/\r?\n/).map(line => line.trim()).filter(Boolean))];
}
const taskPath = id => `/tasks/${encodeURIComponent(id)}`;
const modes = [["youtube-auto", "YouTube 自动模式"], ["youtube", "YouTube 链接"], ["local", "本地上传"]];
const licenses = [["own", "自有"], ["authorized", "已授权"], ["cc", "可再分发"], ["unknown", "未知，需要补证明"]];

export default function TaskNewPage({ root, signal, navigate, feedback }) {
  pageStyles(new URL("./TaskNewPage.css", import.meta.url), { signal });
  root.classList.add("task-new");
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm, title: "离开新建任务？",
    message: "未提交的内容将丢失，离开不会撤销服务器已接收的任务。" });
  let mode = "youtube-auto", busy = false, createdId = null;
  const license = Select({ name: "license", children: licenses.map(([value, label]) => el("option", { value }, `${value}（${label}）`)) });
  const proof = Input({ name: "proof_url", placeholder: "https://…" });
  const links = Textarea({ rows: 7, name: "urls", placeholder: "https://www.youtube.com/watch?v=…\nhttps://youtu.be/…\nhttps://youtube.com/shorts/…" });
  const file = Input({ type: "file", accept: "video/*", name: "file" });
  const info = el("p", { className: "vr-caption" });
  const youtube = el("div", { className: "vr-stack" }, Field({ label: "YouTube 视频链接（每行一个）", children: links }), info);
  const local = Field({ label: "选择视频文件", children: file });
  const error = el("div", { hidden: true });
  const progress = el("span", { className: "vr-caption", role: "status" });
  const submit = Button({ type: "submit", tone: "primary", children: "开始自动处理" });
  const choices = modes.map(([value, label]) => Button({ children: label, onClick: () => {
    if (busy || createdId || mode === value) return;
    mode = value;
    error.hidden = true;
    update();
  } }));
  const fields = el("fieldset", { className: "vr-stack" }, el("div", { className: "vr-actions", role: "group", "aria-label": "任务来源" }, choices),
    el("div", { className: "tn-license" }, Field({ label: "授权类型（必填）", children: license }), Field({ label: "授权证明 / 协议链接（推荐）", children: proof })),
    youtube, local, error, el("div", { className: "vr-actions" }, submit, progress));
  const form = el("form", { onSubmit: create, onInput: update, onChange: update }, fields);
  root.append(PageHeader({ title: "新建任务", description: "本地上传或 YouTube 授权视频入库。", actions: ButtonLink({ to: "/tasks", children: "全部任务" }) }), Section({ children: form }));
  function update() {
    const isLocal = mode === "local", automatic = mode === "youtube-auto";
    const count = parseYouTubeUrlLines(links.value).length;
    choices.forEach((item, i) => {
      const active = modes[i][0] === mode;
      item.dataset.tone = active ? "primary" : "secondary";
      item.setAttribute("aria-pressed", String(active));
      item.disabled = !!createdId;
    });
    license.disabled = proof.disabled = !!createdId;
    local.hidden = !isLocal;
    youtube.hidden = isLocal;
    info.textContent = automatic ? "每个链接分别创建任务，按自动设置执行下载、字幕翻译、压制及已勾选渠道的投稿。" : "仅创建任务。可在详情页下载视频，并根据来源填充投稿信息。";
    fields.disabled = busy;
    submit.disabled = busy || !(isLocal ? file.files.length : count);
    submit.textContent = busy ? "处理中…" : createdId ? "重试上传" : automatic ? "开始自动处理" : "创建任务";
    progress.textContent = busy || isLocal || !count ? "" : `已识别 ${count} 个链接（已去重）`;
    guard.setEnabled(!!(busy || count || file.files.length || proof.value.trim() || license.value !== "own"));
  }
  function warn(children) {
    error.hidden = false;
    error.replaceChildren(InlineNotice({ tone: "danger", children }));
  }
  async function localTask(proofUrl) {
    if (!createdId) {
      const task = await request("/tasks", { signal, json: { source_type: "local", source_url: null, source_license: license.value,
        source_proof_url: proofUrl, priority: 0, created_by: "web" } });
      signal.throwIfAborted();
      if (!task?.id) throw new Error("未收到任务编号，请先检查任务列表。");
      // Creation and upload are not atomic. Keep this ID even if the file changes.
      createdId = task.id;
    }
    await tasksApi.uploadVideo(createdId, file.files[0], { signal });
    return taskPath(createdId);
  }
  async function batch(proofUrl) {
    const urls = parseYouTubeUrlLines(links.value);
    const failures = [], ids = [];
    progress.textContent = `处理中 0/${urls.length}`;
    for (const [i, url] of urls.entries()) {
      signal.throwIfAborted();
      try {
        const result = await request(mode === "youtube-auto" ? "/auto/youtube" : "/youtube/ingest", {
          json: { url, license: license.value, proof_url: proofUrl }, signal,
        });
        if (!result?.task_id) throw new Error("未收到任务编号，请检查任务列表");
        ids.push(result.task_id);
      } catch (reason) {
        failures.push({ url, message: reason.message });
      }
      signal.throwIfAborted();
      progress.textContent = `处理中 ${i + 1}/${urls.length}`;
    }
    if (failures.length) {
      links.value = failures.map(item => item.url).join("\n");
      warn([`批量创建完成：共 ${urls.length} 个，成功 ${ids.length} 个，失败 ${failures.length} 个。已保留失败链接，重试前请检查任务列表。`,
        failures.slice(0, 3).map(item => el("div", {}, `${item.url}：${item.message}`)), failures.length > 3 && `另有 ${failures.length - 3} 个失败链接`]);
      return null;
    }
    return ids.length === 1 ? taskPath(ids[0]) : "/tasks";
  }
  async function create(event) {
    event.preventDefault();
    if (busy || submit.disabled || signal.aborted) return;
    busy = true;
    error.hidden = true;
    update();
    const proofUrl = proof.value.trim() || null;
    try {
      const to = await (mode === "local" ? localTask(proofUrl) : batch(proofUrl));
      if (!to || signal.aborted) return;
      guard.setEnabled(false);
      links.value = file.value = proof.value = "";
      license.value = "own";
      createdId = null;
      await navigate(to);
    } catch (reason) {
      if (!signal.aborted) warn(createdId ? ["任务已创建，但文件上传未确认。请先检查 ", Link({ to: taskPath(createdId), children: `任务 ${createdId}` }),
        "，重试只上传文件，不会再创建任务。", el("div", {}, reason.message)] : reason.message);
    } finally {
      busy = false;
      if (!signal.aborted) update();
    }
  }
  update();
  return guard.dispose;
}
