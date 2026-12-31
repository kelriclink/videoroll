import { renderManagementApi as api } from "../../api.js";
import { Button, DataTable, InlineNotice, Link, Metric, Section, SectionHeader, TechnicalDetails, el } from "../../components/ui.js";
import { renderStageLabel } from "../../lib/executionPresentation.js";
import { actions, caption, date, header, keyedList, text } from "./dom.js";
import { activeStates, ago, duration, executionLabel, fps, renderMetrics, speed, telemetry } from "./telemetry.js";

const progress = value => value == null ? "—" : `${value}%`;
const canCancel = item => activeStates.has(item.state) || item.cancel_supported === true;
const supported = (item, cancel) => cancel ? canCancel(item) && (item.cancel_supported ?? item.control_supported) !== false
  : item.state !== "succeeded" && (item.requeue_supported ?? item.control_supported) !== false;

export function executionPanel({ signal, act, busy }) {
  let selected, records;
  const body = el("tbody"), list = keyedList(body, row);
  const table = DataTable({ className: "rm-executions", children: [header("状态", "节点", "任务", "进度", "性能", "开始", "操作"), body] });
  const empty = caption("读取中…");
  const title = el("span"), info = el("span"), metrics = el("div"), summary = el("div", { className: "rm-metrics" });
  const raw = el("pre"), log = el("pre"), error = el("pre"), ids = caption();
  const failed = InlineNotice({ tone: "danger", title: "本次执行失败", children: "渲染执行没有完成。原始错误保留在技术详情中。" });
  const detail = Section({ hidden: true, className: "vr-stack", children: [
    SectionHeader({ title, description: info, actions: Button({ size: "xs", children: "关闭", onClick: () => { selected = null; detail.hidden = true; } }) }),
    summary, metrics, failed, TechnicalDetails({ children: [ids, error, el("div", { className: "rm-grid" }, el("div", {}, "指标", raw), el("div", {}, "日志尾部", log))] }),
  ] });
  const node = el("div", { className: "vr-stack" }, Section({ className: "vr-stack", children: [
    SectionHeader({ title: "执行记录", description: "调度租约、内部 ID 和原始指标仅在技术详情中显示；Rust 执行的取消或重试请在任务工作流中操作。" }), empty, table,
  ] }), detail);

  function select(item) {
    selected = item.id;
    detail.hidden = false;
    const t = telemetry(item);
    text(title, `执行详情 · 第 ${item.attempt ?? "—"} 次`);
    text(info, `${item.worker_name ?? "未知节点"} · ${executionLabel(item.state)}`);
    summary.replaceChildren(Metric({ label: "进度", value: progress(t.progress), detail: `编码 ${progress(t.render == null ? null : +t.render.toFixed(1))}` }),
      Metric({ label: "FPS", value: fps(t.fps) }), Metric({ label: "实时倍速", value: speed(t.speed) }), Metric({ label: "预计剩余", value: duration(t.eta) }));
    metrics.replaceChildren(...renderMetrics(item.metrics));
    failed.hidden = error.hidden = !item.error_message;
    text(error, item.error_message);
    text(ids, `执行 ID：${item.id} · 内部任务状态：${item.job_status ?? "—"} · 调度租约：${date(item.lease_until)} · 编码路径：${t.pipeline ?? "—"}`);
    text(raw, JSON.stringify(item.metrics, null, 2));
    text(log, item.log_tail || "暂无日志");
  }
  function change(id, cancel) {
    void act(cancel ? "已请求取消执行" : "已请求重新执行", () => {
      const latest = records.find(r => r.id === id);
      if (!latest || !supported(latest, cancel)) throw new Error("执行状态已变化，请刷新后再操作。");
      return cancel ? api.cancelExecution(id, "管理员取消", { signal }) : api.requeueExecution(id, "管理员重新排队", { signal });
    }, cancel ? { title: "取消本次渲染执行", message: "当前执行会被取消；任务本身仍保留，可以之后重新执行。", confirmLabel: "取消执行", tone: "danger" }
      : { title: "重新执行渲染", message: "会把该渲染任务重新加入队列，并创建一次新的执行记录。", confirmLabel: "重新执行", tone: "warning" });
  }
  function row({ id, task_id }) {
    let item;
    const status = el("span", { className: "vr-chip" }), history = caption(), worker = el("span"), device = caption();
    const bar = el("progress", { max: 100, "aria-label": "整体进度" }), label = caption(), performance = caption(), eta = caption(), started = el("td");
    const cancel = Button({ size: "xs", tone: "danger", children: "取消", onClick: () => change(id, true) });
    const retry = Button({ size: "xs", children: "重新执行", onClick: () => change(id, false) });
    const open = () => { select(item); detail.scrollIntoView({ block: "nearest" }); };
    const node = el("tr", { "data-execution": id, onClick: e => { if (!e.target.closest("a,button")) open(); } },
      el("td", {}, status, history), el("td", {}, worker, device),
      el("td", {}, task_id ? Link({ to: `/tasks/${encodeURIComponent(task_id)}`, children: task_id.slice(0, 8), title: task_id }) : "—"),
      el("td", {}, label, bar), el("td", {}, performance, eta), started,
      el("td", {}, actions(Button({ size: "xs", children: "详情", onClick: open }), cancel, retry)));
    function update(next) {
      item = next;
      const t = telemetry(item);
      text(status, executionLabel(item.state));
      status.dataset.state = item.state;
      text(history, item.historical_recovery_status ? `历史 P2 恢复：${item.historical_recovery_status}` : "");
      text(worker, item.worker_name ?? (item.worker_id ? "未知节点" : "等待分配"));
      text(device, t.device ?? "");
      text(label, `${progress(t.progress)} · ${renderStageLabel(t.stage)}`);
      bar.hidden = t.progress == null;
      if (!bar.hidden) bar.value = t.progress;
      text(performance, `${fps(t.fps)} · ${speed(t.speed)}`);
      text(eta, `预计 ${duration(t.eta)}`);
      text(started, ago(item.started_at));
      cancel.hidden = !canCancel(item);
      cancel.disabled = busy() || !supported(item, true);
      retry.disabled = busy() || !supported(item, false);
    }
    return { node, update };
  }
  function update(items) {
    records = items ?? [];
    table.hidden = !records.length;
    empty.hidden = !!records.length;
    text(empty, items ? "暂无渲染执行记录。" : "执行记录尚未就绪。");
    list.sync(records);
    if (selected) {
      const latest = records.find(item => item.id === selected);
      if (latest) select(latest);
      else text(info, "当前快照已不含此记录，展示上次读取的详情。");
    }
  }
  return { node, update };
}
