import { el, InlineNotice } from "../../components/ui.js";

export const caption = (...children) => el("div", { className: "vr-caption" }, children);
export const actions = (...children) => el("div", { className: "vr-actions" }, children);
export const header = (...labels) => el("thead", {}, el("tr", {}, labels.map(label => el("th", { scope: "col" }, label))));
export const date = value => Number.isFinite(Date.parse(value)) ? new Date(value).toLocaleString() : "—";
export function text(node, value) {
  const next = String(value ?? "—");
  if (node.textContent !== next) node.textContent = next;
}

export function warning(node, error, title) {
  node.hidden = !error;
  if (error) node.replaceChildren(InlineNotice({ tone: "warning", title, children: error.message ?? error }));
  else if (node.firstChild) node.replaceChildren();
}

// Reconcile only structural changes. A row retains its inputs, details and handlers
// even when server ordering changes. Move peers around the focused row on older UAs.
export function keyedList(parent, create) {
  const rows = new Map();
  function sync(items, key = item => item.id) {
    const ids = new Set(items.map(key));
    for (const [id, row] of rows) {
      if (ids.has(id)) continue;
      row.node.remove();
      rows.delete(id);
    }
    let anchor = parent.firstChild;
    for (const item of items) {
      const id = key(item);
      if (!ids.delete(id)) continue;
      if (!rows.has(id)) rows.set(id, create(item));
      const row = rows.get(id);
      row.update(item);
      const node = row.node;
      if (node !== anchor) {
        if (node.parentNode && parent.moveBefore) parent.moveBefore(node, anchor);
        else if (node.contains(document.activeElement)) {
          while (anchor !== node) {
            const next = anchor.nextSibling;
            parent.append(anchor);
            anchor = next;
          }
        } else parent.insertBefore(node, anchor);
      }
      anchor = node.nextSibling;
    }
  }
  return { rows, sync };
}
