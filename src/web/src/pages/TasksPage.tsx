import { useEffect, useState } from "react";
import { Link, useSearchParams } from "react-router-dom";
import StatusBadge from "../components/StatusBadge";
import { useConfirm, useToast } from "../components/feedbackContext";
import { Button, DataTable, EmptyState, MoreMenu, PageHeader, Section, TableToolbar, TechnicalDetails, menuItemClass } from "../components/ui";
import { fetchJson } from "../lib/http";
import { ORCHESTRATOR_URL } from "../lib/urls";
import { Task, TaskStatus } from "../lib/types";
import { presentTaskError } from "../lib/taskPresentation";

type SubtitleActionResponse = { job_id: string; status: string };
type AutoYouTubeStartResponse = { task_id: string; pipeline_job_id: string };
type RecentFailedResumeResult = { task_id: string; job_id?: string | null; status: string; detail?: string | null };
type RecentFailedResumeResponse = {
  window_hours: number;
  matched_count: number;
  resumed_count: number;
  skipped_count: number;
  failed_count: number;
  results: RecentFailedResumeResult[];
};
type TaskBulkControlResponse = { matched_count: number; changed_count: number };

const PAGE_SIZE = 25;

const statusOptions: Array<{ value: TaskStatus | null; label: string }> = [
  { value: null, label: "全部" },
  { value: "INGESTED", label: "等待处理" },
  { value: "DOWNLOADED", label: "视频已下载" },
  { value: "ASR_DONE", label: "制作字幕" },
  { value: "SUBTITLE_READY", label: "字幕已完成" },
  { value: "RENDERED", label: "视频已生成" },
  { value: "READY_FOR_REVIEW", label: "等待审核" },
  { value: "APPROVED", label: "等待发布" },
  { value: "PUBLISHED", label: "已发布" },
  { value: "FAILED", label: "需要处理" },
  { value: "CANCELED", label: "已停止" },
];

const stoppableStatuses: TaskStatus[] = [
  "CREATED",
  "INGESTED",
  "DOWNLOADED",
  "AUDIO_EXTRACTED",
  "ASR_DONE",
  "TRANSLATED",
  "SUBTITLE_READY",
  "RENDERED",
  "READY_FOR_REVIEW",
  "APPROVED",
];

function formatRecentFailedResumeSummary(resp: RecentFailedResumeResponse): string {
  const parts = [`${resp.window_hours} 小时内命中 ${resp.matched_count} 个失败任务`, `已提交 ${resp.resumed_count} 个`];
  if (resp.skipped_count > 0) parts.push(`跳过 ${resp.skipped_count} 个`);
  if (resp.failed_count > 0) parts.push(`失败 ${resp.failed_count} 个`);

  const details = resp.results
    .filter((item) => item.status !== "queued" && !!item.detail?.trim())
    .slice(0, 3)
    .map((item) => `${item.task_id.slice(0, 8)}: ${item.detail}`);

  return details.length ? `${parts.join("，")}。\n${details.join("\n")}` : `${parts.join("，")}。`;
}

export default function TasksPage() {
  const confirm = useConfirm();
  const toast = useToast();
  const [searchParams, setSearchParams] = useSearchParams();
  const [tasks, setTasks] = useState<Task[] | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [actionBusyId, setActionBusyId] = useState<string | null>(null);
  const [bulkResumeBusy, setBulkResumeBusy] = useState(false);
  const [bulkControlBusy, setBulkControlBusy] = useState<"stop" | "resume" | null>(null);
  const [loading, setLoading] = useState(true);
  const [refreshing, setRefreshing] = useState(false);
  const [searchText, setSearchText] = useState("");
  const [query, setQuery] = useState("");
  const [refresh, setRefresh] = useState(0);
  const [cursors, setCursors] = useState<string[]>([]);
  const status = (searchParams.get("status") as TaskStatus | null) ?? null;
  const page = cursors.length;
  const cursor = cursors[page - 1];
  const pageItems = (tasks ?? []).slice(0, PAGE_SIZE);
  const last = pageItems[pageItems.length - 1];
  const hasNext = (tasks?.length ?? 0) > PAGE_SIZE;

  useEffect(() => {
    const timer = window.setTimeout(() => setQuery(searchText.trim()), 300);
    return () => window.clearTimeout(timer);
  }, [searchText]);

  const filter = JSON.stringify([status, query]);
  const [currentFilter, setCurrentFilter] = useState(filter);
  if (currentFilter !== filter) {
    setCurrentFilter(filter);
    setCursors([]);
  }

  function reloadTasks() {
    setRefreshing(true);
    setRefresh((value) => value + 1);
  }

  useEffect(() => {
    let stale = false;
    const qs = new URLSearchParams({ limit: String(PAGE_SIZE + 1) });
    if (status) qs.set("status", status);
    if (query) qs.set("q", query);
    if (cursor) qs.set("cursor", cursor);
    setError(null);
    setLoading(true);
    fetchJson<Task[]>(`${ORCHESTRATOR_URL}/tasks?${qs}`)
      .then((data) => {
        if (!stale) setTasks(data);
      })
      .catch((e: unknown) => {
        if (!stale) {
          setTasks(null);
          setError(e instanceof Error ? e.message : String(e));
        }
      })
      .finally(() => {
        if (!stale) {
          setLoading(false);
          setRefreshing(false);
        }
      });
    return () => { stale = true; };
  }, [cursor, query, status, refresh]);

  function setStatusFilter(next: TaskStatus | null) {
    const sp = new URLSearchParams(searchParams);
    if (!next) sp.delete("status");
    else sp.set("status", next);
    setSearchParams(sp);
  }

  async function resumeSubtitle(task: Task) {
    const ok = await confirm({
      title: "继续字幕任务",
      message: "会尽量从已有产物处继续（resume=true）。",
      confirmLabel: "继续",
    });
    if (!ok) return;
    setActionBusyId(task.id);
    setError(null);
    try {
      const resp = await fetchJson<SubtitleActionResponse>(`${ORCHESTRATOR_URL}/tasks/${task.id}/actions/subtitle_resume`, {
        method: "POST",
      });
      toast({ kind: "success", title: "已提交继续任务", message: resp.job_id });
      reloadTasks();
    } catch (e: unknown) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setActionBusyId(null);
    }
  }

  async function retryYouTubeDownload(task: Task) {
    const ok = await confirm({
      title: "重试 YouTube 下载",
      message: "会重新拉取视频、元信息和封面。",
      confirmLabel: "重试",
    });
    if (!ok) return;
    setActionBusyId(task.id);
    setError(null);
    try {
      await fetchJson(`${ORCHESTRATOR_URL}/tasks/${task.id}/actions/youtube_download`, { method: "POST" });
      reloadTasks();
    } catch (e: unknown) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setActionBusyId(null);
    }
  }

  async function startAuto(task: Task) {
    const ok = await confirm({
      title: "启动 YouTube 自动模式",
      message: "会继续执行下载、字幕、压制和自动投稿。",
      confirmLabel: "启动",
      tone: "warning",
    });
    if (!ok) return;
    setActionBusyId(task.id);
    setError(null);
    try {
      const resp = await fetchJson<AutoYouTubeStartResponse>(`${ORCHESTRATOR_URL}/tasks/${task.id}/actions/auto_youtube_start`, {
        method: "POST",
      });
      toast({ kind: "success", title: "已提交自动任务", message: resp.pipeline_job_id });
      reloadTasks();
    } catch (e: unknown) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setActionBusyId(null);
    }
  }

  async function resumeRecentFailed() {
    const ok = await confirm({
      title: "恢复最近失败任务",
      message: "恢复最近 24 小时内可以安全继续的失败任务。系统会跳过缺少源文件或不适合自动恢复的任务。",
      confirmLabel: "继续",
      tone: "warning",
    });
    if (!ok) return;
    setBulkResumeBusy(true);
    setError(null);
    try {
      const resp = await fetchJson<RecentFailedResumeResponse>(`${ORCHESTRATOR_URL}/tasks/actions/resume_failed_recent`, {
        method: "POST",
      });
      toast({ kind: "info", title: "批量恢复已处理", message: formatRecentFailedResumeSummary(resp) });
      reloadTasks();
    } catch (e: unknown) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setBulkResumeBusy(false);
    }
  }

  async function stopTask(task: Task) {
    const ok = await confirm({
      title: "停止任务",
      message: "停止后不会再启动后续字幕或渲染步骤；正在执行的工作会在当前安全检查点暂停。",
      confirmLabel: "停止",
      tone: "danger",
    });
    if (!ok) return;
    setActionBusyId(task.id);
    setError(null);
    try {
      await fetchJson<Task>(`${ORCHESTRATOR_URL}/tasks/${task.id}/actions/stop`, { method: "POST" });
      toast({ kind: "success", title: "任务已停止" });
      reloadTasks();
    } catch (e: unknown) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setActionBusyId(null);
    }
  }

  async function resumeStoppedTask(task: Task) {
    const ok = await confirm({
      title: "恢复任务",
      message: "将从停止前的阶段继续，已保存的字幕和渲染产物会被复用。",
      confirmLabel: "恢复",
    });
    if (!ok) return;
    setActionBusyId(task.id);
    setError(null);
    try {
      await fetchJson<Task>(`${ORCHESTRATOR_URL}/tasks/${task.id}/actions/resume`, { method: "POST" });
      toast({ kind: "success", title: "任务已恢复" });
      reloadTasks();
    } catch (e: unknown) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setActionBusyId(null);
    }
  }

  async function controlAllTasks(action: "stop" | "resume") {
    const stopping = action === "stop";
    const ok = await confirm({
      title: stopping ? "停止全部任务" : "恢复全部已停止任务",
      message: stopping
        ? "会停止所有可暂停的处理任务；正在执行的工作会在当前安全检查点暂停。为避免重复发布，正在投稿提交的任务不在此操作范围。"
        : "会恢复所有通过“停止”操作暂停的任务。",
      confirmLabel: stopping ? "停止全部" : "全部恢复",
      tone: stopping ? "danger" : "warning",
    });
    if (!ok) return;
    setBulkControlBusy(action);
    setError(null);
    try {
      const endpoint = stopping ? "stop_all" : "resume_stopped";
      const resp = await fetchJson<TaskBulkControlResponse>(`${ORCHESTRATOR_URL}/tasks/actions/${endpoint}`, { method: "POST" });
      toast({
        kind: "success",
        title: stopping ? "全部任务已停止" : "已恢复停止任务",
        message: `已处理 ${resp.changed_count} / ${resp.matched_count} 个任务。`,
      });
      reloadTasks();
    } catch (e: unknown) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setBulkControlBusy(null);
    }
  }

  return (
    <div className="space-y-4">
      <PageHeader
        title="任务"
        description="查看处理状态，停止或恢复单个任务，也可批量停止与恢复。"
        actions={
          <>
            <MoreMenu label="批量操作">
              <button
                className={menuItemClass}
                disabled={bulkResumeBusy}
                onClick={() => void resumeRecentFailed()}
              >
                {bulkResumeBusy ? "恢复处理中..." : "恢复最近失败任务"}
              </button>
              <button
                className={menuItemClass}
                disabled={bulkControlBusy !== null}
                onClick={() => void controlAllTasks("resume")}
              >
                {bulkControlBusy === "resume" ? "恢复中..." : "恢复全部已停止任务"}
              </button>
              <button
                className={menuItemClass + " text-rose-700 dark:text-rose-300"}
                disabled={bulkControlBusy !== null}
                onClick={() => void controlAllTasks("stop")}
              >
                {bulkControlBusy === "stop" ? "停止中..." : "停止全部可停止任务"}
              </button>
            </MoreMenu>
            <Link to="/tasks/new" className="rounded-md bg-slate-900 px-3 py-2 text-sm text-white hover:bg-slate-800 dark:bg-slate-100 dark:text-slate-950">
              新建任务
            </Link>
          </>
        }
      />

      <Section>
        <TableToolbar
          title="任务列表"
          description="按创建时间从新到旧排列，可搜索全部历史任务。"
          meta={
            tasks
              ? `第 ${page + 1} 页，本页 ${pageItems.length} 条${refreshing ? "，刷新中..." : ""}`
              : loading
                ? "加载中..."
                : undefined
          }
          actions={
            <Button disabled={refreshing || loading} onClick={reloadTasks}>
              {refreshing ? "刷新中..." : "刷新"}
            </Button>
          }
          filters={
            <>
              <input
                className="vr-input w-full lg:w-80"
                value={searchText}
                onChange={(e) => setSearchText(e.target.value)}
                placeholder="搜索标题、链接、ID、错误信息"
              />
              <div className="flex flex-wrap items-center gap-2">
                {statusOptions.map((option) => {
                  const active = (option.value ?? "") === (status ?? "");
                  return (
                    <button
                      key={option.value ?? "all"}
                      type="button"
                      onClick={() => setStatusFilter(option.value)}
                      className={[
                        "rounded-md border px-2 py-1 text-xs",
                        active ? "border-slate-900 bg-slate-900 text-white" : "bg-white text-slate-700 hover:bg-slate-50",
                      ].join(" ")}
                    >
                      {option.label}
                    </button>
                  );
                })}
              </div>
            </>
          }
        />

        {error ? <div className="mt-3 rounded-md border border-rose-200 bg-rose-50 p-3 text-sm text-rose-700">{error}</div> : null}
        {loading && !tasks ? <div className="mt-3 text-sm text-slate-500">加载中...</div> : null}
        {tasks ? (
          <>
            {pageItems.length === 0 ? (
              <EmptyState>没有匹配的任务</EmptyState>
            ) : (
              <>
                <div className="mt-3 grid gap-3 md:hidden">
                  {pageItems.map((task) => {
                    const isBusy = actionBusyId === task.id;
                    const canRetryDownload = task.status === "FAILED" && task.source_type === "youtube" && Boolean(task.source_url?.trim());
                    const canStartAuto = ["INGESTED", "DOWNLOADED"].includes(task.status) && task.source_type === "youtube" && Boolean(task.source_url?.trim());
                    const canStop = stoppableStatuses.includes(task.status);
                    return (
                      <div key={task.id} className="min-w-0 space-y-2 rounded-lg border border-slate-200 p-3">
                        <div className="flex flex-wrap items-center justify-between gap-2">
                          <Link to={`/tasks/${task.id}`} className="font-mono text-sm underline">{task.id.slice(0, 8)}</Link>
                          <StatusBadge status={task.status} />
                        </div>
                        <Link to={`/tasks/${task.id}`} className="block break-words text-sm font-semibold text-slate-900">
                          {task.display_title?.trim() || "未命名视频"}
                        </Link>
                        <div className="text-xs text-slate-500">{task.source_type} · {new Date(task.created_at).toLocaleString()}</div>
                        <div className="break-all text-xs text-slate-600">{task.source_url ?? "-"}</div>
                        {task.error_message ? (() => {
                          const presentation = presentTaskError(task.error_message, task.error_code);
                          return (
                            <div className="space-y-2">
                              <div className="text-xs text-rose-700 dark:text-rose-300">
                                <span className="font-medium">{presentation?.title ?? "任务执行失败"}</span>
                                {presentation?.detail ? <span className="ml-1 text-slate-500 dark:text-slate-400">{presentation.detail}</span> : null}
                              </div>
                              <TechnicalDetails>
                                <div className="whitespace-pre-wrap break-words font-mono">{task.error_message}</div>
                              </TechnicalDetails>
                            </div>
                          );
                        })() : null}
                        <div className="flex flex-wrap gap-2 pt-1">
                          <Link className="rounded border px-3 py-2 text-xs" to={`/tasks/${task.id}`}>详情</Link>
                          {task.status === "FAILED" ? <Button size="xs" disabled={isBusy} onClick={() => resumeSubtitle(task)}>继续字幕</Button> : null}
                          {canRetryDownload ? <Button size="xs" disabled={isBusy} onClick={() => retryYouTubeDownload(task)}>重试下载</Button> : null}
                          {canStartAuto ? <Button size="xs" disabled={isBusy} onClick={() => startAuto(task)}>启动自动</Button> : null}
                          {task.status === "CANCELED" ? <Button size="xs" disabled={isBusy} onClick={() => resumeStoppedTask(task)}>恢复</Button> : null}
                          {canStop ? <Button size="xs" tone="danger" disabled={isBusy} onClick={() => stopTask(task)}>停止</Button> : null}
                        </div>
                      </div>
                    );
                  })}
                </div>
                <div className="hidden md:block">
                  <DataTable wrapClassName="mt-3">
                <thead>
                  <tr>
                    <th className="w-24">ID</th>
                    <th className="w-40">状态</th>
                    <th>来源</th>
                    <th className="w-44">创建时间</th>
                    <th className="w-44 text-right">操作</th>
                  </tr>
                </thead>
                <tbody>
                  {pageItems.map((task) => {
                    const isBusy = actionBusyId === task.id;
                    const canRetryDownload = task.status === "FAILED" && task.source_type === "youtube" && !!(task.source_url ?? "").trim();
                    const canStartAuto = ["INGESTED", "DOWNLOADED"].includes(task.status) && task.source_type === "youtube" && !!(task.source_url ?? "").trim();
                    const canStop = stoppableStatuses.includes(task.status);
                    const canResumeStopped = task.status === "CANCELED";
                    const primaryAction =
                      task.status === "FAILED"
                        ? "resume"
                        : canStartAuto
                          ? "auto"
                          : "detail";
                    const hasMoreActions = primaryAction !== "detail" || canRetryDownload;
                    return (
                      <tr key={task.id}>
                        <td>
                          <Link to={`/tasks/${task.id}`} className="font-mono text-xs text-slate-900 hover:underline">
                            {task.id.slice(0, 8)}
                          </Link>
                        </td>
                        <td>
                          <StatusBadge status={task.status} />
                        </td>
                        <td>
                          {task.display_title?.trim() ? (
                            <div className="max-w-[34rem] truncate text-sm font-semibold text-slate-900">{task.display_title}</div>
                          ) : null}
                          <div className="text-xs text-slate-500">{task.source_type}</div>
                          <div className="max-w-[34rem] truncate text-xs text-slate-700">{task.source_url ?? "-"}</div>
                          {task.error_message ? (() => {
                            const presentation = presentTaskError(task.error_message, task.error_code);
                            return (
                              <div className="mt-1 max-w-[34rem]">
                                <div className="truncate text-xs text-rose-700 dark:text-rose-300" title={presentation?.detail}>
                                  {presentation?.title ?? "任务执行失败"}
                                </div>
                                <TechnicalDetails className="mt-1">
                                  <div className="whitespace-pre-wrap break-words font-mono">{task.error_message}</div>
                                </TechnicalDetails>
                              </div>
                            );
                          })() : null}
                        </td>
                        <td>
                          <div className="text-xs text-slate-700">{new Date(task.created_at).toLocaleString()}</div>
                        </td>
                        <td>
                          <div className="flex items-center justify-end gap-2">
                            {primaryAction === "resume" ? (
                              <Button size="xs" disabled={isBusy} onClick={() => resumeSubtitle(task)}>
                                继续字幕
                              </Button>
                            ) : primaryAction === "auto" ? (
                              <Button size="xs" disabled={isBusy} onClick={() => startAuto(task)}>
                                启动自动
                              </Button>
                            ) : (
                              <Link className="rounded-md border border-slate-300 px-2 py-1 text-xs text-slate-800 hover:bg-slate-50" to={`/tasks/${task.id}`}>
                                详情
                              </Link>
                            )}
                            {canResumeStopped ? (
                              <Button size="xs" disabled={isBusy} onClick={() => resumeStoppedTask(task)}>
                                恢复
                              </Button>
                            ) : canStop ? (
                              <Button size="xs" tone="danger" disabled={isBusy} onClick={() => stopTask(task)}>
                                停止
                              </Button>
                            ) : null}
                            {hasMoreActions ? (
                              <MoreMenu>
                                {primaryAction !== "detail" ? (
                                  <Link className={menuItemClass} to={`/tasks/${task.id}`}>
                                    查看详情
                                  </Link>
                                ) : null}
                                {canRetryDownload ? (
                                  <button className={menuItemClass} disabled={isBusy} onClick={() => retryYouTubeDownload(task)}>
                                    重试下载
                                  </button>
                                ) : null}
                              </MoreMenu>
                            ) : null}
                          </div>
                        </td>
                      </tr>
                    );
                  })}
                </tbody>
                  </DataTable>
                </div>
              </>
            )}
            <div className="mt-4 flex items-center justify-end gap-3">
              <Button disabled={loading || page === 0} onClick={() => setCursors((values) => values.slice(0, -1))}>上一页</Button>
              <span className="text-sm">第 {page + 1} 页</span>
              <Button disabled={loading || !hasNext} onClick={() => {
                // Preserve the server's microseconds; Date would round to milliseconds.
                if (last) setCursors((values) => [...values, `${last.created_at}|${last.id}`]);
              }}>下一页</Button>
            </div>
          </>
        ) : null}
      </Section>
    </div>
  );
}
