import { InlineNotice, el } from "../../components/ui.js";
import { createUnsavedChangesGuard } from "../../lib/unsavedChanges.js";
import { beforeLeave } from "../../router.js";

// A single lock includes the confirmation dialog. A failed read after a
// successful write is reported by the list, never as a failed submission.
export function pageActions({ signal, feedback, setBusy }) {
  const notice = el("div", { hidden: true });
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm,
    title: "有未保存的修改", message: "离开当前页面会丢失尚未提交的内容。" });
  let busy = false;
  function show(children, tone = "success") {
    notice.hidden = false;
    notice.replaceChildren(InlineNotice({ tone, children }));
  }
  async function run(name, operation, confirmation) {
    if (busy || signal.aborted) return;
    busy = true;
    try {
      if (confirmation && !await feedback.confirm({ tone: "danger", confirmLabel: "删除", ...confirmation, signal })) return;
      if (signal.aborted) return;
      setBusy(name);
      notice.hidden = true;
      await operation();
    } catch (error) {
      if (!signal.aborted) {
        show(error.message, "danger");
        feedback.toast({ kind: "error", title: `${name}失败`, message: error.message });
      }
    } finally {
      busy = false;
      if (!signal.aborted) setBusy(null);
    }
  }
  return { notice, show, run, guard };
}
