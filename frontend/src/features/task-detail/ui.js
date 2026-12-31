import { Button, ButtonLink, Field, InlineNotice, Section, SectionHeader, Select, TechnicalDetails, el } from "../../components/ui.js";
import { tasksApi } from "../../api.js";
import { presentTaskError } from "../../lib/taskPresentation.js";

export const stack = (...items) => el("div", { className: "vr-stack" }, items);
export const grid = (...items) => el("div", { className: "td-grid" }, items);
export const actions = (...items) => el("div", { className: "vr-actions" }, items);
export const caption = (...items) => el("div", { className: "vr-caption" }, items);
export const card = (...items) => el("div", { className: "td-card vr-stack" }, items);
export const section = (title, items, actions, description) => Section({ className: "vr-stack", children: [SectionHeader({ title, actions, description }), items] });
export const field = (label, children, hint) => Field({ label, children, hint });
export const option = (value, text = value) => el("option", { value }, text);
export const select = (items, attrs) => Select({ ...attrs, children: items.map(item => Array.isArray(item) ? option(...item) : option(item)) });
export const check = (label, node) => el("label", { className: "vr-actions" }, node, label);
export const button = (children, onClick, attrs) => Button({ children, onClick, ...attrs });
export const pretty = value => JSON.stringify(value, null, 2);
export const details = (value, summary) => TechnicalDetails({ summary, children: el("pre", {}, typeof value === "string" ? value : pretty(value)) });
export const date = value => value && Number.isFinite(Date.parse(value)) ? new Date(value).toLocaleString() : "—";
export const pct = value => Number.isFinite(value) ? `${Math.max(0, Math.min(100, Math.round(value)))}%` : "—";
export const progress = (label, value) => actions(label, Number.isFinite(value) && el("progress", { max: 100, value, "aria-label": label }), pct(value));
export const download = (id, asset, children = "下载") => asset && ButtonLink({ href: tasksApi.assetDownloadUrl(id, asset.id), children, size: "xs" });
export const blocked = (c, node, condition) => {
  node.dataset.blocked = String(Boolean(condition));
  node.disabled = !c.ready() || c.data.busy || Boolean(condition);
};
export function action(c, label, fn, { tone, disabled, ...attrs } = {}) {
  const node = button(label, fn, { tone, "data-write": true, ...attrs });
  blocked(c, node, disabled);
  return node;
}
export function failure(message, code) {
  if (!message) return null;
  const info = presentTaskError(message, code);
  return InlineNotice({ tone: "warning", title: info?.title ?? "任务需要处理", children: [info?.detail, caption(info?.actionHint), details(message)] });
}
export function external(href, text) {
  if (!href) return null;
  try {
    const url = new URL(href);
    if (["http:", "https:"].includes(url.protocol)) return el("a", { href: url.href, className: "vr-link", target: "_blank", rel: "noopener noreferrer" }, text);
  } catch { /* Show untrusted URLs as text only. */ }
  return String(href);
}
// Keyed rows preserve expanded diagnostics and focus while unrelated jobs advance.
export function rows(container, draw, empty) {
  const entries = new Map();
  return (items, dependency) => {
    const current = new Set(items.map(item => item.id));
    for (const [id, entry] of entries) if (!current.has(id)) { entry.node.remove(); entries.delete(id); }
    if (!items.length) { container.replaceChildren(caption(empty)); return; }
    if (!entries.size) container.replaceChildren();
    items.forEach((item, index) => {
      const signature = JSON.stringify([item, dependency]);
      let entry = entries.get(item.id);
      if (!entry || entry.signature !== signature) {
        const node = draw(item);
        if (entry) {
          const open = [...entry.node.querySelectorAll("details")].map(detail => detail.open);
          node.querySelectorAll("details").forEach((detail, i) => { detail.open = !!open[i]; });
          entry.node.replaceWith(node);
        }
        entry = { signature, node };
        entries.set(item.id, entry);
      }
      if (container.children[index] !== entry.node) container.insertBefore(entry.node, container.children[index] ?? null);
    });
  };
}
