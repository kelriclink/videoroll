import { request, subtitleApi } from "../../api.js";
import { Button, DataTable, EmptyState, Field, InlineNotice, Input, Section, SectionHeader, el } from "../../components/ui.js";
import { createRequestState } from "../../lib/requestState.js";
import { actions, fields, option } from "./fields.js";
import { cudaModels } from "./form.js";

const ovSizes = ["tiny", "base", "small", "medium", "large-v3"];
function bytes(size) {
  if (!(size > 0)) return "—";
  const index = Math.min(4, Math.floor(Math.log(size) / Math.log(1024)));
  return `${(size / 1024 ** index).toFixed(index ? 1 : 0)} ${["B", "KB", "MB", "GB", "TB"][index]}`;
}

/** Model mutations re-read only the catalogue, not the ASR or environment settings. */
export function modelManager({ signal, feedback, onModels }) {
  const state = createRequestState(null, { signal });
  const list = el("div", {}, "正在读取本地模型…");
  const notice = el("div", { hidden: true });
  const presets = actions();
  const draft = { engine: "cuda-whisper", model: "large-v3", name: "", revision: "", force: false, uploadName: "" };
  const { select, text, check, set } = fields(draft, key => {
    if (key === "engine") {
      if (draft.engine === "openvino" && !ovSizes.includes(draft.model)) set("model", "large-v3");
      showPresets();
    }
    update();
  });
  const file = Input({ type: "file", accept: ".zip", onChange: update });
  const upload = Button({ tone: "primary", children: "上传", onClick: () => mutate("上传") });
  const download = Button({ tone: "primary", children: "开始下载", onClick: () => mutate("下载") });
  const refresh = Button({ children: "刷新模型目录", onClick: load });
  const node = el("fieldset", { className: "vr-stack" },
    Section({ className: "vr-stack", children: [SectionHeader({ title: "本地模型（后端目录）", actions: refresh }), notice, list] }),
    Section({ className: "vr-stack", children: [SectionHeader({ title: "下载模型（从 Hugging Face）", description: "CUDA Whisper 使用 CTranslate2 模型，OpenVINO 使用 IR 模型。下载不会自动切换当前模型。" }),
      el("div", { className: "asr-grid" }, select("engine", "下载引擎", [option("openvino", "OpenVINO GenAI"), option("cuda-whisper", "CUDA Whisper / CTranslate2")]),
        text("model", "下载模型"), text("name", "本地目录名（可选）"), text("revision", "版本（可选）", { placeholder: "main / commit sha" })),
      presets, actions(check("force", "覆盖同名目录"), download)] }),
    Section({ className: "vr-stack", children: [SectionHeader({ title: "上传模型（zip）", description: "压缩包内应为导出的 OpenVINO Whisper 模型目录。目录名仅允许英文字母、数字与 ._-。" }),
      el("div", { className: "asr-grid" }, text("uploadName", "上传目录名"), Field({ label: "模型压缩包", children: file })), actions(upload)] }));
  function update() {
    upload.disabled = !file.files.length || !draft.uploadName.trim();
    download.disabled = !draft.model.trim();
    refresh.disabled = state.state.loading;
  }
  function showPresets() {
    presets.replaceChildren(...(draft.engine === "openvino" ? ovSizes : cudaModels).map(size => Button({ size: "xs", children: size, onClick: () => set("model", size) })));
  }
  async function load() {
    const pending = state.run(async signal => {
      const rows = await subtitleApi.models({ signal });
      if (!Array.isArray(rows)) throw new Error("模型目录响应格式不正确");
      return rows;
    });
    update();
    const next = await pending;
    if (!next || signal.aborted) return;
    update();
    notice.hidden = !next.error;
    if (next.error) {
      notice.replaceChildren(InlineNotice({ tone: "warning", title: "模型目录读取失败", children: next.error.message }));
      if (!next.data) list.replaceChildren();
      return;
    }
    onModels(next.data);
    list.replaceChildren(next.data.length ? DataTable({ children: [
      el("thead", {}, el("tr", {}, ["名称", "大小", "路径", "操作"].map(v => el("th", {}, v)))),
      el("tbody", {}, next.data.map(row => el("tr", {}, el("td", {}, row.name), el("td", {}, bytes(row.size_bytes)), el("td", {}, row.path),
        el("td", {}, Button({ tone: "danger", size: "xs", children: "删除", onClick: () => mutate("删除", row.name) }))))),
    ] }) : EmptyState({ children: "暂无本地模型。" }));
  }
  async function mutate(action, name) {
    if (node.disabled || signal.aborted) return;
    if (action === "删除" && !await feedback.confirm({ title: "删除模型", message: `确定从后端目录删除模型 ${name}？`, confirmLabel: "删除", tone: "danger", signal })) return;
    if (action === "下载" && draft.force && !await feedback.confirm({ title: "覆盖同名目录", message: `确认覆盖 ${draft.name.trim() || draft.model.trim()} 的本地模型目录？`, confirmLabel: "覆盖下载", tone: "warning", signal })) return;
    if (signal.aborted || node.disabled) return;
    node.disabled = true;
    try {
      if (action === "下载") {
        download.textContent = "下载中…";
        await request("/subtitle/models/download", { signal, json: { engine: draft.engine, model: draft.model.trim(), name: draft.name.trim() || null, revision: draft.revision.trim() || null, force: draft.force } });
        if (signal.aborted) return;
        set("name", ""); set("revision", "");
      } else if (action === "上传") {
        const name = draft.uploadName.trim();
        if (!/^[\w.-]+$/.test(name) || [".", ".."].includes(name) || !/\.zip$/i.test(file.files[0]?.name)) throw new Error("请检查目录名和 ZIP 文件。");
        upload.textContent = "上传中…";
        const body = new FormData();
        body.append("file", file.files[0]);
        await request("/subtitle/models/upload", { method: "POST", query: { name }, body, signal });
        if (signal.aborted) return;
        file.value = ""; set("uploadName", "");
      } else {
        if (!name || name === "." || name === "..") throw new Error("无效模型名称");
        await request(`/subtitle/models/${encodeURIComponent(name)}`, { signal, method: "DELETE" });
      }
      if (signal.aborted) return;
      feedback.toast({ kind: "success", title: `模型${action}成功` });
      await load();
    } catch (error) {
      if (!signal.aborted) feedback.toast({ kind: "error", title: `模型${action}失败`, message: error.message });
    } finally {
      node.disabled = false; download.textContent = "开始下载"; upload.textContent = "上传";
    }
  }
  showPresets();
  void load();
  return { node, load };
}
