import { DataTable, InlineNotice, Link, Section, TechnicalDetails, el } from "../../components/ui.js";
import { queueStageLabel, queueStateLabel } from "../../lib/executionPresentation.js";
import { presentTaskError } from "../../lib/taskPresentation.js";
import { waitText } from "../../lib/displayTime.js";
import { caption, date, header, keyedList, text, warning } from "./dom.js";

const stages = new Map(Object.entries({
  waiting_demucs: "等待人声分离", separate: "人声分离", waiting_voxcpm: "等待语音合成",
  loading_model: "加载模型", split_audio: "参考音频切分", tts: "语音合成", waiting_merge_audio: "等待 CPU 对齐",
  merge_audio: "音频对齐", merge_video: "混音封装", render_video: "视频渲染",
}));
const brokers = new Map([["subtitle-control", "字幕控制 / Outbox"], ["publish", "B 站投稿"],
  ["social_publish", "社交平台投稿"], ["celery", "默认队列（应保持为空）"]]);
const timings = [["初始排队", "initial_queue"], ["实测执行", "observed_execution"], ["重试等待", "observed_retry_wait"],
  ["基础设施等待", "observed_infrastructure_wait"], ["P2 渲染排队", "observed_render_queue"], ["暂停", "observed_pause"], ["中断未归因", "interrupted_unattributed"]];

const elapsed = value => Number.isFinite(value) ? waitText(value) : "未知";

function telemetry({ render_progress: r, local_render_ready, estimated_render_seconds }) {
  if (!r) return local_render_ready ? `P2 音频完成 · 独立渲染队列${estimated_render_seconds ? ` · 预计编码 ${elapsed(estimated_render_seconds)}` : ""}` : "";
  if (r.operation === "waiting_hardware_render") return "等待共享硬件渲染槽";
  return [Number.isFinite(r.progress) && `编码 ${r.progress.toFixed(1)}%`, Number.isFinite(r.fps) && `${r.fps.toFixed(1)} FPS`,
    Number.isFinite(r.speed) && `${r.speed.toFixed(2)}x`, r.eta_seconds != null && `预计剩余 ${elapsed(r.eta_seconds)}`].filter(Boolean).join(" · ");
}

function dubbingInfo(task) {
  const p = task.dubbing_progress ?? {};
  return [task.task_status?.toLowerCase() === "published" && "P1 已投稿", p.engine || "配音", stages.get(p.stage) ?? (p.stage || "等待阶段详情"),
    p.stage_progress != null && `阶段 ${p.stage_progress}%`, task.attempt && `尝试 ${task.attempt}/${task.max_attempts ?? "?"}`, p.message,
    p.segments_total != null && `${p.segments_completed ?? 0}/${p.segments_total} 段`].filter(Boolean).join(" · ");
}

const columns = ["优先级", "状态", "阶段", "进度", "阶段耗时（含等待）", "任务", "字幕作业", "渲染作业", "更新时间", "异常"];
export function taskTable(view) {
  const body = el("tbody");
  const node = DataTable({ wrapClassName: "rq-tasks", children: [header(...columns), body] });
  const list = keyedList(body, ({ task_id: id }) => {
    const cells = columns.map(label => el("td", { "data-label": label }));
    const [priority, state, stage, progress, duration, task, subtitle, render, updated, errors] = cells;
    const link = Link({ to: `/tasks/${encodeURIComponent(id)}` });
    const bar = el("progress", { max: 100, "aria-label": "阶段进度" });
    const percent = el("span"), age = el("span"), stats = caption(), timing = caption(), dub = caption();
    progress.append(percent, bar, stats);
    duration.append(age, timing);
    task.append(link, dub);
    let previousErrors, previousRow;
    function update(item) {
      // A regular poll may contain 2,000 identical rows. Skip all DOM reads,
      // timestamp formatting and error reconciliation for unchanged records.
      const row = JSON.stringify([item, view.paused, view.dubbingOnly]);
      if (row === previousRow) return;
      previousRow = row;
      const p = item.priority;
      text(priority, p >= 100 ? "紧急" : p >= 50 ? "高" : p <= -50 ? "后台" : "普通");
      if (priority.title !== `VideoRoll priority=${p}`) priority.title = `VideoRoll priority=${p}`;
      text(state, view.paused && item.state === "queued" ? "全局暂停" : queueStateLabel(item.state));
      text(stage, queueStageLabel(item.stage));
      const known = Number.isFinite(item.progress);
      text(percent, known ? `${item.progress}%` : "—");
      if (bar.hidden === known) bar.hidden = !known;
      if (known && bar.value !== item.progress) bar.value = item.progress;
      text(stats, telemetry(item));
      text(age, elapsed(item.stage_elapsed_seconds));
      const s = item.timing;
      text(timing, s ? timings.map(([label, name]) => `${label} ${elapsed(s[`${name}_seconds`])}`).join(" · ") + (s.partial_history ? "（历史记录不完整）" : "") : "");
      text(link, item.task_title || `任务 ${id.slice(0, 8)}`);
      text(dub, view.dubbingOnly ? dubbingInfo(item) : "");
      for (const [cell, job] of [[subtitle, item.subtitle_job_id], [render, item.render_job_id]]) {
        text(cell, job?.slice(0, 8));
        if (cell.title !== (job ?? "")) cell.title = job ?? "";
      }
      text(updated, date(item.updated_at));
      const { historical_error: history, error_message: current, gpu_admission_wait_ms: wait } = item;
      const reason = !view.paused && item.waiting_reason ? `${item.waiting_reason}${wait != null ? ` · ${elapsed(wait / 1000)}` : ""}` : "";
      const signature = JSON.stringify([history, current, reason]);
      if (signature === previousErrors) return;
      previousErrors = signature;
      const historyOpen = errors.querySelector(".rq-history")?.open;
      const currentOpen = errors.querySelector(".rq-error")?.open;
      errors.replaceChildren();
      if (reason) errors.append(caption(reason));
      if (history && history !== current) errors.append(TechnicalDetails({ className: "rq-history", open: historyOpen, summary: "历史异常", children: el("pre", {}, history) }));
      if (current) errors.append(TechnicalDetails({ className: "rq-error", open: currentOpen, summary: presentTaskError(current)?.title ?? "执行异常", children: el("pre", {}, current) }));
      if (!errors.childNodes.length) errors.append("—");
    }
    return { node: el("tr", { "data-task": id }, cells), update };
  });
  return { node, sync: items => list.sync(items, item => item.task_id), update: item => list.rows.get(item.task_id)?.update(item) };
}

function backlog(data, rust) {
  const rows = data.queues;
  const sum = key => rows.length && rows.every(row => Number.isFinite(row[key])) ? rows.reduce((n, row) => n + row[key], 0) : "未知";
  const ready = sum("ready"), partial = rows.some(q => q.scan_truncated);
  const seconds = rows.filter(row => row.ready !== 0).map(row => row.oldest_wait_seconds);
  const oldest = seconds.length && seconds.every(Number.isFinite) ? Math.max(...seconds) : null;
  const observation = data.worker_observed === true ? "已观测到 Worker" : data.worker_observed === false ? "未观测到 Worker（不代表离线）" : "Worker 观测未知";
  return [el("strong", { title: oldest != null ? `最久等待 ${oldest} 秒` : null, className: oldest >= 600 ? "rq-observation" : "" },
    `待领取 ${ready} · 最久 ${ready === 0 ? "不适用" : elapsed(oldest)} · ${rust ? "有效租约" : "执行中"} ${sum("active")} · 已尝试 ${sum("ready_retry_attempts")} 次${partial ? "（部分扫描）" : ""}`),
    el("span", { className: `vr-chip ${data.worker_observed ? "" : "rq-observation"}` }, observation)];
}

export function brokerPanel() {
  const title = el("h2"), time = caption(), issue = el("div", { hidden: true }), warnings = el("div"), description = caption(), status = caption();
  const table = DataTable({ className: "rq-broker" });
  const summary = el("div", { className: "rq-backlog" });
  const node = Section({ className: "vr-stack", children: [el("div", { className: "vr-between" }, title, time), summary, table, status, issue, warnings, description] });
  let last, lastScheduler;
  function update(data, scheduler, error) {
    warning(issue, error, "队列快照暂不可用");
    text(status, data ? data.queues.length ? "" : "暂无队列指标" : error ? "" : "等待 Broker 快照…");
    if (last === data && scheduler === lastScheduler) return;
    last = data;
    lastScheduler = scheduler;
    const rust = scheduler === "rust-v2";
    text(title, rust ? "PostgreSQL 持久队列健康" : scheduler ? "Celery / Redis 队列健康" : "队列健康");
    text(time, `快照时间：${data ? date(data.observed_at) : "尚未采集"}`);
    summary.replaceChildren(...(data ? backlog(data, rust) : []));
    const extra = rust ? ["外部等待", "延迟", "回执待核对", "预算耗尽"] : [];
    table.firstChild.replaceChildren(header("队列", "Ready", "Reserved", "Active", "Unacked", ...extra, "最老等待", "排队重试次数"),
      el("tbody", {}, data?.queues.map(q => el("tr", {}, [brokers.get(q.name) ?? q.name, q.ready, rust ? "不适用" : q.reserved, q.active,
        q.unacked_applicable === false ? "不适用" : q.unacked, ...(rust ? [q.awaiting_external, q.delayed, q.unknown_receipt, q.exhausted] : [])]
        .map(value => el("td", {}, value ?? "未知")), el("td", { title: q.oldest_wait_seconds != null ? `${q.oldest_wait_seconds} 秒` : null }, q.ready === 0 ? "不适用" : elapsed(q.oldest_wait_seconds)),
        el("td", { title: q.scan_truncated ? `已扫描 ${q.sampled_ready} 条；统计不完整` : "当前 Ready 任务已尝试次数之和" },
          q.ready_retry_attempts ?? "未知", q.scan_truncated && "+")))));
    warnings.replaceChildren(...(data?.warnings ?? []).map(message => InlineNotice({ tone: "warning", children: message })));
    text(description, (rust ? "Ready 是可领取阶段，Active 是有效租约，不代表 Worker 在线。"
      : "Ready 是尚未领取的消息，Reserved 和 Active 来自 Worker 检查，Unacked 可能重叠。")
      + "排队重试次数为 Ready 项已尝试次数之和，不是失败任务数；+ 表示仅统计已扫描部分。");
  }
  return { node, update };
}
