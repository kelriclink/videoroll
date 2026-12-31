import { request, translateApi } from "../../api.js";
import { Button, InlineNotice, Input, Section, SectionHeader, Select, TechnicalDetails, el } from "../../components/ui.js";
import { actions, caption, differs, fields, option, stack } from "../settings-asr/fields.js";

const grid = (...children) => el("div", { className: "tr-grid" }, children);
const activityPath = "/bilibili/publish/settings";

function activitySwitch(signal) {
  const status = el("div", { className: "vr-caption" });
  const input = el("input", { type: "checkbox", disabled: true, onChange: () => run(true) });
  const retry = Button({ size: "xs", children: "重新读取活动设置", hidden: true, onClick: () => run(false) });
  let enabled = false;
  async function run(write) {
    input.disabled = true;
    retry.hidden = true;
    status.textContent = write ? "保存中…" : "读取中…";
    try {
      const result = await request(activityPath, write ? { method: "PUT", json: { ai_activity_enabled: input.checked }, signal } : { signal });
      if (signal.aborted) return;
      if (typeof result?.ai_activity_enabled !== "boolean") throw new Error("未返回活动开关状态");
      input.checked = enabled = result.ai_activity_enabled;
      input.disabled = false;
      status.textContent = "此开关立即单独保存。投稿前用自动处理选定的模型筛选活动，失败不覆盖手动选择；活动资格和奖励以平台为准。";
    } catch (error) {
      if (signal.aborted) return;
      input.checked = enabled;
      retry.hidden = false;
      status.replaceChildren(InlineNotice({ tone: "warning", children: error.message }));
    }
  }
  void run(false);
  return stack(el("label", { className: "vr-actions" }, input, "AI 智能参与 B站投稿活动"), status, retry);
}

function providerDraft(row) {
  if (!row) return { name: "", base_url: "https://api.openai.com/v1", api_type: "openai", models: [], timeout_seconds: 180, max_retries: 3, options: {} };
  const { name, base_url, api_type, models, timeout_seconds, max_retries, options } = row;
  return structuredClone({ name, base_url, api_type, models, timeout_seconds, max_retries, options: options ?? {} });
}

export function validateProvider(draft) {
  const index = draft.api_type === "index_translate";
  if (!draft.models.length) throw new Error("至少需要配置一个模型");
  if (index && draft.models.length !== 1) throw new Error("内建翻译服务只能配置一个模型");
  if (!draft.name.trim() || !draft.base_url.trim()) throw new Error("请填写服务名称和 API 地址");
  const ids = new Set();
  for (const model of draft.models) {
    const id = model.id.trim();
    if (!id || id.length > 256 || ids.has(id)) throw new Error("模型 ID 不能为空、重复或超过 256 字符");
    ids.add(id);
    for (const n of [model.context_window, model.max_output_tokens]) {
      if (n != null && (!Number.isSafeInteger(n) || n <= 0)) throw new Error(`${id}：Token 数必须是正整数且能被精确保存`);
    }
    if (model.context_window != null && model.max_output_tokens != null && model.max_output_tokens >= model.context_window) throw new Error(`${id}：最大输出 Token 必须小于上下文窗口`);
    if (model.temperature != null && (model.temperature < 0 || model.temperature > 2)) throw new Error(`${id}：温度范围为 0–2`);
  }
}

function indexOptions(draft, update) {
  const view = { batch_size: 12, context_chars: 6000, domain: "视频字幕", glossary: "", instruction: "", ...draft.options };
  const { text, number } = fields(view, key => { draft.options[key] = view[key]; update(); });
  return TechnicalDetails({ summary: "Index-Translate 高级参数", children: stack(
    grid(number("batch_size", "每批字幕数", 1, 30, 1, { required: true }), number("context_chars", "原文参考上限（字符）", 4000, 100000, 1000, { required: true })),
    text("domain", "内容领域"), text("glossary", "固定术语", { rows: 2, placeholder: "PCB:印刷电路板, I2C:I2C" }), text("instruction", "额外翻译要求", { rows: 3 })) });
}

function modelEditor(model, apiType, update) {
  const index = apiType === "index_translate";
  const { text, number, check, select, controls } = fields(model, key => {
    if (["temperature", "context_window", "max_output_tokens"].includes(key) && model[key] === "") model[key] = null;
    update();
  });
  const effort = [option("low", "低"), option("medium", "中"), option("high", "高")];
  const editor = stack(grid(text("id", "模型 ID", { maxlength: 256, disabled: index }), number("temperature", "温度", 0, 2, "any"),
    number("max_output_tokens", "最大输出 Token", 1, undefined, 1, { placeholder: "使用上游默认" })),
    !index && TechnicalDetails({ summary: "模型高级参数", children: grid(number("context_window", "上下文窗口 Token", 1), check("enable_thinking", "启用模型推理"),
      apiType === "openai" && [check("fast_mode", "OpenAI Fast 模式（可能额外计费）"),
        select("openai_reasoning_effort", "OpenAI 推理强度（须模型支持）", [option("default", "上游默认"), option("none", "关闭"), option("minimal", "极低"), ...effort, option("xhigh", "极高"), option("max", "最大")])],
      check("agent_stream", "Agent 实时流式输出"), apiType === "cerebras" && [select("reasoning_effort", "推理强度", effort),
        select("reasoning_format", "推理输出", [option("parsed", "分离显示"), option("hidden", "隐藏"), option("raw", "混入原始响应")])]) }));
  if (controls.agent_stream) controls.agent_stream.checked = model.agent_stream ?? true;
  if (controls.openai_reasoning_effort) controls.openai_reasoning_effort.value = model.openai_reasoning_effort ?? "default";
  return editor;
}

// This subtree stays mounted across tabs and main-form saves. Only explicit service changes may reset its draft.
export function providerWorkspace({ signal, feedback, onDirty, onRows, saveIndex }) {
  let rows = [], selected, draft, saved, modelIndex = 0, dirty = false, pendingId = "";
  const status = el("div", { hidden: true });
  const list = el("div", { className: "tr-provider-list" });
  const detail = stack();
  const add = Button({ children: "添加模型服务", size: "xs", onClick: () => choose(null) });
  const reload = Button({ children: "刷新服务", size: "xs", onClick: () => load() });
  const save = Button({ children: "保存模型服务", tone: "primary", onClick: () => mutate(false) });
  const discard = Button({ children: "放弃服务修改", onClick: () => reset(selected) });
  const panel = el("fieldset", { className: "vr-stack" }, actions(add, reload), el("div", { className: "tr-providers" }, list, detail));
  const node = Section({ className: "vr-stack", children: [SectionHeader({ title: "模型服务", description: "模型服务单独保存。自动任务使用的模型在“自动处理”中选择。" }), activitySwitch(signal), panel, status] });
  function update() {
    dirty = !!pendingId || differs(saved, draft);
    onDirty(dirty);
    save.disabled = discard.disabled = !dirty;
  }
  function report(message, tone = "danger") {
    status.hidden = false;
    status.replaceChildren(InlineNotice({ tone, children: message }));
  }
  function sidebar() {
    list.replaceChildren(...rows.map(row => Button({ children: `${row.name} · ${row.kind === "builtin" ? "内建" : "自定义"}`,
      "aria-pressed": row.id === selected?.id, onClick: () => choose(row) })));
  }
  async function choose(row) {
    if (row?.id === selected?.id && draft) return;
    if (dirty && !await feedback.confirm({ title: "切换模型服务", message: "将丢弃当前模型服务的未保存修改。翻译主表不受影响。", confirmLabel: "放弃并切换", tone: "warning", signal })) return;
    if (!signal.aborted && !panel.disabled) reset(row);
  }
  function reset(row) {
    selected = row;
    pendingId = "";
    saved = providerDraft(row);
    draft = structuredClone(saved);
    modelIndex = 0;
    status.hidden = true;
    sidebar();
    render(); update();
  }
  async function load() {
    if (panel.disabled || signal.aborted) return;
    panel.disabled = true;
    try {
      await readRows();
      if (signal.aborted) return;
      status.hidden = true;
      if (!dirty) reset(rows.find(row => row.id === selected?.id) ?? rows[0]);
      else sidebar();
    } catch (error) {
      if (!signal.aborted) report(`读取模型服务失败：${error.message}`);
    } finally { panel.disabled = false; }
  }
  async function readRows() {
    const data = await translateApi.modelProviders({ signal });
    if (signal.aborted) return;
    if (!Array.isArray(data) || data.some(row => !row?.id || !Array.isArray(row.models))) throw new Error("模型服务目录响应无效");
    rows = data;
    onRows(rows);
  }
  async function mutate(remove) {
    if (panel.disabled || signal.aborted) return;
    if (remove && (!selected?.deletable || !await feedback.confirm({ title: "删除模型服务", message: `确定删除 ${selected.name} 并放弃其草稿？尚未执行的任务将无法解析该服务，已完成任务不受影响。`, tone: "danger", confirmLabel: "删除", signal }))) return;
    if (signal.aborted || panel.disabled) return;
    let written = false;
    try {
      if (!remove) {
        if (pendingId) throw new Error("请先添加手动输入的模型 ID，或清空输入框再保存。");
        validateProvider(draft);
        if (![...panel.elements].every(input => input.reportValidity())) return;
      }
      panel.disabled = true;
      let id = selected?.id;
      if (remove) await translateApi.removeModelProvider(id, { signal });
      else {
        const data = structuredClone(draft);
        if (data.api_key?.trim()) data.api_key = data.api_key.trim();
        else delete data.api_key;
        const result = data.api_type === "index_translate" ? await saveIndex(id, data)
          : await translateApi.saveModelProvider(id ?? null, data, { signal });
        if (signal.aborted) return;
        id = result?.id ?? id;
        delete draft.api_key;
        const row = { kind: "custom", ...selected, ...draft, ...result, id };
        if (id) rows = [...rows.filter(v => v.id !== id), row];
      }
      if (signal.aborted) return;
      written = true;
      if (remove) rows = rows.filter(row => row.id !== id);
      reset(rows.find(row => row.id === id) ?? rows[0]);
      onRows(rows);
      await readRows();
      if (signal.aborted) return;
      reset(rows.find(row => row.id === id) ?? rows[0]);
      report(remove ? "已删除模型服务" : "模型服务已保存", "success");
    } catch (error) {
      if (!signal.aborted) report((written ? "操作已成功，但目录刷新失败：" : "") + error.message, written ? "warning" : "danger");
    } finally { panel.disabled = false; }
  }
  function render() {
    const custom = !selected || selected.kind === "custom";
    const index = draft.api_type === "index_translate";
    const { text, select, number, controls } = fields(draft, key => {
      if (key === "api_type") showModels();
      if (key === "api_key" && !draft.api_key) delete draft.api_key;
      update();
    });
    const editor = stack(), catalog = stack(), tabs = actions();
    const manual = Input({ placeholder: "手动输入模型 ID", "aria-label": "手动输入模型 ID", maxlength: 256,
      onInput: () => { pendingId = manual.value.trim(); update(); },
      onKeyDown: e => { if (e.key === "Enter" && !e.isComposing) addModel(manual.value); } });
    function addModel(raw, info) {
      const id = raw.trim();
      if (!id || id.length > 256 || index) return;
      modelIndex = draft.models.findIndex(m => m.id === id);
      if (modelIndex < 0) {
        modelIndex = draft.models.length;
        draft.models.push({ id, context_window: info?.context_window ?? null, max_output_tokens: info?.max_output_tokens ?? null,
          temperature: 0.2, enable_thinking: false, reasoning_effort: "medium", reasoning_format: "parsed" });
      }
      manual.value = pendingId = "";
      showModels(); update();
    }
    async function pull() {
      if (!selected?.supports_remote_catalog || panel.disabled || signal.aborted) return;
      panel.disabled = true;
      try {
        const { models, details } = await translateApi.remoteProviderModels(selected.id, { signal });
        if (signal.aborted) return;
        const info = caption();
        const menu = Select({ "aria-label": "远程模型", children: models.map(id => option(id)), onChange: display });
        function display() {
          const row = details?.[menu.value];
          info.textContent = `上下文 ${row?.context_window ?? "接口未声明"} · 最大输出 ${row?.max_output_tokens ?? "接口未声明"}`;
        }
        display();
        catalog.replaceChildren(models.length ? stack(actions(menu, Button({ children: "加入模型列表", onClick: () => addModel(menu.value, details?.[menu.value]) })), info) : caption("接口没有返回可用模型。"));
        status.hidden = true;
      } catch (error) { if (!signal.aborted) report(error.message); }
      finally { panel.disabled = false; }
    }
    function showModels() {
      const model = draft.models[modelIndex];
      tabs.replaceChildren(...draft.models.map((item, i) => Button({ size: "xs", children: item.id, "aria-pressed": i === modelIndex,
        onClick: () => { modelIndex = i; showModels(); } })));
      if (!model) { editor.replaceChildren(caption("尚未配置模型。")); return; }
      if (custom && draft.models.length > 1) tabs.append(Button({ tone: "danger", size: "xs", children: "移除模型", onClick: () => {
        draft.models.splice(modelIndex, 1); modelIndex = 0; showModels(); update();
      } }));
      editor.replaceChildren(modelEditor(model, draft.api_type, () => { tabs.children[modelIndex].textContent = model.id; update(); }));
    }
    detail.replaceChildren(SectionHeader({ title: selected?.name || "新建模型服务", description: custom ? "可为一个服务配置多个模型。" : "内建服务，不能删除。",
      actions: [selected?.deletable && Button({ tone: "danger", children: "删除服务", onClick: () => mutate(true) }), discard, save] }),
      index ? InlineNotice({ title: "Index-Translate 官方免费服务", children: "接口地址和模型固定，无需 API 密钥。" }) : grid(
        text("name", "服务名称", { disabled: !custom }), select("api_type", "接口类型", [option("openai", "OpenAI 兼容"), option("cerebras", "Cerebras")]),
        text("base_url", "API 地址", { disabled: !custom }), text("api_key", "API 密钥", { type: "password", autocomplete: "new-password", placeholder: selected?.api_key_set ? "已设置；留空保持不变" : "可留空" }),
        number("timeout_seconds", "请求超时（秒）", 5, 1200, 1, { required: true }), number("max_retries", "网络失败重试次数", 1, 10, 1, { required: true })),
      actions(custom && [manual, Button({ children: "添加", onClick: () => addModel(manual.value) })],
        !index && selected?.supports_remote_catalog && Button({ children: "从接口读取模型", onClick: pull })), catalog, tabs, editor);
    if (index) detail.append(indexOptions(draft, update));
    else controls.api_type.disabled = !custom;
    showModels();
  }
  return { node, load, saveButton: save };
}
