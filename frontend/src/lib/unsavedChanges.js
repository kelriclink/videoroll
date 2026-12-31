/**
 * Pass router.beforeLeave for SPA links, browser history and programmatic
 * navigation. Native beforeunload covers full document navigation and reload.
 */
export function createUnsavedChangesGuard({
  beforeLeave, signal, enabled = false,
  title = "有未保存的配置",
  message = "离开当前页面会丢失尚未保存的修改。",
  confirm = (dialog) => window.confirm(`${dialog.title}\n${dialog.message}`),
} = {}) {
  const lifetime = new AbortController();
  let dirty = false;
  let pending;
  let unregister;

  function onBeforeUnload(event) {
    event.preventDefault();
    event.returnValue = "";
  }

  function check() {
    if (!dirty) return true;
    if (!pending) {
      pending = Promise.resolve(confirm({
        title, message, confirmLabel: "放弃并离开", cancelLabel: "继续编辑",
        tone: "warning", signal: lifetime.signal,
      })).then((ok) => !lifetime.signal.aborted && Boolean(ok))
        .finally(() => { pending = undefined; });
    }
    return pending;
  }

  function setEnabled(value) {
    if (lifetime.signal.aborted || dirty === Boolean(value)) return;
    dirty = Boolean(value);
    if (dirty) window.addEventListener("beforeunload", onBeforeUnload);
    else window.removeEventListener("beforeunload", onBeforeUnload);
  }

  function dispose() {
    if (lifetime.signal.aborted) return;
    setEnabled(false);
    lifetime.abort();
    unregister?.();
    signal?.removeEventListener("abort", dispose);
  }

  if (signal?.aborted) dispose();
  else {
    unregister = beforeLeave?.(check);
    signal?.addEventListener("abort", dispose, { once: true });
    setEnabled(enabled);
  }
  return { check, setEnabled, dispose };
}
