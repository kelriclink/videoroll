import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { Link } from "react-router-dom";
import { fetchJson } from "../../../lib/http";
import { orchestratorUrl } from "../../../lib/urls";
import { tasksApi } from "../../../api/tasks";
import { createYouDubOperationKey } from "../../../lib/dubbingOperationKey";
import type { Asset, DubbingJob, SubtitleJob, Task } from "../../../lib/types";
import { InlineNotice, TechnicalDetails } from "../../../components/ui";
import { presentTaskError } from "../../../lib/taskPresentation";

type NativeControl = {
  engine?: string; installed: boolean; enabled: boolean; accepting_jobs: boolean;
  active_jobs: number; busy: boolean; message: string; model?: string; service_state?: string;
};
type EngineStatus = { native: NativeControl; worker: { state: string; available: boolean } };
const ACTIVE = new Set(["queued", "preparing", "synthesizing", "aligning",
                        "mixing", "pause_requested", "cancel_requested"]);
const LABELS: Record<string, string> = {
  queued: "排队中", preparing: "正在准备 / 分离原声",
  synthesizing: "正在生成配音", aligning: "正在对齐声音",
  mixing: "正在混音 / 合成视频", succeeded: "已完成",
  failed: "失败（可断点恢复）", canceled: "已取消", paused: "已暂停",
  pause_requested: "正在暂停", cancel_requested: "正在取消",
  preview_ready: "旧版试听记录（只读）", needs_review: "旧版待审核记录（只读）",
};
const STAGE_LABELS: Record<string, string> = {
  download: "读取视频", separate: "Demucs 分离声音", asr: "检查字幕",
  asr_fix: "校正原文", translate: "加载中文翻译",
  split_audio: "参考声音切分", tts: "TTS 语音合成",
  merge_audio: "原生音频对齐 / 混音", merge_video: "MP4 视频合成",
};

export function TaskDetailDubbing({
  taskId, task, assets, subtitleJobs, refreshAssets,
}: {
  taskId: string; task: Task | null; assets: Asset[] | null;
  subtitleJobs: SubtitleJob[] | null; refreshAssets: () => Promise<unknown>;
}) {
  const [jobs, setJobs] = useState<DubbingJob[]>([]);
  const [status, setStatus] = useState<EngineStatus | null>(null);
  const [subtitleId, setSubtitleId] = useState("");
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [notice, setNotice] = useState<string | null>(null);
  const [historyExpanded, setHistoryExpanded] = useState(false);
  const [statusError, setStatusError] = useState<string | null>(null);
  const jobsRequest = useRef<string | null>(null);
  const statusRequest = useRef(false);
  const currentTask = useRef(taskId);
  currentTask.current = taskId;

  const subtitles = useMemo(
    () => (subtitleJobs ?? []).filter((job) => job.status === "succeeded"),
    [subtitleJobs],
  );
  const rawVideos = useMemo(
    () => (assets ?? []).filter((asset) => asset.kind === "video_raw"),
    [assets],
  );
  const selectedSubtitle = subtitles.find((job) => job.id === subtitleId)?.id ??
    subtitles[0]?.id ?? "";
  const latest = jobs[0];
  const active = jobs.some((job) => ACTIVE.has(job.status));
  const ready = statusError === null && status !== null && ["youdub:voxcpm2", "youdub:moss-tts"].includes(status.native.engine ?? "") && status.native.accepting_jobs && status.worker.available === true;
  const canSubmit = Boolean(ready && selectedSubtitle && rawVideos.length === 1 &&
    !active && !busy && task?.status !== "CANCELED");

  const refresh = useCallback(async () => {
    const pending: Promise<unknown>[] = [];
    if (jobsRequest.current !== taskId) {
      jobsRequest.current = taskId;
      pending.push(tasksApi.dubbingJobs(taskId).then(found => {
        if (currentTask.current === taskId) setJobs([...found].sort((a, b) => b.created_at.localeCompare(a.created_at)));
      }).catch(reason => { if (currentTask.current === taskId) setError(String(reason)); }).finally(() => {
        if (jobsRequest.current === taskId) jobsRequest.current = null;
      }));
    }
    if (!statusRequest.current) {
      statusRequest.current = true;
      pending.push(fetchJson<EngineStatus>(orchestratorUrl("/settings/dubbing")).then(engine => {
        if (!["youdub:voxcpm2", "youdub:moss-tts"].includes(engine.native.engine ?? "")) {
          setStatus(null);
          setStatusError("当前后端不是 YouDub，已禁用新配音操作。");
        } else {
          setStatus(engine);
          setStatusError(null);
        }
      }).catch(reason => setStatusError(String(reason))).finally(() => { statusRequest.current = false; }));
    }
    await Promise.all(pending);
  }, [taskId]);

  useEffect(() => {
    void refresh();
    const timer = window.setInterval(() => void refresh(), 5000);
    return () => window.clearInterval(timer);
  }, [refresh]);

  async function start() {
    if (!canSubmit) return;
    setBusy(true); setError(null); setNotice(null);
    try {
      const job = await tasksApi.startDubbing(taskId, {
        subtitle_job_id: selectedSubtitle,
        subtitle_video_key: rawVideos[0].storage_key,
        operation_key: createYouDubOperationKey(),
        model_path: status?.native.engine ?? "youdub:voxcpm2",
        voice: "reference",
        preview_only: false,
      });
      setNotice(`配音任务已提交：${job.job_id.slice(0, 8)}，会自动执行完整视频。`);
      await refresh();
    } catch (reason) {
      setError(String(reason));
    } finally { setBusy(false); }
  }

  async function retry(job: DubbingJob) {
    setBusy(true); setError(null); setNotice(null);
    try {
      await tasksApi.retryDubbing(taskId, job.id);
      setNotice("已提交配音重试，原有成品保留。");
      await refresh();
    } catch (reason) { setError(String(reason)); }
    finally { setBusy(false); }
  }

  async function control(job: DubbingJob, action: "pause" | "cancel") {
    setBusy(true); setError(null);
    try {
      await tasksApi.controlDubbing(taskId, job.id, action);
      setNotice(action === "pause" ? "已请求安全暂停。" : "已请求取消。");
      await refresh();
    } catch (reason) { setError(String(reason)); }
    finally { setBusy(false); }
  }

  const drawJob = (job: DubbingJob) => {
    const native = job.output.engine === "youdub" || ["youdub:voxcpm2", "youdub:moss-tts"].includes(job.request.model_path ?? "");
    const modelLabel = job.request.model_path === "youdub:moss-tts" ? "MOSS 8B" : "VoxCPM2";
    const label = native ? `YouDub · ${modelLabel}` : "历史配音记录（只读）";
    const audio = (assets ?? []).find((asset) => asset.storage_key === job.output.audio_key);
    const video = (assets ?? []).find((asset) => asset.storage_key === job.output.video_key);
    return <div key={job.id} className="rounded border p-3 space-y-2">
      <div className="flex items-center justify-between gap-2">
        <strong>{label} · {LABELS[job.status] ?? job.status}</strong>
        <span className="font-mono text-xs text-slate-500">{job.id.slice(0, 8)}</span>
      </div>
      <div className="h-2 overflow-hidden rounded bg-slate-200">
        <div className="h-full rounded bg-sky-700" style={{ width: `${Math.min(100, Math.max(0, job.progress))}%` }}/>
      </div>
      {job.output.quality_review && <p className={job.output.quality_review.status === "passed" ? "text-xs text-emerald-700" : "text-xs text-amber-700"}>{job.output.quality_review.status === "passed" ? "字幕内容初筛通过" : `质量待复核，已阻止自动 P2 投稿（${job.output.quality_review.issue_count ?? job.output.quality_review.reason ?? "参考校验未通过"}）`}</p>}
      <p className="text-xs text-slate-600">进度 {job.progress}%{job.output.duration ? ` · 视频 ${job.output.duration.toFixed(2)} 秒` : ""}{job.output.attempt ? ` · 尝试 ${job.output.attempt}/${job.output.max_attempts ?? "?"}` : ""}{job.status !== "queued" && job.output.segments_total != null ? ` · 语音片段 ${job.output.segments_completed ?? 0}/${job.output.segments_total}` : ""}</p>
      {native && job.output.youdub?.stages?.length ? <div className="flex flex-wrap gap-2 text-xs">
        {job.output.youdub.stages.map((stage) => <span key={stage.name}
          className="rounded border px-2 py-1">
          {STAGE_LABELS[stage.name] ?? stage.name}：{stage.status === "succeeded" ? "完成" : stage.status === "running" ? "执行中" : stage.status === "failed" ? "失败" : "等待"}
          {stage.status === "running" && typeof stage.progress === "number" ? ` ${stage.progress}%` : ""}
        </span>)}
      </div> : null}
      {job.error_message ? (
        <InlineNotice title={presentTaskError(job.error_message)?.title ?? "配音执行失败"} tone="danger">
          {presentTaskError(job.error_message)?.detail ?? "配音任务没有完成。"}
          <TechnicalDetails className="mt-2"><div className="break-all font-mono">{job.error_message}</div></TechnicalDetails>
        </InlineNotice>
      ) : null}
      <div className="flex flex-wrap gap-2">
        {video ? <a className="rounded border px-3 py-2 text-sm" href={tasksApi.assetDownloadUrl(taskId, video.id)}>下载配音 MP4</a> : null}
        {audio ? <a className="rounded border px-3 py-2 text-sm" href={tasksApi.assetDownloadUrl(taskId, audio.id)}>下载中文 WAV</a> : null}
        {native && (job.status === "failed" || job.status === "paused" || job.output.quality_review?.status === "needs_review") && !busy ?
          <button className="rounded border px-3 py-2 text-sm" onClick={() => void retry(job)}>{job.output.quality_review?.status === "needs_review" ? "按字幕参考重新配音" : "断点继续"}</button> : null}
        {native && ACTIVE.has(job.status) && !["pause_requested","cancel_requested"].includes(job.status) && !busy ? <>
          <button className="rounded border px-3 py-2 text-sm" onClick={() => void control(job, "pause")}>暂停</button>
          <button className="rounded border border-rose-600 px-3 py-2 text-sm text-rose-700" onClick={() => void control(job, "cancel")}>取消</button>
        </> : null}
      </div>
    </div>;
  };

  return <section className="space-y-4 rounded border border-slate-200 bg-white p-4 text-slate-900 dark:border-slate-800 dark:bg-slate-950 dark:text-slate-100">
    <div className="flex items-center justify-between gap-3">
      <div>
        <h3 className="font-semibold text-lg">YouDub · {status?.native.model ?? "VoxCPM2"} 中文配音</h3>
        <p className="text-sm text-slate-600">使用 P1 中文译稿、Demucs 人声分离、当前选定 TTS 模型与全局对齐。</p>
      </div>
      <Link to="/settings/dubbing" className="text-sm text-sky-700 underline">引擎管理</Link>
    </div>
    <p className="text-sm">模型：{!status ? "未知" : status.native.installed ? (status.native.model ?? "VoxCPM2") : "尚未安装"} ·
      控制：{!status ? "未知" : status.native.enabled ? "已启用" : "未启用"} ·
      配音 Worker：{!status ? "未知" : status.worker.available ? "运行中" : "不可用"}</p>
    <div className="grid gap-3 md:grid-cols-2">
      <label className="text-sm">中文稿
        <select value={selectedSubtitle} onChange={(event) => setSubtitleId(event.target.value)}
          disabled={busy || active} className="mt-1 w-full rounded border p-2">
          {subtitles.map((item) => <option key={item.id} value={item.id}>{item.id.slice(0, 8)} · 已完成</option>)}
        </select>
      </label>
      <div className="text-sm">原视频
        <div className="mt-1 rounded border p-2 text-slate-600">
          {rawVideos.length === 1 ? rawVideos[0].storage_key.split("/").pop() :
            rawVideos.length === 0 ? "未找到原视频（不能用已烧录字幕的 P1）" : "发现多个原视频，请检查素材"}
        </div>
      </div>
    </div>
    <button type="button" disabled={!canSubmit} onClick={() => void start()}
      className="rounded bg-sky-800 px-4 py-2 text-sm text-white disabled:opacity-50">
      {busy ? "正在提交…" : "开始完整视频配音"}
    </button>
    <button type="button" onClick={() => { void refresh(); void refreshAssets(); }}
      disabled={busy} className="ml-2 rounded border px-4 py-2 text-sm">刷新状态</button>
    {statusError ? <p role="alert" className="text-sm text-amber-700">引擎状态暂不可用，作业进度继续独立刷新。{statusError}</p> : !ready && <p className="text-sm text-amber-700">{status ? "配音服务暂未就绪或正在推理；当前作业不受影响。" : "正在获取 YouDub 状态…"}</p>}
    {error ? (
      <InlineNotice title="配音操作失败" tone="danger">
        <TechnicalDetails className="mt-2"><div className="break-all font-mono">{error}</div></TechnicalDetails>
      </InlineNotice>
    ) : null}
    {notice && <p className="text-sm text-emerald-700">{notice}</p>}
    {latest && <div className="space-y-2">
      <h4 className="font-semibold">当前配音任务</h4>
      {drawJob(latest)}
    </div>}
    {jobs.length > 1 && <div>
      <button type="button" className="rounded border px-3 py-2 text-sm"
        onClick={() => setHistoryExpanded((value) => !value)}>
        {historyExpanded ? "收起历史记录" : `查看历史配音（${jobs.length - 1}）`}
      </button>
      {historyExpanded && <div className="mt-3 space-y-3">{jobs.slice(1).map(drawJob)}</div>}
    </div>}
  </section>;
}
