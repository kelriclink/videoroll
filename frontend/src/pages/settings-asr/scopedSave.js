import { Button, SettingsSaveBar, pageStyles } from "../../components/ui.js";

// The main PUT never includes the nested editor. A shortcut only locates its
// own save action; it must not mutate either draft or bypass validation.
export function scopedSave(root, signal) {
  pageStyles(new URL("./scopedSave.css", import.meta.url), { signal });
  root.addEventListener("focusin", ({ target }) => {
    const bar = root.querySelector(".vr-save-bar.is-pending");
    if (!bar || bar.contains(target)) return;
    if (target.getBoundingClientRect().bottom > bar.getBoundingClientRect().top) target.scrollIntoView({ block: "center" });
  }, { signal });
  return ({ local, locate, extraActions, ...props }) => {
    const shortcut = local && Button({ tone: "warning", size: "xs", children: `${local}待保存`, onClick: () => {
      const button = locate();
      button.scrollIntoView({ block: "center" });
      button.focus({ preventScroll: true });
    } });
    const bar = SettingsSaveBar({ ...props, extraActions: [shortcut, extraActions] });
    if (props.dirty || local) bar.classList.add("is-pending");
    if (!props.dirty) bar.classList.add("is-clean");
    if (local) bar.querySelector('[role="status"]').dataset.tone = "warning";
    return bar;
  };
}
