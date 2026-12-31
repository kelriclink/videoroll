import { DataTable, el } from "../../components/ui.js";

export const PAGE_SIZE = 25;
export const taskPath = id => `/tasks/${encodeURIComponent(id)}`;
export const dateText = value => Number.isFinite(Date.parse(value)) ? new Date(value).toLocaleString() : "—";
export const validId = id => typeof id === "string" && Boolean(id.trim()) && id !== "." && id !== "..";
export const validTask = task => validId(task?.id) && [task.source_url, task.source_type, task.status, task.display_title]
  .every(value => value == null || typeof value === "string");

// Keep the scroll container and unchanged rows mounted across reads. Only the
// current page owns DOM nodes; cross-page selection and caches live in the page.
export function keyedTable(title, headings, key, createRow) {
  const views = new Map();
  const body = el("tbody");
  const wrap = DataTable({ "aria-label": title, children: [
    el("thead", {}, el("tr", {}, headings.map(label => el("th", { scope: "col" }, label)))), body,
  ] });
  wrap.hidden = true;

  function show(items) {
    const ids = new Set(items.map(key));
    for (const [id, view] of views) {
      if (!ids.has(id)) {
        view.row.remove();
        views.delete(id);
      }
    }
    let before = body.firstElementChild;
    for (const item of items) {
      const id = key(item);
      if (!views.has(id)) views.set(id, createRow(item));
      const view = views.get(id);
      view.update(item);
      if (view.row !== before) body.insertBefore(view.row, before);
      before = view.row.nextElementSibling;
    }
    wrap.hidden = !items.length;
  }
  return { wrap, views, show };
}
