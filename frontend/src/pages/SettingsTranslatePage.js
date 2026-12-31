import { translateApi } from "../api.js";
import { Button, ButtonLink, InlineNotice, PageHeader, el, pageStyles } from "../components/ui.js";
import { scopedSave } from "./settings-asr/scopedSave.js";
import { createRequestState } from "../lib/requestState.js";
import { createUnsavedChangesGuard } from "../lib/unsavedChanges.js";
import { beforeLeave } from "../router.js";
import { differs, mergeDraft } from "./settings-asr/fields.js";
import { fromServer, mainPayload } from "./settings-translate/form.js";
import { providerWorkspace } from "./settings-translate/providers.js";
import { embeddingTab, ragTab, runtimeView, skillsView, testTab, translationTab } from "./settings-translate/tabs.js";

const tabs = { translation: "翻译与模型", rag: "研究与知识", embedding: "向量索引", test: "连接测试" };
const tabIds = Object.keys(tabs);
const notice = (children, tone = "danger") => InlineNotice({ children, tone });

export default function SettingsTranslatePage({ root, signal, feedback }) {
  pageStyles(new URL("./SettingsTranslatePage.css", import.meta.url), { signal });
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm });
  const state = createRequestState(null, { signal });
  const catalog = createRequestState(null, { signal });
  const runtime = el("div"), skills = el("div"), output = el("div"), testOutput = el("div");
  const download = { model: "BAAI/bge-small-zh-v1.5", name: "" };
  const key = { value: "" };
  let active = "translation", saved, draft, test, translation, embedding, workspace, providers = [];
  let keySet = false, busy = false, providerDirty = false, indexStale = false;
  const refresh = Button({ children: "刷新", onClick: () => load(true) });
  const status = el("div", {}, "正在读取翻译配置…");
  const tabList = el("div", { className: "vr-actions", role: "tablist", "aria-label": "翻译设置", hidden: true });
  let bar = el("div", { hidden: true });
  const forms = {}, panels = {}, buttons = {};
  for (const [id, label] of Object.entries(tabs)) {
    forms[id] = el("fieldset", { className: "vr-stack" });
    panels[id] = el("div", { className: "vr-stack", role: "tabpanel", id: `tr-${id}`, "aria-labelledby": `tab-${id}`, hidden: true }, forms[id]);
    buttons[id] = Button({ id: `tab-${id}`, role: "tab", "aria-controls": `tr-${id}`, children: label, onClick: () => open(id), onKeyDown: event => {
      const index = tabIds.indexOf(id);
      const target = { ArrowLeft: (index + 3) % 4, ArrowRight: (index + 1) % 4, Home: 0, End: 3 }[event.key];
      if (target == null) return;
      event.preventDefault(); open(tabIds[target]); buttons[active].focus();
    } });
    tabList.append(buttons[id]);
  }
  root.classList.add("settings-translate");
  const saveBar = scopedSave(root, signal);
  root.append(PageHeader({ title: "翻译与 AI", description: "管理翻译模型服务、知识增强和向量索引。自动流水线的模型在“自动处理”中单独选择。",
    actions: [ButtonLink({ to: "/knowledge", children: "知识库" }), refresh] }), status, tabList, ...Object.values(panels), bar);

  function open(next) {
    active = next;
    for (const id of tabIds) {
      panels[id].hidden = active !== id;
      buttons[id].tabIndex = active === id ? 0 : -1;
      buttons[id].setAttribute("aria-selected", active === id);
    }
    update();
  }
  function update() {
    const locked = busy || state.state.loading;
    refresh.disabled = locked;
    if (!saved) return;
    for (const form of Object.values(forms)) form.disabled = locked;
    const dirty = differs(saved, draft) || !!key.value.trim();
    guard.setEnabled(dirty || providerDirty);
    const next = saveBar({ dirty, busy: locked, saveLabel: "保存翻译主表", local: providerDirty && "模型服务",
      locate: () => { open("translation"); return workspace.saveButton; }, onSave: () => save(false), onDiscard: () => {
      draft = { ...saved }; key.value = ""; render();
    }, dirtyLabel: "翻译主表待保存（含研究与向量）", cleanLabel: "翻译主表已同步",
    extraActions: active === "embedding" && Button({ tone: "danger", size: "xs", children: "清除 Embedding Key", disabled: locked || !keySet, onClick: clearKey }) });
    next.hidden = active === "test" && !dirty && !providerDirty;
    bar.replaceWith(next); bar = next;
  }
  function render() {
    test ??= { text: "Hello world. This is a translation test.", target_lang: draft.default_target_lang || "zh", style: draft.default_style || "口语自然" };
    const expanded = forms.translation.querySelector("details")?.open;
    translation = translationTab(draft, update);
    translation.setProviders(providers);
    forms.translation.replaceChildren(translation.node);
    if (expanded) forms.translation.querySelector("details").open = true;
    forms.rag.replaceChildren(ragTab(draft, update, skills));
    embedding = embeddingTab({ draft, changed: update, key, keySet, download, runtime, output, rebuild: () => save(true), runTest: testEmbedding, runDownload, reloadModels });
    forms.embedding.replaceChildren(embedding.node);
    forms.test.replaceChildren(testTab(test, testTranslation, testOutput));
    if (catalog.state.data?.dir === draft.rag_embedding_model_dir) embedding.showModels(catalog.state.data.rows);
    for (const form of Object.values(forms)) for (const control of form.querySelectorAll('input[type="number"]')) control.required = true;
    tabList.hidden = false;
    open(active);
  }
  function valid(ids) {
    for (const id of ids) {
      const invalid = [...forms[id].elements].find(control => !control.checkValidity());
      if (!invalid) continue;
      open(id);
      const details = invalid.closest("details");
      if (details) details.open = true;
      invalid.reportValidity();
      return false;
    }
    return true;
  }
  // Each optional slice has its own generation; a slow directory must not block editing.
  function optional(node, loader, view) {
    const slice = createRequestState(null, { signal });
    return async () => {
      if (!slice.state.data) node.textContent = "读取中…";
      const result = await slice.run(async signal => view(await loader({ signal })));
      if (!result || signal.aborted) return;
      node.replaceChildren();
      if (result.error) node.append(notice(`读取失败：${result.error.message}`, "warning"));
      if (result.data) node.append(result.data);
    };
  }
  const loadRuntime = optional(runtime, translateApi.embeddingRuntime, runtimeView);
  const loadSkills = optional(skills, translateApi.agentSkills, skillsView);
  async function reloadModels() {
    const dir = draft.rag_embedding_model_dir;
    const pending = catalog.run(async signal => {
      const rows = await translateApi.embeddingModels(dir, { signal });
      if (!Array.isArray(rows)) throw new Error("未返回模型列表");
      return { dir, rows };
    });
    embedding.models.textContent = "正在读取模型目录…";
    const result = await pending;
    if (!result || signal.aborted) return;
    if (dir !== draft.rag_embedding_model_dir) { embedding.models.textContent = "目录已更改，请刷新目录。"; return; }
    if (result.data?.dir === dir) embedding.showModels(result.data.rows);
    else embedding.models.replaceChildren();
    if (result.error) embedding.models.prepend(notice(`读取模型目录失败：${result.error.message}`, "warning"));
  }
  async function load(extras) {
    const pending = state.run(signal => translateApi.settings({ signal }));
    update();
    const result = await pending;
    if (!result || signal.aborted) return;
    try {
      if (result.error) throw new Error(result.error.message);
      const values = fromServer(result.data);
      draft = mergeDraft(saved, draft, values, [["summary_model_provider_id", "summary_model_id"],
        ["rag_embedding_provider", "rag_embedding_model", "rag_embedding_dimensions"]]);
      saved = values;
      indexStale = false;
      keySet = !!result.data.rag_embedding_api_key_set;
      status.hidden = true;
      render();
      if (!workspace) {
        workspace = providerWorkspace({ signal, feedback, saveIndex, onDirty: value => { providerDirty = value; update(); },
          onRows: rows => { providers = rows; translation.setProviders(rows); } });
        panels.translation.prepend(workspace.node);
      }
      if (extras) { void loadSkills(); void workspace.load(); }
      void loadRuntime(); void reloadModels();
    } catch (error) {
      status.hidden = false;
      status.replaceChildren(notice(`翻译配置读取失败，请刷新重试：${error.message}`));
    } finally { update(); }
  }
  // The built-in provider projects index_* from the same server record as the flat settings PUT.
  // Serialize just these writes and refresh the baseline without losing unrelated draft edits.
  async function saveIndex(id, data) {
    if (busy || state.state.loading) throw new Error("翻译主表操作中，请稍后保存 Index 服务。");
    busy = true; update();
    try {
      const row = await translateApi.saveModelProvider(id, data, { signal });
      if (signal.aborted) return;
      indexStale = true;
      await load(false);
      return row;
    } finally { busy = false; if (!signal.aborted) update(); }
  }
  async function run(title, operation) {
    if (busy || signal.aborted || state.state.loading) return;
    busy = true; update();
    try { await operation(); }
    catch (error) { if (!signal.aborted) feedback.toast({ kind: "error", title, message: error.message }); }
    finally { busy = false; if (!signal.aborted) update(); }
  }
  async function save(rebuild) {
    if (indexStale) {
      feedback.toast({ kind: "warning", title: "Index 服务已更新，请先刷新翻译配置再保存主表。" });
      return;
    }
    if (busy || signal.aborted || !valid(["translation", "rag", "embedding"])) return;
    if (rebuild && !await feedback.confirm({ title: "重建知识库向量", message: "将先保存整个翻译主表（含翻译行为、研究、向量设置及新密钥，不含模型服务），再重建最多 10000 条知识向量。重建失败不会撤销保存。", confirmLabel: "保存并重建", tone: "warning", signal })) return;
    await run("翻译主表保存失败", async () => {
      await translateApi.updateSettings(mainPayload(draft, key.value), { signal });
      if (signal.aborted) return;
      saved = { ...draft };
      if (key.value.trim()) keySet = true;
      key.value = "";
      render();
      if (rebuild) {
        output.textContent = "主表已保存，正在重建向量…";
        try {
          const row = await translateApi.rebuildEmbeddings(10000, { signal });
          if (signal.aborted) return;
          output.replaceChildren(notice(`主表已保存。${row.embedding_model} / ${row.dimensions}d：共 ${row.total} 条，更新 ${row.updated}，跳过 ${row.skipped}，失败 ${row.failed}。`, row.failed ? "warning" : "success"));
        } catch (error) {
          if (signal.aborted) return;
          output.replaceChildren(notice(`翻译主表已保存，但向量重建失败：${error.message}`, "warning"));
        }
      } else feedback.toast({ kind: "success", title: "翻译主表已保存" });
      await load(false);
    });
  }
  async function clearKey() {
    if (!keySet || !await feedback.confirm({ title: "清除 Embedding API Key", message: "仅清除后端保存的向量密钥和本页待填密钥，不保存其他草稿。", tone: "danger", confirmLabel: "清除", signal })) return;
    await run("清除密钥失败", async () => {
      await translateApi.updateSettings({ rag_embedding_api_key: "" }, { signal });
      if (signal.aborted) return;
      keySet = false; key.value = ""; render();
      feedback.toast({ kind: "success", title: "已清除 Embedding 密钥" });
    });
  }
  function runDownload() {
    return run("下载向量模型失败", async () => {
      if (!download.model.trim()) throw new Error("请填写模型名称");
      await translateApi.downloadEmbeddingModel({ model: download.model, name: download.name.trim() || null, model_dir: draft.rag_embedding_model_dir, force: false }, { signal });
      if (signal.aborted) return;
      feedback.toast({ kind: "success", title: "向量模型已下载" });
      await reloadModels();
    });
  }
  function testEmbedding() {
    if (!valid(["embedding"])) return;
    return run("向量测试失败", async () => {
      output.replaceChildren();
      const data = { text: "Rush B with an AWP" };
      for (const field of ["provider", "model", "model_dir", "dimensions", "device", "base_url", "timeout_seconds"]) data[field] = draft[`rag_embedding_${field}`];
      if (key.value.trim()) data.api_key = key.value.trim();
      const result = await translateApi.testEmbedding(data, { signal });
      if (!signal.aborted) output.replaceChildren(notice(`${result.provider}:${result.model} → ${result.dimensions}d${result.ok ? "" : `，期望 ${result.expected_dimensions}d`}`, result.ok ? "success" : "warning"));
    });
  }
  function testTranslation() {
    return run("翻译测试失败", async () => {
      testOutput.replaceChildren();
      const row = await translateApi.testTranslation(test, { signal });
      if (!signal.aborted) testOutput.replaceChildren(InlineNotice({ tone: "success", title: "连接与翻译正常", children: el("p", { className: "tr-result" }, row.translated_text) }));
    });
  }
  void load(true);
  return guard.dispose;
}
