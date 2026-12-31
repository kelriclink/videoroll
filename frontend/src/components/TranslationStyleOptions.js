import { el } from "./ui.js";

export function TranslationStyleOptions() {
  return ["口语自然", "正式严谨", "电商营销", "高强度玩梗"].map(value =>
    el("option", { value }, value === "高强度玩梗" ? `${value}（B站熟肉）` : value));
}
