import { request } from "../../api.js";
import {
  Button, DataTable, EmptyState, InlineNotice, Input, PaginationControls, Section, Select, TableToolbar, el,
} from "../../components/ui.js";
import { createRequestState } from "../../lib/requestState.js";
import { dateText } from "../../lib/displayTime.js";

export const option = (value, label = value) => el("option", { value }, label);
export const choices = (name, label, values, all) => Select({ name, "aria-label": label,
  children: [all && option("", all), values.map(value => Array.isArray(value) ? option(...value) : option(value))] });
export const filter = (name, placeholder, value = "") => Input({ name, placeholder, value, "aria-label": placeholder });
export const cell = (...children) => el("td", {}, children);
export const dateCell = value => el("td", { className: "vr-caption" }, dateText(value));

export function table(title, headings) {
  const body = el("tbody");
  const wrap = DataTable({ "aria-label": title, children: [
    el("thead", {}, el("tr", {}, headings.map(label => el("th", { scope: "col" }, label)))), body,
  ] });
  return { body, wrap };
}

export async function readRows(path, signal, query) {
  const rows = await request(path, { query, signal });
  if (!Array.isArray(rows)) throw new TypeError("服务未返回列表");
  return rows;
}

// The two endpoints return bare arrays without a total. Keep the last successful
// page number with its rows, including when a newer filter or page fails.
export function pagedList({ path, signal, title, description, headings, filters, fixed, empty, row, clearable = false }) {
  const state = createRequestState(null, { signal });
  const pageSize = 50;
  let page = 0;
  let timer;
  let shown;
  const meta = el("span", { role: "status" });
  const feedback = el("div");
  const pagination = el("div");
  const { body, wrap } = table(title, headings);
  const refresh = Button({ children: "刷新", onClick: () => reload() });
  const clear = clearable && Button({ children: "清空筛选", disabled: true, onClick: () => {
    for (const input of filters) input.value = "";
    reset();
  } });
  const section = Section({ className: "vr-stack", children: [
    TableToolbar({ title, description, meta, actions: clearable && refresh, filters: [filters, clear] }),
    feedback, wrap, pagination,
  ] });

  function reload() {
    clearTimeout(timer);
    const requested = page;
    const query = { limit: pageSize, offset: page * pageSize };
    for (const input of filters) {
      const value = input.value.trim();
      if (value) query[input.name] = value;
    }
    return state.run(async signal => ({ page: requested, rows: await readRows(path, signal, { ...query, ...fixed }) }));
  }
  function reset(debounce = false) {
    page = 0;
    if (clear) clear.disabled = !filters.some(input => input.value);
    if (!debounce) return reload();
    state.cancel();
    clearTimeout(timer);
    pagination.hidden = true;
    timer = setTimeout(reload, 300);
  }
  for (const input of filters) {
    if (input.tagName === "SELECT") input.addEventListener("change", () => reset());
    else {
      input.addEventListener("input", event => { if (!event.isComposing) reset(true); });
      input.addEventListener("compositionend", () => reset(true));
    }
  }
  function turn(delta) {
    page = shown.page + delta;
    void reload();
  }
  state.subscribe(({ loading, data, error }) => {
    refresh.disabled = loading;
    refresh.textContent = loading && data ? "刷新中..." : "刷新";
    const count = data?.rows.length ?? 0;
    meta.textContent = data ? `第 ${data.page + 1} 页，当前 ${count} 条${loading ? "，刷新中..." : "。"}` : "";
    feedback.replaceChildren();
    if (error) feedback.append(InlineNotice({ tone: "warning", children:
      `${title}读取失败：${error.message}${data ? "。仍显示上次成功的查询结果。" : ""}` }));
    else if (!data && loading) feedback.append(EmptyState({ children: "加载中..." }));
    else if (data && !count) feedback.append(EmptyState({ children: empty }));
    feedback.hidden = !feedback.childElementCount;
    wrap.hidden = !count;
    if (data && shown !== data) {
      if (shown?.page !== data.page) wrap.scrollTop = 0;
      shown = data;
      body.replaceChildren(...data.rows.map(row));
    }
    pagination.hidden = !data;
    if (data) pagination.replaceChildren(PaginationControls({ page: data.page, pageSize, currentCount: count,
      disabled: loading, onPrev: () => turn(-1), onNext: () => turn(1) }));
  });
  return { section, reload, reset: () => reset(), dispose: () => clearTimeout(timer) };
}
