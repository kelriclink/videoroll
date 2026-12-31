import { request } from "../api.js";
import { Button, ButtonLink, DataTable, Link, Metric, PageHeader, Section, SectionHeader, Select, TechnicalDetails, Textarea, el, pageStyles } from "../components/ui.js";
import { createRequestState, loadSlices } from "../lib/requestState.js";
import { createUnsavedChangesGuard } from "../lib/unsavedChanges.js";
import { beforeLeave } from "../router.js";
import { actions, caption, date, header, keyedList, text, warning } from "./render-tools/dom.js";

const numbers = new Intl.NumberFormat();
const tokens = n => Number.isFinite(n) ? numbers.format(n) : "—";
const cost = n => Number.isFinite(n) ? `$${n.toFixed(4)}` : "未配置价格";
const isObject = value => value !== null && typeof value === "object" && !Array.isArray(value);
const base = "/operations";

function alertCard(id, change) {
  const severity = el("span", { className: "vr-chip" }), source = caption(), title = el("strong"), message = el("p"), last = caption();
  const diagnostic = el("div"), details = TechnicalDetails({ summary: "诊断详情", children: diagnostic });
  const link = Link({ to: "/tasks", children: "查看关联任务" });
  const ack = Button({ size: "xs", children: "确认", onClick: () => change(id, "ack") });
  const resolve = Button({ size: "xs", tone: "primary", children: "解决", onClick: () => change(id, "resolve") });
  const node = el("article", { className: "ops-alert vr-between" }, el("div", { className: "vr-stack" }, actions(severity, source), title, message, details, link, last), actions(ack, resolve));
  function update(item) {
    text(severity, item.severity);
    severity.dataset.severity = item.severity;
    text(source, `${item.source} · ×${item.occurrence_count}`);
    text(title, item.title);
    text(message, item.message || "—");
    text(last, `最后出现：${date(item.last_seen_at)}`);
    const { reason, pipeline, task_id } = item.details ?? {};
    details.hidden = !reason && !pipeline;
    text(diagnostic, [reason && `原因：${reason}`, pipeline && `执行路径：${pipeline}`].filter(Boolean).join("\n"));
    link.hidden = !task_id;
    if (task_id) link.href = `#/tasks/${encodeURIComponent(task_id)}`;
    ack.hidden = item.status !== "open";
  }
  return { node, update, disable(value) { ack.disabled = resolve.disabled = value; } };
}

function reveal(panel) {
  panel.open = true;
  panel.querySelector("summary").focus({ preventScroll: true });
  panel.scrollIntoView({ block: "center" });
}

function usagePanel(showPricing) {
  const counts = el("div", { className: "ops-metrics" }), body = el("tbody"), codes = actions(), period = caption();
  const details = TechnicalDetails({ summary: "HTTP / 传输状态", hidden: true, children: codes });
  const node = Section({ className: "vr-stack", children: [SectionHeader({ title: "AI 模型用量", actions: period }),
    DataTable({ children: [header("模型服务 / 模型", "请求", "失败", "输入 Token", "输出 Token", "成本"), body] }), details] });
  function update(data, hours) {
    const range = data ? `近 ${data.hours ?? hours} 小时` : "";
    const unpriced = data && (!Number.isFinite(data.estimated_cost_usd) || (data.requests > 0 && data.priced_requests === 0));
    const values = [{ label: `${range} AI 请求`, value: data?.requests ?? "—" },
      { label: `${range}失败 / 请求`, value: data ? `${data.failures ?? "—"} / ${data.requests ?? "—"}` : "—", tone: data?.failures > 0 ? "danger" : "neutral",
        detail: data?.by_status?.length ? Button({ size: "xs", children: "查看 HTTP 状态", onClick: () => reveal(details) }) : null },
      { label: "输入 Token", value: tokens(data?.input_tokens) }, { label: "输出 Token", value: tokens(data?.output_tokens) },
      { label: "估算成本", value: !data ? "—" : unpriced ? "未配置价格" : cost(data.estimated_cost_usd),
        detail: unpriced && Button({ size: "xs", children: "配置模型价格", onClick: showPricing }) }];
    counts.replaceChildren(...values.map(item => Section({ children: Metric(item) })));
    text(period, data ? `最近 ${data.hours ?? hours} 小时 · 已计价 ${data.priced_requests ?? "—"} 次` : "");
    const rows = data?.by_model ?? [];
    body.replaceChildren(...rows.map(m => el("tr", {}, el("td", {}, el("strong", {}, m.model || "—"), caption(m.provider)),
      [m.requests, m.failures, tokens(m.input_tokens), tokens(m.output_tokens), cost(m.estimated_cost_usd)].map(v => el("td", {}, v)))));
    if (!rows.length) body.append(el("tr", {}, el("td", { colspan: 6 }, data ? "暂无新版本采集的 AI 请求。" : "用量尚未就绪。")));
    details.hidden = !data?.by_status?.length;
    codes.replaceChildren(...(data?.by_status ?? []).map(s => el("span", { className: "vr-chip" }, `${s.status_code ?? "传输失败"}：${s.count}`)));
  }
  return { counts, node, update };
}

export default function OperationsPage({ root, signal, feedback }) {
  pageStyles(new URL("./OperationsPage.css", import.meta.url), { signal });
  root.classList.add("ops");
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm });
  const reads = createRequestState(null, { signal });
  let serverPricing, dirty = false, busy = null;
  const hours = Select({ "aria-label": "用量统计范围", value: 24, onChange: reload, children: [[1, "1 小时"], [24, "24 小时"], [168, "7 天"], [720, "30 天"]]
    .map(([value, label]) => el("option", { value }, `最近 ${label}`)) });
  const scan = Button({ children: "立即扫描", onClick: () => write("scan", "/alerts/scan", "已请求扫描告警") });
  const refresh = Button({ children: "刷新", onClick: reload });
  const issue = el("div", { hidden: true }), usage = usagePanel(() => reveal(pricing));
  const stale = caption();
  let lastHours;
  const count = caption(), empty = caption("当前告警尚未就绪。"), alerts = el("div", { className: "vr-stack" });
  const list = keyedList(alerts, item => alertCard(item.id, change));
  const editor = Textarea({ "aria-label": "模型价格 JSON", rows: 9, disabled: true, spellcheck: "false", onInput: updateDirty,
    placeholder: '{"gpt-4o-mini":{"input_per_million_usd":0.15,"output_per_million_usd":0.60}}' });
  const save = Button({ children: "保存价格", tone: "primary", size: "xs", disabled: true, onClick: savePricing });
  const discard = Button({ children: "放弃修改", size: "xs", disabled: true, onClick: () => { editor.value = serverPricing; controls(); } });
  const history = el("div"), resolved = Section({ className: "vr-stack", hidden: true, children: [SectionHeader({ title: "最近已解决告警" }), history] });
  const pricing = TechnicalDetails({ summary: "高级：模型价格配置", children: el("div", { className: "vr-stack" },
    el("div", { className: "vr-between" }, caption("单位为 USD / 1M tokens。键可以写 model 或 provider:model；只影响成本估算，不影响模型调用。"), actions(discard, save)), editor) });
  root.append(PageHeader({ title: "运维", description: "处理系统告警并查看 AI 用量。工作流、HTTP 状态和原始运行数据集中在高级诊断中。",
    actions: [ButtonLink({ to: "/workflow", children: "工作流诊断" }), hours, scan, refresh] }), issue, stale, usage.counts,
  Section({ className: "vr-stack", children: [SectionHeader({ title: "当前告警", actions: count,
    description: "仅列当前未解决的告警，不随上方用量时间窗变化。单次请求失败不一定触发告警。后台每 60 秒自动扫描。" }), empty, alerts] }), usage.node, pricing, resolved);

  function updateDirty() {
    dirty = serverPricing != null && editor.value !== serverPricing;
    guard.setEnabled(dirty);
    editor.disabled = serverPricing == null || busy === "pricing";
    discard.disabled = save.disabled = !!busy || !dirty;
  }
  function controls() {
    updateDirty();
    scan.disabled = !!busy;
    text(scan, busy === "scan" ? "扫描中…" : "立即扫描");
    text(save, busy === "pricing" ? "保存中…" : "保存价格");
    for (const row of list.rows.values()) row.disable(!!busy);
  }
  async function reload() {
    const range = Number(hours.value);
    const result = await reads.run(signal => loadSlices(() => request(`${base}/ai-usage`, { query: { hours: range, recent_limit: 25 }, signal }), {
      active: () => request(`${base}/alerts`, { query: { status: "active", limit: 1000 }, signal }),
      resolved: () => request(`${base}/alerts`, { query: { status: "resolved", limit: 20 }, signal }),
      pricing: () => request(`${base}/ai-usage/pricing`, { signal }),
    }));
    if (!result || signal.aborted) return;
    const { core, optional } = result.data;
    const errors = [];
    stale.hidden = true;
    if (core.ok && core.value) {
      lastHours = core.value.hours ?? range;
      usage.update(core.value, range);
    } else {
      errors.push(`AI 用量：${core.error?.message ?? "无效快照"}`);
      stale.hidden = !lastHours;
      if (lastHours) text(stale, `下方用量为上次成功快照 · 近 ${lastHours} 小时`);
    }
    if (optional.active.ok && Array.isArray(optional.active.value)) {
      const items = optional.active.value.filter(a => a.status !== "resolved");
      list.sync(items);
      text(count, `${items.length} 条未解决`);
      text(empty, "当前没有未解决告警。");
      empty.hidden = items.length > 0;
    } else errors.push(`当前告警：${optional.active.error?.message ?? "无效列表"}`);
    if (optional.resolved.ok && Array.isArray(optional.resolved.value)) {
      const items = optional.resolved.value.slice(0, 20);
      resolved.hidden = !items.length;
      history.replaceChildren(...items.map(a => el("div", { className: "vr-between" }, a.title, caption(date(a.last_seen_at)))));
    } else errors.push(`历史告警：${optional.resolved.error?.message ?? "无效列表"}`);
    if (optional.pricing.ok && isObject(optional.pricing.value?.models)) {
      serverPricing = JSON.stringify(optional.pricing.value.models, null, 2);
      if (!dirty && editor.value !== serverPricing) editor.value = serverPricing;
    } else errors.push(`模型价格：${optional.pricing.error?.message ?? "无效配置"}`);
    warning(issue, errors.join("；"), "运维数据未能完整刷新，已保留上次成功的数据");
    controls();
  }
  function change(id, verb) {
    void write(id, `/alerts/${encodeURIComponent(id)}/${verb}`, verb === "ack" ? "已确认告警" : "已解决告警");
  }
  async function write(key, path, title, json) {
    if (busy || signal.aborted) return;
    busy = key;
    controls();
    try {
      await request(base + path, { method: json ? "PUT" : "POST", json, signal });
      if (signal.aborted) return;
      if (json) { serverPricing = editor.value; dirty = false; }
      feedback.toast({ kind: "success", title });
      await reload();
    } catch (error) {
      if (!signal.aborted) feedback.toast({ kind: "error", title: "运维操作未完成", message: error.message });
    } finally { busy = null; if (!signal.aborted) controls(); }
  }
  function savePricing() {
    try {
      const models = JSON.parse(editor.value);
      if (!isObject(models) || !Object.entries(models).every(([name, value]) => name.trim() && isObject(value) &&
        [value.input_per_million_usd, value.output_per_million_usd].every(n => Number.isFinite(n) && n >= 0))) {
        throw new Error("请填写模型名及非负的 input_per_million_usd 和 output_per_million_usd。清空所有价格请填写 {}。");
      }
      void write("pricing", "/ai-usage/pricing", "价格已保存", { models });
    } catch (error) { feedback.toast({ kind: "error", title: "价格配置格式错误", message: error.message }); }
  }
  usage.update();
  void reload();
  const timer = setInterval(() => { if (!reads.state.loading && !busy) void reload(); }, 30_000);
  return () => clearInterval(timer);
}
