import { Field, Input, Select, Textarea, el } from "../../components/ui.js";

export const caption = (...children) => el("p", { className: "vr-caption" }, children);
export const actions = (...children) => el("div", { className: "vr-actions" }, children);
export const stack = (...children) => el("div", { className: "vr-stack" }, children);
export const option = (value, label = value) => el("option", { value }, label);
export const differs = (a, b) => JSON.stringify(a) !== JSON.stringify(b);

// A refresh may adopt new server values only where the draft still matches its baseline.
export function mergeDraft(saved, draft, next, groups = []) {
  if (!saved) return structuredClone(next);
  const edited = new Set(Object.keys(next).filter(key => differs(saved[key], draft[key])));
  // A provider and its model are one selection, even when two providers share a model ID.
  for (const keys of groups) if (keys.some(key => edited.has(key))) keys.forEach(key => edited.add(key));
  return Object.fromEntries(Object.keys(next).map(key => [key, edited.has(key) ? draft[key] : next[key]]));
}

/** Bind controls to this form only. Keep empty numbers distinct from zero until submission. */
export function fields(draft, changed = () => {}) {
  const controls = {};
  function set(key, value) {
    const previous = draft[key];
    draft[key] = value;
    const control = controls[key];
    if (control?.type === "checkbox") control.checked = value;
    else if (control && control.value !== String(value ?? "")) control.value = value ?? "";
    changed(key, previous);
  }
  function text(key, label, { hint, ...attrs } = {}) {
    const make = attrs.rows ? Textarea : Input;
    const input = make({ name: key, value: draft[key], ...attrs, onInput: () => {
      const previous = draft[key];
      draft[key] = input.type === "number" && input.value !== "" ? input.valueAsNumber : input.value;
      changed(key, previous);
    } });
    controls[key] = input;
    return Field({ label, hint, children: input });
  }
  function number(key, label, min, max, step = 1, attrs = {}) {
    return text(key, label, { type: "number", min, max, step, ...attrs });
  }
  function check(key, label) {
    const input = el("input", { type: "checkbox", name: key, checked: !!draft[key], onChange: () => set(key, input.checked) });
    controls[key] = input;
    return el("label", { className: "vr-actions" }, input, label);
  }
  function select(key, label, items, hint) {
    const input = Select({ name: key, value: draft[key], children: items.map(item => item instanceof Node ? item : option(item)),
      onChange: () => set(key, typeof draft[key] === "number" ? Number(input.value) : input.value) });
    if (input.selectedIndex < 0 && draft[key]) input.prepend(option(draft[key], `当前配置：${draft[key]}`));
    input.value = draft[key] ?? "";
    controls[key] = input;
    return Field({ label, hint, children: input });
  }
  return { text, number, check, select, set, controls };
}

export const engines = () => [
  option("openvino", "OpenVINO（Intel Arc / CPU）"), option("cuda-whisper", "CUDA Whisper（NVIDIA / V100）"),
  option("auto-local", "本地自动调度（CUDA / OpenVINO）"), option("external-whisper", "在线 Whisper（OpenAI 兼容）"),
  option("groq-whisper", "GroqCloud Whisper"), option("cloudflare-workers-ai", "Cloudflare Workers AI"),
];
