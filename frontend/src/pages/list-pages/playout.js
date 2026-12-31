import { tasksApi } from "../../api.js";
import { validId } from "./rows.js";

// A task may have several final assets. Resolve it once and publish each result
// independently; leaving a page must not strand a permanent “requested” flag.
export function playoutCache(signal, changed) {
  const cache = new Map();
  const active = new Map();
  let visible = new Set();

  async function load(id) {
    const controller = new AbortController();
    active.set(id, controller);
    try {
      const links = await tasksApi.playoutAssets(id, { signal: controller.signal });
      if (!Array.isArray(links) || links.some(link => !validId(link?.asset_id) || (link.task_id && link.task_id !== id))) {
        throw new Error("播控记录格式不正确");
      }
      if (!controller.signal.aborted) cache.set(id, { links: new Map(links.map(link => [link.asset_id, link])) });
    } catch (error) {
      if (!controller.signal.aborted) cache.set(id, { error: error.message });
    } finally {
      if (active.get(id) === controller) {
        active.delete(id);
        changed(id);
        pump();
      }
    }
  }
  function pump() {
    if (signal.aborted) return;
    for (const id of visible) {
      if (active.size >= 4) break;
      if (!cache.has(id) && !active.has(id)) void load(id);
    }
  }
  function show(ids, reset = false) {
    visible = new Set(ids);
    if (reset) cache.clear();
    for (const [id, controller] of active) {
      if (!reset && visible.has(id)) continue;
      active.delete(id);
      controller.abort();
    }
    pump();
  }
  signal.addEventListener("abort", () => show([], true), { once: true });
  return {
    show, get: id => cache.get(id),
    retry(id) {
      cache.delete(id);
      changed(id);
      pump();
    },
  };
}
