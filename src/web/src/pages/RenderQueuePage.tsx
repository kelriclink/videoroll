import { Link } from "react-router-dom";
import { useCallback, useEffect, useRef, useState } from "react";
import { fetchJson } from "../lib/http";
import { RealtimeEvent, useRealtimeSubscription } from "../lib/realtime";
import { ORCHESTRATOR_URL } from "../lib/urls";
import { Button, InlineNotice, Metric, PageHeader, TechnicalDetails } from "../components/ui";
import { queueStageLabel, queueStateLabel } from "../lib/executionPresentation";
import { presentTaskError } from "../lib/taskPresentation";

type TaskQueueItem = {
  task_id: string;
  task_title?: string | null;
  task_status?: string;
  attempt?: number;
  max_attempts?: number;
  dubbing_progress?: { engine?: string; stage?: string; phase?: string; progress?: number; segments_completed?: number | null; segments_total?: number | null; stage_progress?: number | null; message?: string | null } | null;
  state: string;
  stage: string;
  priority: number;
  subtitle_job_id?: string | null;
  render_job_id?: string | null;
  progress: number;
  stage_elapsed_seconds: number;
  local_render_ready?: boolean;
  estimated_render_seconds?: number | null;
  render_progress?: { operation?: string; progress?: number; fps?: number; speed?: number; eta_seconds?: number | null; observed_at?: string } | null;
  timing?: { initial_queue_seconds?: number; observed_execution_seconds?: number | null; observed_retry_wait_seconds?: number | null; observed_infrastructure_wait_seconds?: number | null; observed_pause_seconds?: number | null; observed_render_queue_seconds?: number | null; interrupted_unattributed_seconds?: number | null; partial_history?: boolean };
  error_message?: string | null;
  historical_error?: string | null;
  waiting_reason?: string | null;
  gpu_admission_wait_ms?: number | null;
  created_at: string;
  updated_at: string;
};

function dubbingStageLabel(stage?: string): string {
  const labels: Record<string, string> = {
    waiting_demucs: "等待人声分离", separate: "人声分离", waiting_voxcpm: "等待语音合成",
    loading_model: "加载模型", split_audio: "参考音频切分", tts: "语音合成",
    waiting_merge_audio: "等待 CPU 对齐", merge_audio: "音频对齐",
    merge_video: "混音封装", render_video: "视频渲染",
  };
  return stage ? labels[stage] ?? stage : "等待阶段详情";
}

type TaskQueue = {
  settings: {
    scheduler: "hatchet" | "rust-v2";
    paused?: boolean;
    pause_info?: { source?: string; stage?: string; count?: number; window_seconds?: number; triggered_at?: number };
    dubbing_slots?: number;
    dubbing_cpu_extra?: number;
    subtitle_worker_slots: number;
    download_concurrency: number;
    active_downloads: number;
    pending_downloads: number;
  };
  running_count: number;
  queued_count: number;
  tasks: TaskQueueItem[];
  dubbing_tasks?: TaskQueueItem[];
};

type BrokerQueueMetrics = {
  name: string;
  ready: number;
  reserved: number | null;
  active: number | null;
  unacked: number;
  unacked_applicable?: boolean;
  awaiting_external?: number;
  delayed?: number;
  unknown_receipt?: number;
  exhausted?: number;
  oldest_wait_seconds: number | null;
  ready_retry_attempts: number;
  sampled_ready: number;
  scan_truncated: boolean;
};

type BrokerQueueSnapshot = {
  observed_at: string;
  worker_observed: boolean;
  queues: BrokerQueueMetrics[];
  warnings: string[];
};

const BROKER_QUEUE_LABELS: Record<string, string> = {
  "subtitle-control": "字幕控制 / Outbox",
  publish: "B 站投稿",
  social_publish: "社交平台投稿",
  celery: "默认队列（应保持为空）",
};

function renderTelemetryLabel(t: TaskQueueItem): string {
  const r=t.render_progress;
  if (!r && t.local_render_ready) return "P2 音频完成 · 独立渲染队列" + (t.estimated_render_seconds ? " · 预计编码 " + elapsedLabel(t.estimated_render_seconds) : "");
  if (!r) return "";
  if (r.operation === "waiting_hardware_render") return "等待共享硬件渲染槽";
  return [r.progress!=null?`编码 ${r.progress.toFixed(1)}%`:"",r.fps!=null?`${r.fps.toFixed(1)} FPS`:"",r.speed!=null?`${r.speed.toFixed(2)}x`:"",r.eta_seconds!=null?`预计剩余 ${elapsedLabel(r.eta_seconds)}`:""].filter(Boolean).join(" · ");
}
function timingLabel(t: TaskQueueItem): string {
  const s=t.timing;
  if (!s) return "";
  const f=(v:number|null|undefined)=>v==null?"未知":elapsedLabel(v);
  return `初始排队 ${f(s.initial_queue_seconds)} · 实测执行 ${f(s.observed_execution_seconds)} · 重试等待 ${f(s.observed_retry_wait_seconds)} · 基础设施等待 ${f(s.observed_infrastructure_wait_seconds)} · P2 渲染排队 ${f(s.observed_render_queue_seconds)} · 暂停 ${f(s.observed_pause_seconds)} · 中断未归因 ${f(s.interrupted_unattributed_seconds)}${s.partial_history?"（历史记录不完整）":""}`;
}
function brokerAgeLabel(seconds: number | null): string {
  if (seconds === null) return "未知";
  if (seconds < 60) return `${seconds} 秒`;
  return elapsedLabel(seconds);
}

function elapsedLabel(seconds: number): string {
  const minutes = Math.floor(Math.max(0, seconds) / 60);
  if (minutes < 60) return `${minutes} 分钟`;
  return `${Math.floor(minutes / 60)} 小时 ${minutes % 60} 分`;
}

function priorityLabel(priority: number): string {
  if (priority >= 100) return "紧急";
  if (priority >= 50) return "高";
  if (priority <= -50) return "后台";
  return "普通";
}

function queueErrorTitle(error?: string | null): string {
  return presentTaskError(error)?.title ?? "执行异常";
}

export default function RenderQueuePage() {
  const [queue, setQueue] = useState<TaskQueue | null>(null);
  const [dubbingOnly, setDubbingOnly] = useState(false);
  const dubbingTasks = queue?.dubbing_tasks ?? queue?.tasks.filter(t => ["dubbing", "waiting_dubbing"].includes(t.stage)) ?? [];
  const visibleTasks = dubbingOnly ? dubbingTasks : (queue?.tasks ?? []);
  const currentTasksRef = useRef<HTMLDivElement>(null);
  function toggleDubbing() {
    setDubbingOnly(v => !v);
    currentTasksRef.current?.scrollIntoView({ behavior: "smooth", block: "start" });
  }
  const [broker, setBroker] = useState<BrokerQueueSnapshot | null>(null);
  const [brokerError, setBrokerError] = useState<string | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [downloadConcurrency, setDownloadConcurrency] = useState<number>(2);
  const [saving, setSaving] = useState(false);
  const [pauseSaving, setPauseSaving] = useState(false);
  const [pauseError, setPauseError] = useState<string | null>(null);
  const paused = queue?.settings.paused === true;
  const [saveMessage, setSaveMessage] = useState<string | null>(null);
  const queueRef = useRef<TaskQueue | null>(null);
  const downloadInputDirtyRef = useRef(false);
  const refreshTimerRef = useRef<number | undefined>();
  const latestQueueRequest = useRef(0);
  const latestBrokerRequest = useRef(0);

  const refreshBroker = useCallback(async () => {
    const request = ++latestBrokerRequest.current;
    try {
      const snapshot = await fetchJson<BrokerQueueSnapshot>(`${ORCHESTRATOR_URL}/subtitle/task_queue/broker`);
      if (request !== latestBrokerRequest.current) return;
      setBroker(snapshot);
      setBrokerError(null);
    } catch (cause: unknown) {
      if (request === latestBrokerRequest.current) setBrokerError(cause instanceof Error ? cause.message : String(cause));
    }
  }, []);

  const refresh = useCallback(async () => {
    const request = ++latestQueueRequest.current;
    setError(null);
    try {
      const q = await fetchJson<TaskQueue>(`${ORCHESTRATOR_URL}/subtitle/task_queue?limit=2000`);
      if (request !== latestQueueRequest.current) return;
      queueRef.current = q;
      setQueue(q);
      // Realtime queue updates must not overwrite a value while it is edited.
      if (!downloadInputDirtyRef.current) setDownloadConcurrency(q.settings.download_concurrency);
    } catch (e: unknown) {
      if (request === latestQueueRequest.current) setError(e instanceof Error ? e.message : String(e));
    }
  }, []);

  const togglePause = useCallback(async () => {
    if (!queueRef.current || pauseSaving) return;
    setPauseSaving(true);
    setPauseError(null);
    try {
      await fetchJson(`${ORCHESTRATOR_URL}/subtitle/task_queue/pause`, {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ paused: !queueRef.current.settings.paused }),
      });
      await refresh();
    } catch (e: unknown) {
      setPauseError(e instanceof Error ? e.message : String(e));
    } finally {
      setPauseSaving(false);
    }
  }, [pauseSaving, refresh]);

  const saveDownloadConcurrency = useCallback(async () => {
    const value = Math.trunc(downloadConcurrency);
    if (!Number.isFinite(value) || value < 1 || value > 16) {
      setSaveMessage("同时下载数应为 1～16");
      return;
    }
    setSaving(true);
    setSaveMessage(null);
    try {
      await fetchJson(`${ORCHESTRATOR_URL}/subtitle/task_queue/settings`, {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ max_concurrent: value }),
      });
      downloadInputDirtyRef.current = false;
      setSaveMessage("设置已保存，新下载任务自动按此并发数调度");
      await refresh();
    } catch (e: unknown) {
      setSaveMessage(e instanceof Error ? e.message : String(e));
    } finally {
      setSaving(false);
    }
  }, [downloadConcurrency, refresh]);

  useEffect(() => {
    void refresh();
    void refreshBroker();
    const timer = window.setInterval(() => { void refresh(); }, 5000);
    return () => window.clearInterval(timer);
  }, [refresh, refreshBroker]);

  const scheduleRefresh = useCallback(() => {
    if (refreshTimerRef.current) return;
    refreshTimerRef.current = window.setTimeout(() => {
      refreshTimerRef.current = undefined;
      void refresh();
    }, 250);
  }, [refresh]);

  const handleJobEvent = useCallback((event: RealtimeEvent) => {
    const data = event.data;
    const jobId = String(data.id ?? event.entity_id ?? "");
    const taskId = String(data.task_id ?? "");
    const status = String(data.status ?? "");
    const current = queueRef.current;
    const index = current?.tasks.findIndex((item) => {
      if (item.task_id !== taskId) return false;
      return event.name.startsWith("subtitle_job.") ? item.subtitle_job_id === jobId : item.render_job_id === jobId;
    }) ?? -1;
    if (!current || index < 0 || !["queued", "running"].includes(status)) {
      scheduleRefresh();
      return;
    }

    const item = current.tasks[index];
    const nextState = status === "running" ? "running" : "queued";
    const nextItem: TaskQueueItem = {
      ...item,
      state: nextState,
      stage: status === "running" ? (event.name.startsWith("subtitle_job.") ? "subtitle" : "render") : item.stage,
      progress: Number(data.progress ?? item.progress),
      error_message: nextState === "running" ? null : item.error_message,
      historical_error: typeof data.error_message === "string" ? data.error_message : item.historical_error,
      waiting_reason: nextState === "running" && item.gpu_admission_wait_ms == null ? null : item.waiting_reason,
      updated_at: String(data.updated_at ?? item.updated_at),
    };
    const tasks = [...current.tasks];
    tasks[index] = nextItem;
    const nextQueue = {
      ...current,
      running_count: tasks.filter((row) => row.state === "running").length,
      queued_count: tasks.filter((row) => row.state === "queued").length,
      tasks,
    };
    queueRef.current = nextQueue;
    setQueue(nextQueue);
  }, [scheduleRefresh]);

  const handleRealtimeEvent = useCallback((event: RealtimeEvent) => {
    if (event.name === "queue.broker.snapshot") {
      ++latestBrokerRequest.current;
      setBroker(event.data as unknown as BrokerQueueSnapshot);
      setBrokerError(null);
      scheduleRefresh();
      return;
    }
    if (event.name.startsWith("subtitle_job.") || event.name.startsWith("render_job.")) {
      handleJobEvent(event);
      return;
    }
    if (event.name === "task.updated" || event.name === "task.deleted" || event.name === "task_queue.changed") {
      scheduleRefresh();
    }
  }, [handleJobEvent, scheduleRefresh]);

  useRealtimeSubscription(["queue"], handleRealtimeEvent, () => {
    scheduleRefresh();
    void refreshBroker();
  });

  useEffect(() => () => {
    if (refreshTimerRef.current) window.clearTimeout(refreshTimerRef.current);
    refreshTimerRef.current = undefined;
  }, []);

  return (
    <div className="space-y-4">
      <PageHeader
        title="处理队列"
        description="查看正在执行和等待处理的业务阶段。底层调度器、作业 ID 与原始错误放在技术详情中。"
        actions={<div className="flex flex-wrap gap-2">
          <Button tone="primary" disabled={!queue || pauseSaving} onClick={() => { void togglePause(); }}>
            {pauseSaving ? "正在保存…" : paused ? "恢复全部任务" : "暂停全部任务"}
          </Button>
          <Button onClick={() => { void refresh(); void refreshBroker(); }}>刷新</Button>
        </div>}
      />
      {pauseError ? <InlineNotice title="暂停状态未能更新" tone="danger">{pauseError}</InlineNotice> : null}
      {paused ? <InlineNotice title={queue?.settings.pause_info?.source === "repeated_error" ? "重复错误触发自动暂停" : queue?.running_count ? "正在安全暂停处理队列" : "处理队列已暂停"} tone="info">
        {queue?.settings.pause_info?.source === "repeated_error" ? <p>阶段 {queue.settings.pause_info.stage} 在 {queue.settings.pause_info.window_seconds} 秒内有 {queue.settings.pause_info.count} 个不同任务报告相同错误。请检查任务错误后手动恢复。</p> : null}
        不再领取新任务。可恢复任务保留原工作流及断点，已开始的外部投稿或远程执行安全结算后停止。点击“恢复全部任务”继续。
      </InlineNotice> : null}

      {error ? (
        <InlineNotice title="处理队列未能刷新" tone="danger">
          已保留最后一次成功读取的状态。
          <TechnicalDetails className="mt-2">
            <pre className="whitespace-pre-wrap break-words font-mono">{error}</pre>
          </TechnicalDetails>
        </InlineNotice>
      ) : null}

      <div className="vr-section">
        <div className="grid grid-cols-2 gap-5 lg:grid-cols-4">
          <Metric label="正在处理" value={queue?.running_count ?? 0} tone="info" />
          <Metric label="等待处理" value={queue?.queued_count ?? 0} />
          <Metric label="正在下载" value={(queue?.settings.active_downloads ?? 0) + " / " + (queue?.settings.download_concurrency ?? downloadConcurrency)} />
          <Metric label="等待下载" value={queue?.settings.pending_downloads ?? 0} />
          <button type="button" aria-pressed={dubbingOnly} onClick={toggleDubbing} className={`rounded-lg border p-3 text-left transition-colors ${dubbingOnly ? "border-sky-600 bg-sky-50 dark:bg-sky-950" : "hover:border-sky-500"}`}>
            <Metric label="中文配音（点击查看）" value={queue ? dubbingTasks.length : "—"} />
            <span className="text-xs text-slate-500">配音运行 {dubbingTasks.filter(t => t.state === "running" && !t.local_render_ready).length} / {(queue?.settings.dubbing_slots ?? 1) + (queue?.settings.dubbing_cpu_extra ?? 0)} · GPU 准入 {queue?.settings.dubbing_slots ?? 1} · CPU 额外 {queue?.settings.dubbing_cpu_extra ?? 0} · 等待配音 {dubbingTasks.filter(t => t.state === "queued" && !t.local_render_ready).length} · P2 渲染 {dubbingTasks.filter(t=>t.local_render_ready).length}</span>
          </button>
        </div>
        <div className="mt-5 flex flex-wrap items-end gap-3 border-t border-slate-200 pt-4 text-sm dark:border-slate-800">
          <label className="flex flex-col gap-1">
            <span className="text-xs text-slate-500">同时下载任务上限</span>
            <input className="vr-input w-24" type="number" min={1} max={16} step={1}
              value={downloadConcurrency} onChange={(event) => {
                downloadInputDirtyRef.current = true;
                setDownloadConcurrency(Number(event.target.value));
              }} />
          </label>
          <Button tone="primary"
            disabled={saving || !queue || downloadConcurrency === queue.settings.download_concurrency}
            onClick={() => void saveDownloadConcurrency()}>{saving ? "保存中…" : "保存"}</Button>
          {saveMessage ? <div role="status" className="text-xs text-slate-600">{saveMessage}</div> : null}
        </div>
        <TechnicalDetails className="mt-4" summary="调度器信息">
          <div>调度器：{queue?.settings.scheduler ?? "—"}</div>
          <div className="mt-1">字幕 Worker 槽位：{queue?.settings.subtitle_worker_slots ?? "—"}</div>
          <div className="mt-2 text-slate-500">任务优先级只在创建或恢复工作流时映射到调度器；已提交执行不会伪装成可实时重排。</div>
        </TechnicalDetails>
      </div>

      <div className="vr-section space-y-3">
        <div className="flex flex-wrap items-baseline justify-between gap-2">
          <div className="font-semibold">{queue?.settings.scheduler === "rust-v2" ? "PostgreSQL 持久队列健康" : "Celery / Redis 队列健康"}</div>
          <div className="text-xs text-slate-500">快照时间：{broker ? new Date(broker.observed_at).toLocaleString() : "尚未采集"}</div>
        </div>
        <div className="overflow-x-auto">
          <table className="min-w-[760px] w-full text-left text-sm">
            <thead className="text-xs text-slate-500"><tr>
              <th className="py-2 pr-3">队列</th><th className="py-2 pr-3">Ready</th>
              <th className="py-2 pr-3">Reserved</th><th className="py-2 pr-3">Active</th>
              <th className="py-2 pr-3">Unacked</th>
              {queue?.settings.scheduler === "rust-v2" && <><th className="py-2 pr-3">外部等待</th><th className="py-2 pr-3">延迟</th><th className="py-2 pr-3">回执待核对</th><th className="py-2 pr-3">预算耗尽</th></>}
              <th className="py-2 pr-3">最老等待</th>
              <th className="py-2 pr-3">排队重试次数</th>
            </tr></thead>
            <tbody>{broker?.queues.map((item) => (
              <tr key={item.name} className="border-t border-slate-200 dark:border-slate-800">
                <td className="py-2 pr-3">{BROKER_QUEUE_LABELS[item.name] ?? item.name}</td>
                <td className="py-2 pr-3 font-mono">{item.ready}</td>
                <td className="py-2 pr-3 font-mono">{item.reserved ?? "—"}</td>
                <td className="py-2 pr-3 font-mono">{item.active ?? "—"}</td>
                <td className="py-2 pr-3 font-mono">{item.unacked_applicable === false ? "—" : item.unacked}</td>
                {queue?.settings.scheduler === "rust-v2" && <><td className="py-2 pr-3 font-mono">{item.awaiting_external ?? "—"}</td><td className="py-2 pr-3 font-mono">{item.delayed ?? "—"}</td><td className="py-2 pr-3 font-mono">{item.unknown_receipt ?? "—"}</td><td className="py-2 pr-3 font-mono">{item.exhausted ?? "—"}</td></>}
                <td className="py-2 pr-3">{brokerAgeLabel(item.oldest_wait_seconds)}</td>
                <td className="py-2 pr-3 font-mono" title={item.scan_truncated ? `已扫描 ${item.sampled_ready} 条；统计不完整` : "当前 Ready 任务已尝试次数之和"}>
                  {item.ready_retry_attempts}{item.scan_truncated ? "+" : ""}
                </td>
              </tr>
            ))}</tbody>
          </table>
          {!broker ? <p className="mt-2 text-sm text-slate-500">等待 Broker 快照…</p> : null}
        </div>
        {brokerError ? <InlineNotice tone="warning" title="队列快照暂不可用">{brokerError}</InlineNotice> : null}
        {broker?.warnings.map((warning) => <p key={warning} className="text-xs text-amber-700 dark:text-amber-300">{warning}</p>)}
        <p className="text-xs text-slate-500">{queue?.settings.scheduler === "rust-v2" ? "Ready 是可领取阶段，Active 是有效租约；外部等待、延迟、未知回执与预算耗尽分别统计。不适用的指标显示为 —。" : "Ready 是尚未领取的消息，Reserved 和 Active 来自 Worker 检查，Unacked 可能重叠。未知不会显示为零。"}</p>
      </div>

      <div ref={currentTasksRef} className="scroll-mt-4 rounded border bg-white p-4">
        <div className="flex items-center justify-between gap-3"><div className="text-sm font-semibold text-slate-950 dark:text-white">{dubbingOnly ? "当前配音任务" : "当前任务"}</div>{dubbingOnly && <Button onClick={() => setDubbingOnly(false)}>查看全部</Button>}</div>
        <div className="mt-1 text-xs text-slate-600">仅显示正在处理或等待处理的业务阶段，并按任务去重。</div>
        {!queue ? <div className="mt-2 text-sm text-slate-500">加载中…</div> : null}
        {queue && visibleTasks.length === 0 ? <div className="mt-2 text-sm text-slate-500">{dubbingOnly ? "暂无正在处理或等待的配音任务" : "暂无"}</div> : null}
        {queue && visibleTasks.length > 0 ? (
          <>
            <div className="mt-3 grid gap-3 md:hidden">
              {visibleTasks.map((t) => (
                <div key={t.task_id} className="min-w-0 space-y-2 rounded-lg border border-slate-200 p-3 text-sm">
                  <div className="flex flex-wrap items-center justify-between gap-2">
                    <span className="text-xs font-medium">{priorityLabel(t.priority)}</span>
                    <span className="text-xs">{paused && t.state === "queued" ? "全局暂停" : queueStateLabel(t.state)}</span>
                  </div>
                  <div className="flex items-center justify-between gap-2">
                    <span>{queueStageLabel(t.stage)}</span><span className="font-mono">{t.progress}%</span>
                  </div>
                  <div className="h-2 overflow-hidden rounded bg-slate-100">
                    <div className="h-full rounded bg-sky-600" style={{ width: `${Math.max(0, Math.min(t.progress, 100))}%` }} />
                  </div>
                  <Link to={`/tasks/${t.task_id}`} className="inline-block break-words text-xs text-sky-700 underline">{t.task_title || `任务 ${t.task_id.slice(0, 8)}`}</Link>
                  {dubbingOnly && <div className="text-xs text-slate-500">{t.task_status?.toLowerCase() === "published" ? "P1 已投稿 · " : ""}{t.dubbing_progress?.engine || "配音"} · {dubbingStageLabel(t.dubbing_progress?.stage)}{t.dubbing_progress?.stage_progress != null ? ` · 阶段 ${t.dubbing_progress.stage_progress}%` : ""}{t.attempt ? ` · 尝试 ${t.attempt}/${t.max_attempts ?? "?"}` : ""}{t.dubbing_progress?.message ? ` · ${t.dubbing_progress.message}` : ""}{t.dubbing_progress?.segments_total != null ? ` · ${t.dubbing_progress.segments_completed ?? 0}/${t.dubbing_progress.segments_total} 段` : ""}</div>}
                  {t.render_progress && <div className="text-xs text-slate-500">{renderTelemetryLabel(t)}</div>}
                  <div className="text-xs text-slate-500">本阶段累计（含排队）：{elapsedLabel(t.stage_elapsed_seconds)}</div>
                  {t.timing && <div className="text-xs text-slate-500">{timingLabel(t)}</div>}
                  <div className="break-words text-xs text-slate-500">字幕 {t.subtitle_job_id?.slice(0, 8) ?? "-"} · 渲染 {t.render_job_id?.slice(0, 8) ?? "-"}</div>
                  <div className="text-xs text-slate-500">更新 {new Date(t.updated_at).toLocaleString()}</div>
                  {!paused && t.waiting_reason && <div className="text-xs text-slate-500">{t.waiting_reason}{t.gpu_admission_wait_ms != null ? ` · ${elapsedLabel(Math.floor(t.gpu_admission_wait_ms/1000))}` : ""}</div>}
                  {t.historical_error && t.historical_error !== t.error_message && <TechnicalDetails summary="历史异常"><div className="break-words font-mono">{t.historical_error}</div></TechnicalDetails>}
                  {t.error_message ? (
                    <div>
                      <div className="text-xs font-medium text-rose-700 dark:text-rose-300">{queueErrorTitle(t.error_message)}</div>
                      <TechnicalDetails className="mt-1"><div className="break-words font-mono">{t.error_message}</div></TechnicalDetails>
                    </div>
                  ) : null}
                </div>
              ))}
            </div>
            <div className="mt-2 hidden overflow-x-auto md:block">
            <table className="min-w-[920px] text-left text-sm">
              <thead className="text-xs text-slate-500">
                <tr>
                  <th className="py-2 pr-3">优先级</th>
                  <th className="py-2 pr-3">状态</th>
                  <th className="py-2 pr-3">阶段</th>
                  <th className="py-2 pr-3">进度</th>
                  <th className="py-2 pr-3">阶段耗时（含等待）</th>
                  <th className="py-2 pr-3">任务</th>
                  <th className="py-2 pr-3">字幕作业</th>
                  <th className="py-2 pr-3">渲染作业</th>
                  <th className="py-2 pr-3">更新时间</th>
                  <th className="py-2 pr-3">异常</th>
                </tr>
              </thead>
              <tbody>
                {visibleTasks.map((t) => (
                  <tr key={t.task_id} className="border-t">
                    <td className="py-2 pr-3 text-xs" title={`VideoRoll priority=${t.priority}`}>{priorityLabel(t.priority)}</td>
                    <td className="py-2 pr-3 text-xs">{paused && t.state === "queued" ? "全局暂停" : queueStateLabel(t.state)}</td>
                    <td className="py-2 pr-3 text-xs">{queueStageLabel(t.stage)}</td>
                    <td className="py-2 pr-3 font-mono text-xs">{t.progress}%{t.render_progress && <div className="text-slate-500">{renderTelemetryLabel(t)}</div>}</td>
                    <td className="py-2 pr-3 text-xs">{elapsedLabel(t.stage_elapsed_seconds)}{t.timing && <div className="text-slate-500 max-w-xs">{timingLabel(t)}</div>}</td>
                    <td className="py-2 pr-3">
                      <Link className="text-xs text-slate-900 hover:underline" to={`/tasks/${t.task_id}`}>
                        {t.task_title || t.task_id.slice(0, 8)}
                      </Link>
                      {dubbingOnly && <div className="text-xs text-slate-500">{t.task_status?.toLowerCase() === "published" ? "P1 已投稿 · " : ""}{t.dubbing_progress?.engine || "配音"} · {dubbingStageLabel(t.dubbing_progress?.stage)}{t.dubbing_progress?.stage_progress != null ? ` · 阶段 ${t.dubbing_progress.stage_progress}%` : ""}{t.attempt ? ` · 尝试 ${t.attempt}/${t.max_attempts ?? "?"}` : ""}{t.dubbing_progress?.message ? ` · ${t.dubbing_progress.message}` : ""}{t.dubbing_progress?.segments_total != null ? ` · ${t.dubbing_progress.segments_completed ?? 0}/${t.dubbing_progress.segments_total} 段` : ""}</div>}
                    </td>
                    <td className="py-2 pr-3 font-mono text-xs">{t.subtitle_job_id ? t.subtitle_job_id.slice(0, 8) : "-"}</td>
                    <td className="py-2 pr-3 font-mono text-xs">{t.render_job_id ? t.render_job_id.slice(0, 8) : "-"}</td>
                    <td className="py-2 pr-3 text-xs text-slate-600">{new Date(t.updated_at).toLocaleString()}</td>
                    <td className="py-2 pr-3">
                      {!paused && t.waiting_reason && <div className="text-xs text-slate-500">{t.waiting_reason}{t.gpu_admission_wait_ms != null ? ` · ${elapsedLabel(Math.floor(t.gpu_admission_wait_ms/1000))}` : ""}</div>}
                      {t.historical_error && t.historical_error !== t.error_message && <TechnicalDetails summary="历史异常"><div className="max-w-[36rem] break-words font-mono">{t.historical_error}</div></TechnicalDetails>}
                      {t.error_message ? (
                        <TechnicalDetails summary={queueErrorTitle(t.error_message)}>
                          <div className="max-w-[36rem] whitespace-pre-wrap break-words font-mono">{t.error_message}</div>
                        </TechnicalDetails>
                      ) : <span className="text-xs text-slate-400">—</span>}
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
            </div>
          </>
        ) : null}
      </div>
    </div>
  );
}
