import { el, Field, Select } from "./ui.js";

export function ModelChoiceSelect({ providers, providerId, modelId, onChange, disabled = false }) {
  // Index-Translate has its own transport, not an OpenAI-compatible service.
  const compatible = providers.filter(item => item.api_type !== "index_translate");
  const provider = Select({ disabled: disabled || !compatible.length, value: providerId,
    children: [el("option", { value: "" }, "请选择模型服务"), compatible.map(item => el("option", { value: item.id }, item.name))] });
  const model = Select({ onChange: () => onChange(provider.value, model.value) });
  function syncModels(selected) {
    const active = compatible.find(item => item.id === provider.value);
    const models = active?.models ?? [];
    model.disabled = disabled || !active;
    model.replaceChildren(...models.map(item => el("option", { value: item.id }, item.id)));
    if (!models.some(item => item.id === selected)) model.prepend(el("option", { value: "" }, "请选择模型"));
    model.value = selected ?? models[0]?.id ?? "";
    if (model.selectedIndex < 0) model.value = "";
  }
  syncModels(modelId);
  provider.addEventListener("change", () => {
    syncModels();
    onChange(provider.value, model.value);
  });
  return el("div", { className: "vr-stack" },
    el("div", { className: "vr-actions" }, Field({ label: "模型提供方", children: provider }), Field({ label: "翻译模型", children: model })),
    el("p", { className: "vr-caption" }, "模型和参数在「翻译 / RAG → 模型提供方」中管理。任务未指定时继承全局模型。"));
}
