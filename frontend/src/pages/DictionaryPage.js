import { request } from "../api.js";
import {
  Button, ButtonLink, EmptyState, InlineNotice, Input, Link, PageHeader, Section, SectionHeader, el, pageStyles,
} from "../components/ui.js";
import { createRequestState } from "../lib/requestState.js";
import { pageActions } from "./knowledge-tools/actions.js";
import { dictionaryImport } from "./knowledge-tools/dictionaryImport.js";
import { cell, choices, dateCell, filter, option, pagedList, readRows, table } from "./knowledge-tools/lists.js";

const base = "/subtitle/dictionaries";
const sourceUrl = source => `${base}/sources/${encodeURIComponent(source.id)}`;
const entryUrl = entry => `${base}/entries/${encodeURIComponent(entry.id)}`;
const translations = entry => entry.translations?.slice(0, 4).join(" / ") || entry.translation || "-";
const quality = entry => Number.isFinite(entry.quality) ? entry.quality.toFixed(2) : "-";
const small = (children, onClick, tone) => Button({ size: "xs", children, onClick, tone });
const buttons = (...children) => cell(el("div", { className: "vr-actions" }, children));

export default function DictionaryPage({ root, signal, feedback }) {
  pageStyles(new URL("./DictionaryPage.css", import.meta.url), { signal });
  root.classList.add("dictionary");
  const sources = createRequestState(null, { signal });
  const priorities = new Map();
  const actions = pageActions({ signal, feedback, setBusy });
  const importer = dictionaryImport({ signal, actions, refresh, updateGuard });
  const source = choices("source_id", "筛选词典来源", [], "全部来源");
  const entries = pagedList({ signal, path: `${base}/entries`, title: "词典条目", empty: "暂无条目",
    headings: ["Term", "Translation", "Source", "Quality", "Usage", "Action"],
    filters: [filter("q", "搜索"), filter("target_lang", "target", "zh"), filter("domain", "domain"), source],
    row: entryRow });
  const sourceTable = table("词典来源", ["Name", "Lang", "Entries", "License", "Priority", "Updated", "Action"]);
  const count = el("span");
  const sourceStatus = el("div");
  const sourceSection = Section({ className: "vr-stack", children: [
    SectionHeader({ title: "词典来源", description: count }), sourceStatus, sourceTable.wrap,
  ] });
  const lookupTerm = filter("term", "term");
  const exact = el("input", { name: "exact", type: "checkbox", checked: true });
  const lookupButton = Button({ type: "submit", children: "查找", disabled: true });
  const lookupTable = table("Lookup", ["Term", "Translation", "Source", "Quality"]);
  const lookupStatus = el("div", { hidden: true });
  lookupTable.wrap.hidden = true;
  lookupTerm.addEventListener("input", () => { lookupButton.disabled = !lookupTerm.value.trim(); });
  const lookupSection = Section({ className: "vr-stack", children: [
    SectionHeader({ title: "Lookup", description: "使用导入表单中的源语言、目标语言和领域查词。" }),
    el("form", { className: "vr-actions", onSubmit: lookup }, lookupTerm,
      el("label", { className: "vr-actions" }, exact, "exact"), lookupButton), lookupStatus, lookupTable.wrap,
  ] });
  const tools = el("fieldset", { className: "vr-stack" }, sourceSection, entries.section, lookupSection);
  const refreshButton = Button({ children: "刷新", onClick: () => refresh(true) });
  root.append(PageHeader({ title: "Dictionaries", description: "导入词典和术语表，供翻译 RAG 查找。",
    actions: [ButtonLink({ to: "/knowledge", children: "Knowledge Base" }), refreshButton] }),
    actions.notice, importer.section, tools);

  function updateGuard() {
    actions.guard.setEnabled(importer.dirty() || priorities.size > 0);
  }
  function setBusy(name) {
    importer.setBusy(name);
    refreshButton.disabled = tools.disabled = Boolean(name);
    lookupButton.textContent = name === "查找" ? "查找中..." : "查找";
  }
  function loadSources() {
    return sources.run(signal => readRows(`${base}/sources`, signal));
  }
  function refresh(includePresets = false) {
    // Separate request states: changing a filter only supersedes the entries read.
    return Promise.all([loadSources(), entries.reload(), includePresets && importer.loadPresets()]);
  }
  function showSources({ data, error, loading }) {
    count.textContent = data ? `${data.length} sources${loading ? "，刷新中..." : ""}` : "";
    sourceStatus.replaceChildren();
    if (error) sourceStatus.append(InlineNotice({ tone: "warning", children:
      `词典来源读取失败：${error.message}${data ? "。仍显示上次成功的查询结果。" : ""}` }));
    else if (loading && !data) sourceStatus.append(EmptyState({ children: "加载中..." }));
    else if (data && !data.length) sourceStatus.append(EmptyState({ children: "暂无词典来源" }));
    sourceStatus.hidden = !sourceStatus.childElementCount;
    sourceTable.wrap.hidden = !data?.length;
    if (error || loading || !data) return;
    const selected = source.value;
    source.replaceChildren(option("", "全部来源"), ...data.map(item => option(item.id, item.name)));
    if (data.some(item => item.id === selected)) source.value = selected;
    else if (selected) void entries.reset();
    sourceTable.body.replaceChildren(...data.map(sourceRow));
  }
  function priorityEditor(item) {
    const input = Input({ type: "number", required: true, "aria-label": `${item.name} 优先级`,
      value: priorities.get(item.id) ?? item.priority });
    const save = Button({ type: "submit", size: "xs", children: "保存", hidden: !priorities.has(item.id) });
    input.addEventListener("input", () => {
      if (input.valueAsNumber === item.priority) priorities.delete(item.id);
      else priorities.set(item.id, input.value);
      save.hidden = !priorities.has(item.id);
      updateGuard();
    });
    return el("form", { className: "dictionary-priority vr-actions", onSubmit: event => {
      event.preventDefault();
      if (!save.hidden) updateSource(item, { priority: input.valueAsNumber });
    } }, input, save);
  }
  function sourceRow(item) {
    return el("tr", {},
      cell(el("strong", {}, item.name), el("div", { className: "vr-caption" }, el("code", {}, item.slug))),
      cell(`${item.source_lang || "*"} -> ${item.target_lang}`), cell(item.entry_count), cell(item.license || "-"),
      cell(priorityEditor(item)), dateCell(item.updated_at),
      buttons(small("筛选", () => { source.value = item.id; void entries.reset(); }),
        small(item.enabled ? "禁用" : "启用", () => updateSource(item, { enabled: !item.enabled })),
        small("删除", () => deleteSource(item), "danger")));
  }
  function updateSource(item, patch) {
    void actions.run("更新词典来源", async () => {
      await request(sourceUrl(item), { method: "PUT", signal, json: patch });
      if (signal.aborted) return;
      if ("priority" in patch) {
        priorities.delete(item.id);
        updateGuard();
      }
      await loadSources();
    });
  }
  function deleteSource(item) {
    void actions.run("删除词典来源", async () => {
      await request(sourceUrl(item), { method: "DELETE", signal });
      if (signal.aborted) return;
      priorities.delete(item.id);
      updateGuard();
      if (source.value === item.id) {
        source.value = "";
        await Promise.all([loadSources(), entries.reset()]);
      } else await refresh();
    }, { title: "删除词典来源", message: `确定删除「${item.name}」及其 ${item.entry_count} 个条目吗？` });
  }
  function entryRow(entry) {
    return el("tr", {},
      cell(el("strong", {}, entry.term), el("div", { className: "vr-caption" }, entry.pos || entry.domain || "-")),
      cell(translations(entry), el("div", { className: "vr-caption vr-truncate", title: entry.definition }, entry.definition || "-")),
      cell(entry.source_name), cell(quality(entry)), cell(entry.usage_count),
      buttons(small("入库", () => promote(entry)),
        small(entry.enabled ? "禁用" : "启用", () => changeEntry(entry, false)),
        small("删除", () => changeEntry(entry, true), "danger")));
  }
  function changeEntry(entry, remove) {
    void actions.run(remove ? "删除词典条目" : "更新词典条目", async () => {
      await request(entryUrl(entry), remove ? { method: "DELETE", signal }
        : { method: "PUT", signal, json: { enabled: !entry.enabled } });
      if (signal.aborted) return;
      await Promise.all([entries.reload(), remove && loadSources()]);
    }, remove ? { title: "删除词典条目", message: `确定删除「${entry.term}」吗？` } : null);
  }
  function promote(entry) {
    void actions.run("入库", async () => {
      const result = await request(`${base}/promote`, { signal, json: {
        entry_id: entry.id, status: "approved", confidence: Math.max(0.85, entry.quality || 0),
      } });
      if (signal.aborted) return;
      const id = result.knowledge_item_id;
      actions.show(["已入库：", Link({ to: `/knowledge?item=${encodeURIComponent(id)}`, children: id })]);
      feedback.toast({ kind: "success", title: "已添加到知识库", message: id });
    });
  }
  function lookup(event) {
    event.preventDefault();
    const term = lookupTerm.value.trim();
    if (!term) return;
    const json = { term, ...importer.language(), exact: exact.checked, limit: 20 };
    void actions.run("查找", async () => {
      const result = await request(`${base}/lookup`, { signal, json });
      if (signal.aborted) return;
      lookupStatus.hidden = false;
      lookupStatus.textContent = `「${term}」查找结果：${result.count} 条`;
      lookupTable.wrap.hidden = !result.results.length;
      lookupTable.body.replaceChildren(...result.results.map(entry => el("tr", {},
        cell(entry.term), cell(translations(entry)), cell(entry.source_name), cell(quality(entry)))));
    });
  }
  sources.subscribe(showSources);
  void refresh(true);
  return entries.dispose;
}
