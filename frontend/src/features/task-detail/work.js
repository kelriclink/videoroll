import { jobStatusLabel, queueStageLabel } from "../../lib/executionPresentation.js";
import { waitText } from "../../lib/displayTime.js";
import { taskPresentation } from "../../lib/taskPresentation.js";
import { activeStates } from "../../pages/render-tools/telemetry.js";

const states = new Map(Object.entries({ pending: "等待领取", queued: "等待领取", retry: "等待重试", expired: "租约已过期",
  missing: "缺少作业", awaiting: "等待外部结果", running: "运行中" }));
const unclaimed = new Set(["queued", "pending", "retry"]);
const unfinished = new Set([...unclaimed, "running", "awaiting", "unknown", "expired", "missing", "failed"]);
export const stateLabel = state => states.get(state) ?? jobStatusLabel(state);
export const consumers = new Map(Object.entries({
  "download-worker": "下载服务", "subtitle-worker": "字幕服务", "render-worker": "渲染服务",
  dubbing_skip: "配音服务（跳过配音）", youdub: "配音服务（YouDub 推理）", publish_skip: "发布服务（跳过发布）",
  cleanup: "发布服务（保留成片）", bilibili: "发布服务（B 站直发）", auto_publish: "发布服务（自动发布）",
}));

// scheduling describes the latest workflow stage, NOT a subtitle job. It has
// neither a job id nor a sample time. Never assign its wait to an individual job.
export function currentWork({ task, subtitles, render }) {
  // The API projects scheduling from the latest, running workflow and its
  // same-generation job. PUBLISHED only finishes P1: P2/cleanup may still own
  // that workflow. Other terminal tasks and old P1/subtitle mirrors stay quiet.
  const published = task.status === "PUBLISHED";
  const postPublished = published && !task.stopped_status && ["dubbing", "cleanup"].includes(task.scheduling?.current_stage)
    && unfinished.has(task.scheduling?.state);
  const terminal = taskPresentation(task.status).terminal && !postPublished;
  const s = terminal ? null : task.scheduling;
  // The execution list exposes mode inside render_spec; older snapshots may
  // carry it at the top level. This distinguishes P2, not a job/generation id.
  const execution = !terminal && render.find(row => activeStates.has(row.state)
    && (!published || (s?.current_stage === "dubbing" && (row.render_spec?.mode ?? row.mode) === "dub_burn_in")));
  const active = terminal || published ? [] : subtitles.filter(row => unclaimed.has(row.status) || row.status === "running");
  const running = active.filter(row => row.status === "running").length, queued = active.length - running;
  const counts = [running && `${running} 个运行中`, queued && `${queued} 个排队中`].filter(Boolean).join(" · ");
  const stage = s?.current_stage;
  const waiting = unclaimed.has(s?.state);
  const conflict = (stage === "subtitle" && ((waiting && running > 0 && !queued) || (s.state === "running" && queued > 0 && !running)))
    || (stage === "render" && waiting && !!execution);
  const wait = waiting && Number.isFinite(s.wait_seconds) ? ` · ${waitText(s.wait_seconds)}` : "";
  const phase = stage === "cleanup" ? "清理" : queueStageLabel(stage);
  const diagnosis = s ? `${phase} · ${stateLabel(s.state)}${wait}` : "";
  const blocked = s?.blocking_reason || ["unknown", "expired", "missing", "failed"].includes(s?.state);
  const subtitle = counts || (stage === "subtitle" ? stateLabel(s.state) : "");
  let heading = "";
  if (conflict) heading = "状态待核对";
  else if (blocked) heading = `${phase} · 需处理`;
  else if (running && queued) heading = `字幕 · ${counts}`;
  else if (waiting || ["running", "awaiting"].includes(s?.state)) heading = diagnosis;
  else if (execution) heading = "正在渲染";
  else if (counts) heading = `字幕 · ${counts}`;
  return { terminal, postPublished, s, execution, active, running, queued, counts, stage, waiting, conflict, diagnosis, blocked, subtitle, heading };
}
