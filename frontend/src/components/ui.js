// DOM only. Children are text/nodes (possibly nested arrays); never parse HTML.
export function el(tag, attrs = {}, ...children) {
  const node = document.createElement(tag);
  for (const [name, value] of Object.entries(attrs)) {
    if (value == null || name === "value") continue;
    if (/^on/i.test(name)) {
      if (typeof value !== "function") throw new TypeError(`${name} 必须是事件处理函数`);
      node.addEventListener(name.slice(2).toLowerCase(), value);
    } else if (name === "className") {
      node.className = value;
    } else if (name.startsWith("aria-") || name.startsWith("data-")) {
      node.setAttribute(name, String(value));
    } else if (typeof value === "boolean") {
      node.toggleAttribute(name, value);
    } else {
      node.setAttribute(name, value);
    }
  }
  for (const child of children.flat(Infinity)) {
    if (child != null && typeof child !== "boolean") node.append(child);
  }
  // A select's value is meaningful only after appending options.
  if (attrs.value != null) node.value = attrs.value;
  return node;
}

/** Scope the stylesheet lifetime to one page, not to a replaceable DOM subtree. */
export function pageStyles(url, { signal }) {
  if (signal.aborted) return;
  const link = el("link", { rel: "stylesheet", href: url });
  document.head.append(link);
  signal.addEventListener("abort", () => link.remove(), { once: true });
}

export function Button({ tone = "secondary", size = "sm", className = "", children, ...attrs }) {
  return el("button", { type: "button", ...attrs, className: `vr-button ${className}`, "data-tone": tone, "data-size": size }, children);
}

export function Link({ to, children, className = "vr-link", ...attrs }) {
  return el("a", { ...attrs, href: `#${to}`, className }, children);
}

export function ButtonLink({ to, href, tone = "secondary", size = "sm", className = "", children, ...attrs }) {
  return el("a", { ...attrs, href: to ? `#${to}` : href, className: `vr-button ${className}`, "data-tone": tone, "data-size": size }, children);
}

export function PageHeader({ title, description, actions }) {
  return el("header", { className: "vr-page-header" },
    el("div", {}, el("h1", {}, title), description && el("p", { className: "vr-muted" }, description)),
    actions && el("div", { className: "vr-actions" }, actions));
}

export function Section({ children, className = "", ...attrs } = {}) {
  return el("section", { ...attrs, className: `vr-section ${className}` }, children);
}

export function SectionHeader({ title, description, actions }) {
  return el("div", { className: "vr-between" },
    el("div", {}, el("h2", {}, title), description && el("p", { className: "vr-caption" }, description)),
    actions && el("div", { className: "vr-actions" }, actions));
}

export function InlineNotice({ title, tone = "info", children, className = "" }) {
  return el("div", { className: `vr-notice ${className}`, "data-tone": tone, role: tone === "danger" ? "alert" : "status" },
    title && el("strong", {}, title), children);
}

export function TechnicalDetails({ summary = "技术详情", children, className = "", ...attrs }) {
  return el("details", { ...attrs, className: `vr-details ${className}` }, el("summary", {}, summary), el("div", {}, children));
}

export function Metric({ label, value, detail, tone = "neutral" }) {
  return el("div", { className: "vr-metric", "data-tone": tone },
    el("div", { className: "vr-caption" }, label), el("strong", {}, value),
    detail && el("div", { className: "vr-caption" }, detail));
}

export function Input({ className = "", ...attrs } = {}) {
  return el("input", { ...attrs, className: `vr-input ${className}` });
}

export function Select({ className = "", children, ...attrs }) {
  return el("select", { ...attrs, className: `vr-input ${className}` }, children);
}

export function Textarea({ className = "", ...attrs } = {}) {
  return el("textarea", { ...attrs, className: `vr-input ${className}` });
}

export function Field({ label, hint, children }) {
  return el("label", { className: "vr-field" }, label, children, hint && el("span", { className: "vr-caption" }, hint));
}

export function SettingsSaveBar({ dirty, busy, onSave, onDiscard, extraActions,
  saveLabel = "保存配置", cleanLabel = "配置已与后端同步", dirtyLabel = "有未保存的配置修改" }) {
  return el("div", { className: "vr-save-bar vr-between" },
    el("span", { "data-tone": dirty ? "warning" : "success", role: "status" }, dirty ? dirtyLabel : cleanLabel),
    el("div", { className: "vr-actions" }, extraActions,
      onDiscard && Button({ disabled: busy || !dirty, onClick: onDiscard, children: "放弃修改" }),
      Button({ tone: "primary", disabled: busy || !dirty, onClick: onSave, children: busy ? "保存中..." : saveLabel })));
}

export function TableToolbar({ title, description, filters, actions, meta }) {
  return el("div", { className: "vr-toolbar vr-stack" },
    (title || description || actions || meta) && SectionHeader({ title, description: [description, meta && el("span", {}, meta)], actions }),
    filters && el("div", { className: "vr-actions" }, filters));
}

export function DataTable({ children, className = "", wrapClassName = "", ...attrs }) {
  return el("div", { className: `vr-table-wrap ${wrapClassName}` }, el("table", { ...attrs, className: `vr-table ${className}` }, children));
}

export function EmptyState({ children }) {
  return el("div", { className: "vr-empty" }, children);
}

export function PaginationControls({ page, pageSize, totalItems, currentCount, hasNext, onPrev, onNext, disabled = false }) {
  const start = currentCount ? page * pageSize + 1 : 0;
  const end = currentCount ? page * pageSize + currentCount : 0;
  const known = Number.isFinite(totalItems);
  const canNext = hasNext ?? (known ? end < totalItems : currentCount >= pageSize);
  return el("div", { className: "vr-between vr-caption" },
    el("span", {}, `显示 ${start}-${end}${known ? ` / ${totalItems}` : ""}`),
    el("div", { className: "vr-actions" },
      Button({ size: "xs", disabled: disabled || page === 0, onClick: onPrev, children: "上一页" }),
      `第 ${page + 1} 页`,
      Button({ size: "xs", disabled: disabled || !canNext, onClick: onNext, children: "下一页" })));
}

export const menuItemClass = "vr-menu-item";

export function MoreMenu({ children, label = "更多操作", trigger = "…" }) {
  const menu = el("div", { className: "vr-menu", popover: "auto" }, children);
  const toggle = Button({ size: "xs", title: label, "aria-label": label, children: trigger });
  toggle.popoverTargetElement = menu;
  menu.addEventListener("toggle", () => {
    if (!menu.matches(":popover-open")) return;
    const rect = toggle.getBoundingClientRect();
    menu.style.left = `${Math.max(4, rect.right - menu.offsetWidth)}px`;
    menu.style.top = `${rect.bottom + menu.offsetHeight < innerHeight ? rect.bottom : Math.max(4, rect.top - menu.offsetHeight)}px`;
  });
  menu.addEventListener("click", event => {
    if (event.target.closest("button,a")) menu.hidePopover();
  });
  return el("div", { className: "vr-menu-wrap" }, toggle, menu);
}

// Return a native dialog so callers can append it, showModal(), and listen for close.
export function Modal({ title, children, actions, className = "" }) {
  return el("dialog", { className: `vr-modal ${className}`, "aria-label": title },
    el("h2", {}, title), el("div", { className: "vr-modal-body" }, children),
    actions && el("div", { className: "vr-actions" }, actions));
}
