import { request, translateApi } from "../api.js";
import {
  Button, ButtonLink, Field, Input, PageHeader, SectionHeader, Textarea, el, pageStyles,
} from "../components/ui.js";
import { pageActions } from "./knowledge-tools/actions.js";
import { cell, choices, dateCell, filter, pagedList } from "./knowledge-tools/lists.js";

const base = "/subtitle/knowledge";
const types = [["term", "术语"], ["document", "文档"]];
const statuses = [["approved", "已批准"], ["pending", "待审核"], ["auto_approved", "自动批准"], ["archived", "已归档"]];
const labels = new Map([...types, ...statuses]);
const titles = { target_lang: "目标语言（必填）", domain: "领域", confidence: "置信度（必填，0–1）", term: "术语（必填）",
  translation: "译文（必填）", title: "文档标题（与正文至少填写一项）", description: "说明", content: "正文" };

function validate(item) {
  if (!item.target_lang.trim()) return "目标语言不能为空";
  if (!(item.confidence >= 0 && item.confidence <= 1)) return "置信度必须在 0 到 1 之间";
  if (item.item_type === "term") {
    if (!item.term.trim()) return "术语不能为空";
    if (!item.translation.trim()) return "译文不能为空";
  } else if (!item.title.trim() && !item.content.trim()) return "文档至少需要标题或正文";
}

function knowledgeRow(item, focused, remove) {
  const label = item.term || item.title || "-";
  return el("tr", { "aria-current": focused ? "true" : null },
    cell(labels.get(item.item_type) ?? item.item_type), cell(el("strong", {}, label), item.description &&
      el("div", { className: "vr-clamp vr-caption", title: item.description }, item.description)),
    cell(item.translation || "-"), cell(item.domain || "-"),
    cell(el("span", { className: "vr-chip", "data-status": item.status }, labels.get(item.status) ?? item.status)),
    cell(item.usage_count), dateCell(item.updated_at),
    cell(Button({ size: "xs", tone: "danger", children: "删除", title: `删除「${label}」`, onClick: remove })));
}

export default function KnowledgeBasePage({ root, signal, feedback, query }) {
  pageStyles(new URL("./KnowledgeBasePage.css", import.meta.url), { signal });
  root.classList.add("knowledge-base");
  const focused = query.get("item")?.trim() || null;
  const actions = pageActions({ signal, feedback, setBusy });
  const list = pagedList({ path: `${base}/items`, signal, title: "知识条目", empty: "暂无知识条目",
    description: [focused && `当前页将高亮知识项 ${focused}。`, "按服务端分页读取，每页 50 条。"],
    headings: ["类型", "术语 / 标题", "译文", "领域", "状态", "使用次数", "更新时间", "操作"],
    filters: [filter("q", "搜索术语、译文、说明"), filter("domain", "领域"),
      choices("item_type", "筛选类型", types, "全部类型"), choices("status", "筛选状态", statuses, "全部状态")],
    fixed: { item: focused }, clearable: true,
    row: item => knowledgeRow(item, item.id === focused, () => remove(item)),
  });
  const file = Input({ hidden: true, type: "file", accept: ".csv,.json,.srt,text/csv,application/json,application/x-subrip",
    onChange: () => { if (file.files[0]) void upload(file.files[0]); } });
  const uploadButton = Button({ children: "批量导入 CSV/JSON/SRT", onClick: () => file.click() });
  const rebuildButton = Button({ children: "重新向量化", onClick: rebuild });
  const submit = Button({ type: "submit", tone: "primary", children: "添加到知识库" });
  const fields = {
    item_type: choices("item_type", "新增类型", types), status: choices("status", "新增状态", statuses),
    target_lang: Input({ name: "target_lang", value: "zh" }), domain: Input({ name: "domain" }),
    term: Input({ name: "term" }), translation: Input({ name: "translation" }), title: Input({ name: "title" }),
    confidence: Input({ name: "confidence", type: "number", value: 1, min: 0, max: 1, step: 0.01 }),
    description: Textarea({ name: "description", rows: 3 }), content: Textarea({ name: "content", rows: 5 }),
  };
  const { item_type: type, target_lang: lang, domain, confidence } = fields;
  const inputs = Object.entries(titles).filter(([name]) => name !== "content").map(([name, label]) => Field({ label, children: fields[name] }));
  const content = Field({ label: titles.content, children: fields.content });
  const extra = el("details", {}, el("summary", {}, "更多字段 · 正文（可选）"), content);
  lang.required = confidence.required = true;
  const editor = el("fieldset", { className: "vr-stack" },
    SectionHeader({ title: "条目设置", actions: [type, fields.status],
      description: "手动添加的条目会直接生成向量；如果 embedding 配置不可用，术语仍可保存但不会参与向量检索。" }),
    el("div", { className: "kb-fields" }, inputs), extra, el("div", {}, submit));
  const form = el("form", { novalidate: true, onSubmit: save, onInput: updateDraft, onChange: updateDraft }, editor);
  const tableArea = el("fieldset", {}, list.section);
  root.append(PageHeader({ title: "知识库",
    description: "管理翻译 RAG 使用的术语和文档。基础词、局部变量和一次性表达建议删除或保持未批准。",
    actions: [file, uploadButton, rebuildButton, ButtonLink({ to: "/settings/translate", children: "RAG 设置" })] }),
    actions.notice, el("details", { className: "vr-section" }, el("summary", {}, "新增条目"), form), tableArea);

  function setBusy(name) {
    uploadButton.disabled = rebuildButton.disabled = tableArea.disabled = Boolean(name);
    editor.disabled = name === "保存";
    submit.disabled = Boolean(name);
    submit.textContent = name === "保存" ? "保存中..." : "添加到知识库";
    uploadButton.textContent = name === "批量导入" ? "导入中..." : "批量导入 CSV/JSON/SRT";
    rebuildButton.textContent = name === "重新向量化" ? "重建中..." : "重新向量化";
  }
  function values() {
    return Object.fromEntries(Object.entries(fields).map(([name, input]) => [name, input.value]));
  }
  let baseline = values();
  function updateDraft() {
    const term = type.value === "term";
    fields.term.parentElement.hidden = fields.translation.parentElement.hidden = !term;
    fields.title.parentElement.hidden = term;
    fields.term.required = fields.translation.required = term;
    extra.hidden = !term;
    if (term && !extra.contains(content)) extra.append(content);
    if (!term && extra.contains(content)) extra.after(content);
    actions.guard.setEnabled(Object.entries(fields).some(([key, input]) => input.value !== baseline[key]));
  }
  function save(event) {
    event.preventDefault();
    const item = { ...values(), confidence: confidence.valueAsNumber, created_by: "manual" };
    // Never submit hidden fields left over from the other item type.
    if (item.item_type === "term") item.title = "";
    else item.term = item.translation = "";
    const error = validate(item);
    if (error) return actions.show(error, "warning");
    void actions.run("保存", async () => {
      await request(`${base}/items`, { signal, json: item });
      if (signal.aborted) return;
      fields.description.value = fields.content.value = "";
      if (item.item_type === "term") fields.term.value = fields.translation.value = "";
      else fields.title.value = "";
      confidence.value = "1";
      baseline = { ...values(), title: "", term: "", translation: "" };
      updateDraft();
      feedback.toast({ kind: "success", title: "已添加到知识库" });
      await list.reload();
    });
  }
  async function upload(selected) {
    const body = new FormData();
    body.append("file", selected);
    body.append("import_format", "auto");
    body.append("target_lang", lang.value.trim() || "zh");
    body.append("domain", domain.value.trim());
    await actions.run("批量导入", async () => {
      const result = await request(`${base}/import`, { method: "POST", signal, body });
      if (signal.aborted) return;
      feedback.toast({ kind: result.failed > 0 ? "warning" : "success", title: "知识库批量导入完成",
        message: `解析 ${result.parsed}，导入 ${result.imported}，跳过 ${result.skipped}，失败 ${result.failed}。` });
      await list.reload();
    });
    file.value = "";
  }
  function rebuild() {
    void actions.run("重新向量化", async () => {
      const result = await translateApi.rebuildEmbeddings(10000, { signal });
      if (signal.aborted) return;
      feedback.toast({ kind: result.failed > 0 ? "warning" : "success", title: "向量重建完成",
        message: `模型 ${result.embedding_model} (${result.dimensions}d)：更新 ${result.updated}/${result.total}，跳过 ${result.skipped}，失败 ${result.failed}。` });
      await list.reload();
    }, { title: "重新向量化知识库", tone: "warning", confirmLabel: "开始重建",
      message: "将使用已保存的 RAG embedding 配置重新生成最多 10000 条知识向量。切换 embedding 模型后建议执行。" });
  }
  function remove(item) {
    void actions.run("删除知识条目", async () => {
      await request(`${base}/items/${encodeURIComponent(item.id)}`, { signal, method: "DELETE" });
      if (!signal.aborted) await list.reload();
    }, { title: "删除知识条目", message: `确定删除「${item.term || item.title || item.id}」吗？此操作不会删除任务，只会移除知识库条目。` });
  }
  updateDraft();
  void list.reload();
  return list.dispose;
}
