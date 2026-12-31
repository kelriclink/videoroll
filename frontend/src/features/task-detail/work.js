import { jobStatusLabel, queueStageLabel } from "../../lib/executionPresentation.js";
import { waitText } from "../../lib/displayTime.js";
import { taskPresentation } from "../../lib/taskPresentation.js";
import { activeStates } from "../../pages/render-tools/telemetry.js";

const states = new Map(Object.entries({ pending: "等待领取", queued: "等待领取", retry: "等待重试", expired: "租约已过期",
  missing: "缺少作业", awaiting: "等待外部结果", running: "运行中" }));
export const stateLabel = state => states.get(state) ?? jobStatusLabel(state);
export const consumers = new Map(Object.entries({
  "download-worker": "下载服务", "subtitle-worker": "字幕服务", "render-worker": "渲染服务",
  dubbing_skip: "配音服务（跳过配音）", youdub: "配音服务（YouDub 推理）", publish_skip: "发布服务（跳过发布）",
  cleanup: "发布服务（保留成片）", bilibili: "发布服务（B 站直发）", auto_publish: "发布服务（自动发布）",
}));

// scheduling describes the latest workflow stage, NOT a subtitle job. It has
// neither a job id nor a sample time. Never assign its wait to an individual job.
export function currentWork({ task, subtitles, render }) {
  const terminal = taskPresentation(task.status).terminal;
  const s = terminal ? null : task.scheduling;
  const execution = !terminal && render.find(row => activeStates.has(row.state));
  const active = terminal ? [] : subtitles.filter(row => ["queued", "running"].includes(row.status));
  const running = active.filter(row => row.status === "running").length, queued = active.length - running;
  const counts = [running && `${running} 个运行中`, queued && `${queued} 个排队中`].filter(Boolean).join(" · ");
  const stage = s?.current_stage;
  const waiting = ["pending", "queued", "retry"].includes(s?.state);
  const conflict = (stage === "subtitle" && ((waiting && running && !queued) || (s.state === "running" && queued && !running)))
    || (stage === "render" && waiting && execution);
  const wait = waiting && Number.isFinite(s.wait_seconds) ? ` · ${waitText(s.wait_seconds)}` : "";
  const phase = stage === "cleanup" ? "清理" : queueStageLabel(stage);
  const diagnosis = s ? `${phase} · ${stateLabel(s.state)}${wait}` : "";
  const blocked = s?.blocking_reason || ["unknown", "expired", "missing", "failed"].includes(s?.state);
  const subtitle = counts || (stage === "subtitle" ? stateLabel(s.state) : "");
  const heading = conflict ? "状态待核对" : blocked ? `${phase} · 需处理` : running && queued ? `字幕 · ${counts}` : waiting || s?.state === "running" ? diagnosis
    : execution ? "正在渲染" : counts ? `字幕 · ${counts}` : "";
  return { terminal, s, execution, active, running, queued, counts, stage, waiting, conflict, diagnosis, blocked, subtitle, heading };
}
