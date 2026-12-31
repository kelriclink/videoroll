import { listen, notify } from "./listeners.js";

export function toRequestError(error) {
  if (!(error instanceof Error)) return { message: String(error) };
  return { message: error.message, status: typeof error.status === "number" ? error.status : undefined };
}

/**
 * Subscribe to {loading, error, data}. run(signal => load({ signal })) settles
 * with a state snapshot, or undefined if superseded or cancelled. A failed
 * refresh leaves the last good data visible. Pass the page signal for cleanup.
 */
export function createRequestState(initialData = null, { signal } = {}) {
  const listeners = new Set();
  let state = { loading: false, error: null, data: initialData };
  let active;

  function update(next) {
    state = next;
    for (const { listener } of listeners) {
      if (state !== next) break;
      notify(listener, next);
    }
    return next;
  }

  function subscribe(listener) {
    if (signal?.aborted) return () => {};
    const off = listen(listeners, { listener });
    notify(listener, state);
    return off;
  }

  function cancel() {
    if (!active) return;
    active.abort();
    active = undefined;
    update({ ...state, loading: false });
  }

  signal?.addEventListener("abort", () => {
    listeners.clear();
    cancel();
  }, { once: true });

  async function run(loader) {
    if (signal?.aborted) return;
    active?.abort();
    const operation = new AbortController();
    active = operation;
    update({ ...state, loading: true, error: null });
    if (operation.signal.aborted) return;
    let next;
    try {
      const data = await loader(operation.signal);
      next = { data, loading: false, error: null };
    } catch (error) {
      next = { ...state, loading: false, error: toRequestError(error) };
    }
    // Even a loader that cannot be aborted must not overwrite a newer response.
    if (active !== operation) return;
    active = undefined;
    return update(next);
  }

  return { get state() { return state; }, subscribe, run, cancel };
}

async function settle(loader) {
  try {
    return { ok: true, value: await loader() };
  } catch (error) {
    return { ok: false, error: toRequestError(error) };
  }
}

/** Keep each failure local to its slice; callers apply only successful results. */
export async function loadSlices(coreLoader, optionalLoaders = {}) {
  const entries = Object.entries(optionalLoaders);
  const [core, ...results] = await Promise.all([
    settle(coreLoader), ...entries.map(([, loader]) => settle(loader)),
  ]);
  const optional = Object.fromEntries(entries.map(([key], i) => [key, results[i]]));
  const failures = Object.entries(optional).filter(([, result]) => !result.ok);
  return {
    core, optional,
    errors: {
      core: core.ok ? null : core.error,
      optional: Object.fromEntries(failures.map(([key, result]) => [key, result.error])),
    },
  };
}

export function createDirtyFieldState(value, serverVersion = null) {
  return { value, serverValue: value, serverVersion, dirty: false, conflict: null };
}

export function editDirtyField(state, value) {
  return { ...state, value, dirty: true, conflict: null };
}

/** Never replace a local edit on a refresh or a realtime invalidation. */
export function applyServerValue(state, serverValue, serverVersion = null) {
  if (!state.dirty) return createDirtyFieldState(serverValue, serverVersion);
  const changed = serverVersion !== null && state.serverVersion !== null && serverVersion !== state.serverVersion;
  return {
    ...state, serverValue, serverVersion: serverVersion ?? state.serverVersion,
    conflict: changed ? { serverValue, serverVersion } : state.conflict,
  };
}

export function markDirtyFieldSaved(state, serverValue, serverVersion = state.serverVersion) {
  return createDirtyFieldState(serverValue, serverVersion);
}

export function markDirtyFieldConflict(state, serverValue, serverVersion = state.serverVersion) {
  return { ...state, serverValue, serverVersion, conflict: { serverValue, serverVersion } };
}

export function reloadDirtyField(state) {
  return createDirtyFieldState(state.serverValue, state.serverVersion);
}
