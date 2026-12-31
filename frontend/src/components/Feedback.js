import { Button, Modal, el } from "./ui.js";

export function createFeedback() {
  const container = el("div", { className: "vr-toasts", "aria-live": "polite" });
  document.body.append(container);

  function toast({ title, message, kind = "info" }) {
    const text = typeof message === "string" ? message.trim() : message;
    const item = el("div", { className: "vr-notice vr-between", "data-tone": kind === "error" ? "danger" : kind },
      el("div", {}, el("strong", {}, title), text && el("p", {}, typeof text === "string" && text.length > 700 ? `${text.slice(0, 699)}…` : text)),
      Button({ tone: "ghost", size: "xs", "aria-label": "关闭提示", onClick: dismiss, children: "×" }));
    const timer = setTimeout(dismiss, kind === "error" ? 9000 : 5000);
    function dismiss() {
      clearTimeout(timer);
      item.remove();
    }
    container.append(item);
    if (container.childElementCount > 4) container.firstElementChild.remove();
    return dismiss;
  }

  function confirm({ title, message, tone = "default", confirmLabel = "确认", cancelLabel = "取消", signal }) {
    return new Promise(resolve => {
      if (signal?.aborted) return resolve(false);
      const cancel = () => dialog.close("cancel");
      const dialog = Modal({ title, children: message, actions: [
        Button({ onClick: cancel, autofocus: true, children: cancelLabel }),
        Button({ onClick: () => dialog.close("ok"), tone: tone === "default" ? "primary" : tone, children: confirmLabel }),
      ] });
      dialog.addEventListener("close", () => {
        signal?.removeEventListener("abort", cancel);
        dialog.remove();
        resolve(!signal?.aborted && dialog.returnValue === "ok");
      }, { once: true });
      signal?.addEventListener("abort", cancel, { once: true });
      document.body.append(dialog);
      dialog.showModal();
    });
  }

  return { toast, confirm };
}
