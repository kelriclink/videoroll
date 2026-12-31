import { SettingsSaveBar, el } from "../../components/ui.js";
import { createUnsavedChangesGuard } from "../../lib/unsavedChanges.js";
import { beforeLeave } from "../../router.js";

// Keep the sticky bar a direct child of the page. Do not replace controls or
// repeatedly announce the same status while the user types.
export function mountSaveBar({ root, signal, feedback, message, ...actions }) {
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm, message });
  let bar = el("div", { hidden: true });
  let previous;
  root.append(bar);
  return (dirty, busy) => {
    guard.setEnabled(dirty);
    if (previous?.dirty === dirty && previous?.busy === busy) return;
    previous = { dirty, busy };
    const next = SettingsSaveBar({ ...actions, dirty, busy });
    bar.replaceWith(next);
    bar = next;
  };
}

export function configItem(label, value) {
  return el("div", {}, el("div", { className: "vr-caption" }, label), value);
}
