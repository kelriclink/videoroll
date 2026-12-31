import { request } from "../../api.js";
import { Button, Field, InlineNotice, Input, Section, SectionHeader, el } from "../../components/ui.js";
import { createRequestState } from "../../lib/requestState.js";
import { choices, option, readRows } from "./lists.js";

const formats = ["auto", "ecdict", "csv", "tsv", "cc-cedict", "tmx", "tbx", "wiktextract"];

export function dictionaryImport({ signal, actions, refresh, updateGuard }) {
  const presets = createRequestState(null, { signal });
  const preset = choices("dictionary_preset", "导入预设", [], "特定字典导入");
  const format = choices("format_name", "词典格式", formats);
  const mode = choices("import_mode", "导入模式", ["upsert", "replace"]);
  const file = Input({ type: "file", name: "file" });
  const full = el("input", { type: "checkbox", name: "full_import" });
  const fields = {
    name: Input(), domain: Input(), source_lang: Input({ value: "en" }), target_lang: Input({ value: "zh" }),
    license: Input(), source_url: Input(), version: Input(), priority: Input({ type: "number", value: 0 }),
    max_entries: Input({ type: "number", value: 250000, min: 0 }),
  };
  const labels = Object.entries(fields).map(([name, input]) => {
    input.name = name;
    return Field({ label: name, children: input });
  });
  const submit = Button({ type: "submit", tone: "primary", children: "导入", disabled: true });
  const warning = el("div", { hidden: true });
  const controls = el("fieldset", { className: "vr-stack" },
    SectionHeader({ title: "导入词典", description: "支持 CSV、TSV、ECDICT、CC-CEDICT、TMX、TBX、Wiktextract JSONL。",
      actions: [preset, format, mode] }), warning,
    el("div", { className: "dictionary-fields" }, Field({ label: "file", children: file }), labels),
    el("div", { className: "vr-between" }, el("label", { className: "vr-actions" }, full, "全量导入"), submit));
  const form = el("form", { onSubmit: upload, onInput: changed, onChange: changed }, controls);
  const section = Section({ children: form });
  const snapshot = () => JSON.stringify([preset.value, format.value, mode.value, full.checked,
    ...Object.values(fields).map(field => field.value)]);
  let baseline = snapshot();

  function changed() {
    fields.max_entries.disabled = full.checked;
    submit.disabled = !file.files.length;
    updateGuard();
  }
  function language() {
    return { source_lang: fields.source_lang.value.trim(), target_lang: fields.target_lang.value.trim() || "zh",
      domain: fields.domain.value.trim() };
  }
  preset.addEventListener("change", () => {
    const entry = presets.state.data?.find(item => item.key === preset.value);
    if (!entry) return;
    format.value = formats.includes(entry.format_name) ? entry.format_name : "auto";
    for (const [name, field] of Object.entries(fields)) field.value = entry[name] ?? "";
    fields.target_lang.value ||= "zh";
    fields.priority.value ||= "0";
    full.checked = Boolean(entry.recommended_full_import);
    fields.max_entries.value = entry.recommended_max_entries || 0;
  });
  presets.subscribe(({ data, error, loading }) => {
    preset.disabled = loading || !data?.length;
    warning.hidden = !error;
    if (error) warning.replaceChildren(InlineNotice({ tone: "warning",
      children: `导入预设读取失败，仍可手动填写。${error.message}` }));
    if (data && !loading && !error) {
      const selected = preset.value;
      preset.replaceChildren(option("", "特定字典导入"), ...data.map(item => option(item.key, item.label)));
      preset.value = selected;
    }
  });
  function loadPresets() {
    return presets.run(signal => readRows("/subtitle/dictionaries/import-presets", signal));
  }
  function upload(event) {
    event.preventDefault();
    const selected = file.files[0];
    if (!selected) return actions.show("请选择词典文件", "warning");
    const body = new FormData();
    const name = fields.name.value.trim() || selected.name.replace(/\.[^.]+$/, "");
    const values = { dictionary_preset: preset.value, name, format_name: format.value, ...language(),
      license: fields.license.value.trim(), source_url: fields.source_url.value.trim(), version: fields.version.value.trim(),
      priority: fields.priority.valueAsNumber || 0, import_mode: mode.value, full_import: full.checked,
      max_entries: full.checked ? 0 : fields.max_entries.valueAsNumber || 0 };
    body.append("file", selected);
    for (const [key, value] of Object.entries(values)) body.append(key, String(value));
    void actions.run("导入词典", async () => {
      const result = await request("/subtitle/dictionaries/import", { method: "POST", body, signal });
      if (signal.aborted) return;
      actions.show(`导入 ${result.upserted}/${result.parsed}，跳过 ${result.skipped}${result.full_import ? "（全量导入）" : ""}。`);
      file.value = "";
      baseline = snapshot();
      changed();
      await refresh();
    }, mode.value === "replace" ? { title: "替换词典", confirmLabel: "替换并导入",
      message: `即将以 replace 模式导入「${name}」，可能覆盖已有条目。确定继续吗？` } : null);
  }
  return { section, loadPresets, language, dirty: () => file.files.length > 0 || snapshot() !== baseline,
    setBusy(name) {
      controls.disabled = Boolean(name);
      submit.textContent = name === "导入词典" ? "导入中..." : "导入";
    } };
}
