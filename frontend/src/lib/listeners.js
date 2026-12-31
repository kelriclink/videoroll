// A failing page callback must not break shared socket dispatch or request state.
export function notify(listener, ...args) {
  if (!listener) return;
  try {
    const result = listener(...args);
    if (result?.then) Promise.resolve(result).catch(report);
  } catch (error) {
    report(error);
  }
}

function report(error) {
  if (error?.name !== "AbortError") console.error(error);
}

export function listen(set, entry, signal, onRemove) {
  if (signal?.aborted) return () => {};
  set.add(entry);
  function off() {
    signal?.removeEventListener("abort", off);
    if (set.delete(entry)) onRemove?.();
  }
  signal?.addEventListener("abort", off, { once: true });
  return off;
}
