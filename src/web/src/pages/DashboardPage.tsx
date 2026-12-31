import { useCallback, useEffect, useRef, useState } from "react";
import { Link } from "react-router-dom";
import StatusBadge from "../components/StatusBadge";
import BilibiliDiscoveryView from "../features/bilibili-discovery/BilibiliDiscoveryView";
import { InlineNotice, Metric, PageHeader, Section, TechnicalDetails } from "../components/ui";
import { fetchJson } from "../lib/http";
import { RealtimeEvent, useRealtimeSubscription } from "../lib/realtime";
import { presentTaskError } from "../lib/taskPresentation";
import { subtitleProgress } from "../lib/subtitleProgress";
import { systemOverview, systemResources, type SystemOverview, type ResourceSnapshot, type OverviewJob } from "../api/renderManagement";
import type { Asset, Task } from "../lib/types";
import { ORCHESTRATOR_URL } from "../lib/urls";

type ConvertedVideoItem = {
  task: Task;
  final_asset: Asset;
  cover_asset?: Asset | null;
};

type AlertItem = {
  id: string;
  severity: string;
  title: string;
  message: string;
  details?: Record<string, unknown>;
  last_seen_at: string;
};

const stages = [["download","下载"],["subtitle","字幕 / ASR"],["dubbing","中文配音"],["render","P1 / P2 渲染"],["publish","投稿"]] as const;
const stageLabel = (stage:string) => stages.find(([key])=>key===stage)?.[1] ?? stage;
function Meter({label,percent,detail}:{label:string;percent?:number|null;detail:string}) {
  const known = typeof percent==="number" && Number.isFinite(percent);
  return <div className="rounded-xl border border-slate-200 bg-slate-50/60 p-3 dark:border-slate-800 dark:bg-slate-950/60">
    <div className="flex items-center justify-between gap-2 text-xs text-slate-500"><span>{label}</span><span className="font-mono">{known?percent.toFixed(1)+"%":"—"}</span></div>
    <div className="mt-2 h-1.5 overflow-hidden rounded-full bg-slate-200 dark:bg-slate-800"><div className={known && percent>=90?"h-full rounded-full bg-amber-500":"h-full rounded-full bg-sky-500"} style={{width:known?Math.min(100,Math.max(0,percent))+"%":"0%"}}/></div>
    <div className="mt-2 break-words text-xs text-slate-600 dark:text-slate-300">{detail}</div>
  </div>;
}
function PipelineJob({job}:{job:OverviewJob}) {
  const subtitleDetail = subtitleProgress(job);
  const r=job.render_progress;
  const d=job.dubbing_progress;
  const progress=job.stage==="render"?r?.progress:job.stage==="subtitle"?job.subtitle_progress:job.stage==="download"?job.download_progress?.progress:job.stage==="publish"?job.publish_progress:d?.progress;
  const eta=job.stage==="download"?job.download_progress?.eta_seconds:job.stage==="render"?r?.eta_seconds:null;
  const status=job.state==="pending"?"排队中":job.state==="awaiting"?"外部执行":r?.operation==="waiting_hardware_render"?"等待编码器":"执行中";
  return <Link to={"/tasks/"+job.task_id} className="block rounded-lg border border-slate-200 p-3 hover:border-sky-500 dark:border-slate-800 dark:hover:border-sky-700">
    <div className="flex items-start justify-between gap-3"><div className="min-w-0 truncate text-sm font-medium" title={job.title}>{job.title}</div><span className="shrink-0 rounded bg-slate-100 px-2 py-1 text-xs dark:bg-slate-800">{status}</span></div>
    <div className="mt-1 flex flex-wrap gap-x-3 gap-y-1 text-xs text-slate-500"><span>{stageLabel(job.stage)}</span><span>{job.asr_assignment?.engine} {job.asr_assignment?.model}</span><span>{d?.stage}</span>{typeof r?.fps==="number"&&r.fps>0?<span>{r.fps.toFixed(1)} FPS</span>:null}{typeof r?.speed==="number"&&r.speed>0?<span>{r.speed.toFixed(2)}×</span>:null}{typeof eta==="number"&&eta>=0?<span>剩余约 {Math.ceil(eta/60)} 分钟</span>:null}{job.stage==="download"&&typeof job.download_progress?.speed==="number"?<span>{formatBytes(job.download_progress.speed)}/s</span>:null}<span>{formatDate(job.updated_at)}</span></div>
    {subtitleDetail && <div className="mt-2 text-xs text-slate-500">{subtitleDetail}</div>}
    {typeof progress==="number"?<div className="mt-2 flex items-center gap-2"><div className="h-1.5 flex-1 overflow-hidden rounded-full bg-slate-200 dark:bg-slate-800"><div className="h-full rounded-full bg-sky-500" style={{width:Math.max(0,Math.min(100,progress))+"%"}}/></div><span className="text-xs text-slate-500">{Math.round(progress)}%</span></div>:null}
    {job.error?<div className="mt-1 line-clamp-2 text-xs text-amber-600 dark:text-amber-300">{job.error==="GPU not ready"?"等待 GPU 显存准入（不消耗重试）":job.error}</div>:d?.message?<div className="mt-1 truncate text-xs text-slate-500">{d.message}</div>:null}
  </Link>;
}

function taskTitle(task: Task) {
  const title = task.display_title?.trim();
  if (title) return title;
  if (task.source_url?.trim()) return task.source_url;
  return `任务 ${task.id.slice(0, 8)}`;
}

function fileNameFromKey(key: string): string {
  const parts = String(key || "").split("/");
  return parts[parts.length - 1] || key || "视频成品";
}

function formatDate(value?: string | null) {
  if (!value) return "—";
  return new Date(value).toLocaleString();
}

function formatBytes(value?: number | null): string {
  if(typeof value!=="number"||!Number.isFinite(value)||value<0)return "—";
  const units = ["B", "KB", "MB", "GB", "TB"];
  let size = Math.max(0, Number(value || 0));
  let unit = 0;
  while (size >= 1024 && unit < units.length - 1) {
    size /= 1024;
    unit += 1;
  }
  return `${size >= 100 || unit === 0 ? size.toFixed(0) : size.toFixed(1)} ${units[unit]}`;
}

function FailedTaskRow({ task }: { task: Task }) {
  const error = presentTaskError(task.error_message, task.error_code);
  return (
    <div className="border-t border-slate-100 py-4 first:border-0 dark:border-slate-800">
      <div className="flex flex-col gap-3 sm:flex-row sm:items-start sm:justify-between">
        <div className="min-w-0">
          <Link to={`/tasks/${task.id}`} className="font-medium text-slate-950 hover:underline dark:text-white">
            {taskTitle(task)}
          </Link>
          <div className="mt-1 text-sm font-medium text-rose-700 dark:text-rose-300">{error?.title ?? "任务需要处理"}</div>
          {error?.detail ? <div className="mt-1 text-sm text-slate-600 dark:text-slate-300">{error.detail}</div> : null}
          {error?.actionHint ? <div className="mt-1 text-xs text-slate-500 dark:text-slate-400">{error.actionHint}</div> : null}
        </div>
        <Link
          to={`/tasks/${task.id}`}
          className="shrink-0 rounded-lg border border-slate-300 px-3 py-2 text-sm text-slate-700 hover:bg-slate-50 dark:border-slate-700 dark:text-slate-300 dark:hover:bg-slate-900"
        >
          处理
        </Link>
      </div>
      {task.error_message ? (
        <TechnicalDetails className="mt-3">
          <pre className="whitespace-pre-wrap break-words font-mono">{task.error_message}</pre>
        </TechnicalDetails>
      ) : null}
    </div>
  );
}

export default function DashboardPage() {
  const [tasks, setTasks] = useState<Task[] | null>(null);
  const [overview, setOverview] = useState<SystemOverview | null>(null);
  const [overviewError, setOverviewError] = useState<string | null>(null);
  const overviewInFlight=useRef(false);
  const loadOverview=useCallback(async()=>{
    if(overviewInFlight.current)return;
    overviewInFlight.current=true;
    try {const data=await systemOverview();setOverview(data);setOverviewError(null);setTasks(data.attention_tasks);}
    catch(e){setOverviewError(e instanceof Error?e.message:String(e));}
    finally{overviewInFlight.current=false;}
  },[]);
  useEffect(()=>{void loadOverview();const timer=window.setInterval(()=>void loadOverview(),5000);return()=>window.clearInterval(timer);},[loadOverview]);
  const [videos, setVideos] = useState<ConvertedVideoItem[] | null>(null);
  const [alerts, setAlerts] = useState<AlertItem[]>([]);
  const [resources, setResources] = useState<ResourceSnapshot | null>(null);
  const [loadError, setLoadError] = useState<string | null>(null);

  const latestLoad = useRef(0);
  const load = useCallback(async () => {
    const request = ++latestLoad.current;
    const failures: string[] = [];
    const [videoResult, alertResult, resourceResult] = await Promise.allSettled([
      fetchJson<ConvertedVideoItem[]>(`${ORCHESTRATOR_URL}/videos/converted?limit=8`,{signal:AbortSignal.timeout(10000)}),
      fetchJson<AlertItem[]>(`${ORCHESTRATOR_URL}/operations/alerts?status=active&limit=8`,{signal:AbortSignal.timeout(10000)}),
      systemResources(),
    ]);

    if (request !== latestLoad.current) return;

    if (videoResult.status === "fulfilled") setVideos(videoResult.value);
    else failures.push(videoResult.reason instanceof Error ? videoResult.reason.message : String(videoResult.reason));

    if (alertResult.status === "fulfilled") setAlerts(alertResult.value);
    else failures.push("系统告警暂时不可用");
    if (resourceResult.status === "fulfilled") setResources(resourceResult.value);
    else failures.push("主机资源采样暂时不可用");

    setLoadError(failures.length ? failures.join("\n") : null);
  }, []);

  useEffect(() => {
    void load();
    const timer = window.setInterval(() => void load(), 30_000);
    return () => window.clearInterval(timer);
  }, [load]);

  const handleRealtimeEvent = useCallback((event: RealtimeEvent) => {
    if (event.name === "system.resources.sample") {
      setResources(event.data as unknown as ResourceSnapshot);
    }
  }, []);
  // Task overview has its own bounded five-second polling; do not amplify
  // every worker progress event into another database aggregate.

  useRealtimeSubscription(["resources"], handleRealtimeEvent, () => {void load();void loadOverview();});

  const failedTasks = tasks ?? [];
  const counts=overview?.counts;
  const activeJobs=overview?.jobs ?? [];
  const memoryPercent = Number(resources?.memory.percent ?? 0);
  const resourceWarning = memoryPercent >= 90
    ? `内存占用较高：${memoryPercent.toFixed(1)}%（${formatBytes(resources?.memory.used_bytes)} / ${formatBytes(resources?.memory.total_bytes)}）`
    : null;
  const hasSystemIssue = alerts.length > 0 || Boolean(resourceWarning);

  return (
    <div className="space-y-5">
      <PageHeader
        title="工作台"
        description="全局生产流水线、实时资源与 Agent 活动，集中掌握任务进度。"
        actions={
          <>
            <button type="button" onClick={()=>{void loadOverview();void load();}} className="rounded-lg border border-slate-300 px-3 py-2 text-sm dark:border-slate-700">刷新</button>
            <Link
              to="/tasks"
              className="rounded-lg border border-slate-300 px-3 py-2 text-sm text-slate-700 hover:bg-white dark:border-slate-700 dark:text-slate-300 dark:hover:bg-slate-900"
            >
              全部任务
            </Link>
            <Link to="/tasks/new" className="rounded-lg bg-slate-900 px-3 py-2 text-sm font-medium text-white hover:bg-slate-800 dark:bg-slate-100 dark:text-slate-950">
              新建任务
            </Link>
          </>
        }
      />

      {loadError ? (
        <InlineNotice title="工作台部分数据未能刷新" tone="warning">
          已保留成功加载的数据。
          <TechnicalDetails className="mt-2">
            <pre className="whitespace-pre-wrap break-words font-mono">{loadError}</pre>
          </TechnicalDetails>
        </InlineNotice>
      ) : null}

      <Section>
        <div className="mb-4 flex flex-wrap items-center justify-between gap-2"><div><div className="text-sm font-semibold">生产总览</div><div className="mt-1 text-xs text-slate-500">{overview? "数据库快照 · "+formatDate(overview.sampled_at):"正在读取全局状态"}</div></div><span className="rounded-full bg-slate-100 px-3 py-1 text-xs dark:bg-slate-800">{overview?overview.paused?"队列已暂停":"队列运行中":"状态未知"}</span></div>
        {overviewError?<InlineNotice tone="warning">全局状态刷新失败：{overviewError}。{overview?"显示上次成功数据。":"暂无可用数据。"}</InlineNotice>:null}
        <div className="grid grid-cols-2 gap-3 sm:grid-cols-3 xl:grid-cols-5">
          <Metric label="正在制作" value={counts?.active??"—"} detail="当前工作流及未完成任务" tone="info" />
          <Metric label="需要处理" value={counts?.attention??"—"} detail={counts?`Rust 任务 ${counts.native_attention} · 含历史记录`:"失败或未知回执"} tone={counts?.attention?"danger":"neutral"} />
          <Metric label="已停止" value={counts?.stopped??"—"} detail="暂停 / 取消" />
          <Metric label="服务器今日完成" value={counts?.today_completed??"—"} tone="success" />
          <Metric label="累计已发布" value={counts?.published??"—"} tone="success" />
        </div>
        <div className="mt-4 grid gap-2 sm:grid-cols-2 xl:grid-cols-5">
          {stages.map(([key,label])=>{const row=overview?.stages.find(s=>s.stage===key);return <Link key={key} to="/queue/render" className="rounded-xl border border-slate-200 bg-slate-50/60 p-3 hover:border-sky-500 dark:border-slate-800 dark:bg-slate-950/60"><div className="text-xs font-semibold">{label}</div><div className="mt-2 text-lg font-semibold text-sky-600 dark:text-sky-300">{overview?row?.running??0:"—"} <span className="text-xs font-normal text-slate-500">执行 / {overview?.capacities[key]??"—"} 槽</span></div><div className="mt-1 text-xs text-slate-500">等待 {overview?row?.pending??0:"—"} · 外部 {overview?row?.awaiting??0:"—"}</div></Link>;})}
        </div>
        {overview?.gpu_deferred?<div className="mt-3"><InlineNotice tone="warning">{overview.gpu_deferred} 个当前任务曾因 GPU 准入不足被延后，等待资源释放。最近记录：{formatDate(overview.gpu_deferred_at)}。</InlineNotice></div>:null}
      </Section>
      <Section>
        <div className="mb-3 flex flex-wrap items-center justify-between gap-2"><div><div className="text-sm font-semibold">本机资源与模型运行</div><div className="mt-1 text-xs text-slate-500">{resources?"采样 "+formatDate(resources.sampled_at):"采样未就绪"} · GPU 数据来源为驱动</div></div><Link to="/render" className="text-xs text-sky-600 dark:text-sky-300">渲染节点 →</Link></div>
        {resources?.cuda_readiness && <div className="mb-3 rounded-lg border border-slate-200 p-3 text-xs dark:border-slate-800">
          <span className="font-medium">CUDA 计算就绪：{resources.cuda_readiness.ready===true?"正常":resources.cuda_readiness.ready===false?"异常，等待自动恢复":"未知"}</span>
          <span className="ml-2 text-slate-500">{({cuda_compute_ok:"实际张量计算通过",cuda_compute_failed:"张量计算失败",device_nodes_missing:"NVIDIA 设备节点缺失",nvml_unavailable:"驱动查询失败",probe_runtime_missing:"探测运行环境缺失",probe_not_available:"未安装或未运行探测服务",probe_stale:"探测已过期（可能正在计算）",invalid_probe:"探测记录无效"} as Record<string,string>)[resources.cuda_readiness.reason]??resources.cuda_readiness.reason}</span>
          {resources.cuda_readiness.sampled_at_unix&&<span className="ml-2 text-slate-500">最近探测：{formatDate(new Date(resources.cuda_readiness.sampled_at_unix*1000).toISOString())}</span>}
        </div>}
        <div className="grid gap-3 sm:grid-cols-2 xl:grid-cols-3">
          <Meter label="CPU" percent={resources?.cpu.percent} detail={resources?resources.cpu.cores+" 逻辑核心":"不可用"}/>
          <Meter label="系统内存" percent={resources?.memory.percent} detail={resources?formatBytes(resources.memory.used_bytes)+" / "+formatBytes(resources.memory.total_bytes):"不可用"}/>
          {(resources?.nvidia_gpu?.devices??[]).map(g=><div key={g.index} className="space-y-2 rounded-xl border border-slate-200 p-3 dark:border-slate-800"><div className="text-xs font-medium">{g.name}</div><Meter label="CUDA 显存" percent={g.total_mib&&g.used_mib!==null?g.used_mib/g.total_mib*100:null} detail={g.used_mib!==null&&g.total_mib!==null?`${g.used_mib} / ${g.total_mib} MiB`:"未知"}/><div className="flex flex-wrap gap-3 text-xs text-slate-500">GPU {g.percent??"—"}% · {g.temperature_c??"—"}°C · {g.power_w??"—"} W</div></div>)}
          {resources?.intel_gpu?<Meter label={resources.intel_gpu.model_name??"Intel 渲染 GPU"} percent={resources.intel_gpu.usage_percent} detail={resources.intel_gpu.detail??resources.intel_gpu.render_device??"不可用"}/>:null}
          {(resources?.disks??[]).map((d,i)=>d?<Meter key={i} label={i===0?"系统盘":"媒体存储"} percent={d.percent} detail={formatBytes(d.used_bytes)+" / "+formatBytes(d.total_bytes)}/>:null)}
        </div>
        <div className="mt-3 flex flex-wrap gap-2 text-xs text-slate-500"><span className="rounded-lg bg-slate-100 px-3 py-2 dark:bg-slate-800">Rust Worker：{overview?.local_render.online===true?"在线":overview?.local_render.online===false?"离线":"未知"} · {overview?.local_render.worker_slots??"—"} 执行槽</span>{(resources?.nvidia_gpu?.processes??[]).map((p,i)=><span key={i} className="rounded-lg bg-slate-100 px-3 py-2 dark:bg-slate-800">{p.role} · {p.used_mib} MiB</span>)}</div>
      </Section>

      {failedTasks.length > 0 ? (
        <Section>
          <div className="flex items-start justify-between gap-3">
            <div>
              <div className="text-sm font-semibold text-slate-950 dark:text-white">需要处理</div>
              <div className="mt-1 text-xs text-slate-500 dark:text-slate-400">优先显示会阻断生产流程的失败任务。</div>
            </div>
            <Link to="/tasks?status=FAILED" className="text-sm text-sky-700 hover:underline dark:text-sky-300">查看全部</Link>
          </div>
          <div className="mt-2">{failedTasks.map((task) => <FailedTaskRow key={task.id} task={task} />)}</div>
        </Section>
      ) : null}

      <Section>
        <div className="flex items-start justify-between gap-3">
          <div>
            <div className="text-sm font-semibold text-slate-950 dark:text-white">正在制作</div>
            <div className="mt-1 text-xs text-slate-500 dark:text-slate-400">这里只展示业务阶段；执行器、批次和 Agent 细节放到工作流诊断。</div>
          </div>
          <Link to="/queue/render" className="text-sm text-sky-700 hover:underline dark:text-sky-300">查看处理队列</Link>
        </div>
        <div className="mt-2">
          {!overview ? <div className="py-6 text-sm text-slate-500">等待数据库快照…</div> : null}
          {overview && activeJobs.length===0?<div className="py-6 text-sm text-slate-500">当前没有活动队列。</div>:null}
          <div className="grid gap-2 xl:grid-cols-2">{activeJobs.slice(0,12).map(job=><PipelineJob key={job.id} job={job}/>)}</div>
        </div>
      </Section>

      <Section>
        <div className="flex items-start justify-between gap-3">
          <div>
            <div className="text-sm font-semibold text-slate-950 dark:text-white">最近视频成品</div>
            <div className="mt-1 text-xs text-slate-500 dark:text-slate-400">可进入任务详情继续发布、下载或加入播控。</div>
          </div>
          <Link to="/videos" className="text-sm text-sky-700 hover:underline dark:text-sky-300">管理全部</Link>
        </div>
        <div className="mt-2 divide-y divide-slate-100 dark:divide-slate-800">
          {!videos ? <div className="py-6 text-sm text-slate-500">加载中…</div> : null}
          {videos?.length === 0 ? <div className="py-6 text-sm text-slate-500">暂无视频成品。</div> : null}
          {videos?.map((item) => (
            <div key={item.final_asset.id} className="flex flex-col gap-2 py-3 sm:flex-row sm:items-center sm:justify-between">
              <div className="min-w-0">
                <Link to={`/tasks/${item.task.id}`} className="block truncate text-sm font-medium text-slate-950 hover:underline dark:text-white">
                  {item.task.display_title?.trim() || fileNameFromKey(item.final_asset.storage_key)}
                </Link>
                <div className="mt-1 flex items-center gap-2 text-xs text-slate-500">
                  <StatusBadge status={item.task.status} compact />
                  <span>{formatDate(item.final_asset.created_at)}</span>
                </div>
              </div>
              <div className="flex shrink-0 gap-2">
                <a
                  href={`${ORCHESTRATOR_URL}/tasks/${item.task.id}/assets/${item.final_asset.id}/download`}
                  className="rounded-lg border border-slate-300 px-2.5 py-1.5 text-xs text-slate-700 hover:bg-slate-50 dark:border-slate-700 dark:text-slate-300 dark:hover:bg-slate-900"
                >
                  下载
                </a>
                <Link to={`/tasks/${item.task.id}`} className="rounded-lg border border-slate-300 px-2.5 py-1.5 text-xs text-slate-700 hover:bg-slate-50 dark:border-slate-700 dark:text-slate-300 dark:hover:bg-slate-900">
                  详情
                </Link>
              </div>
            </div>
          ))}
        </div>
      </Section>

      <BilibiliDiscoveryView compact />

      {hasSystemIssue ? (
        <Section>
          <div className="flex items-start justify-between gap-3">
            <div>
              <div className="text-sm font-semibold text-slate-950 dark:text-white">系统提醒</div>
              <div className="mt-1 text-xs text-slate-500 dark:text-slate-400">只在存在需要关注的系统状态时显示。</div>
            </div>
            <Link to="/operations" className="text-sm text-sky-700 hover:underline dark:text-sky-300">进入运维</Link>
          </div>
          <div className="mt-3 space-y-2">
            {resourceWarning ? <InlineNotice tone="warning">{resourceWarning}</InlineNotice> : null}
            {alerts.slice(0, 4).map((alert) => (
              <InlineNotice key={alert.id} title={alert.title} tone={alert.severity === "critical" ? "danger" : "warning"}>
                {alert.message || "检测到需要处理的系统告警。"}
              </InlineNotice>
            ))}
          </div>
        </Section>
      ) : (
        <div className="px-1 text-xs text-slate-400">系统未报告需要处理的告警。</div>
      )}
    </div>
  );
}
