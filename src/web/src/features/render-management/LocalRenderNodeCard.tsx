import { Link } from "react-router-dom";
import { LocalDeviceProfiles } from "./LocalDeviceProfiles";
import type { OverviewJob, ResourceSnapshot, SystemOverview } from "../../api/renderManagement";
import { InlineNotice, Metric } from "../../components/ui";
import { formatRenderDuration, formatRenderFps, formatRenderSpeed } from "../renderTelemetry";

function percent(value?: number | null) {
  return typeof value === "number" && Number.isFinite(value) ? Math.max(0, Math.min(100, value)) : null;
}
function Meter({ label, value, detail }: { label: string; value?: number | null; detail?: string }) {
  const n = percent(value);
  return <div className="space-y-1.5">
    <div className="flex justify-between gap-2 text-xs"><span>{label}</span><span className="font-mono tabular-nums text-slate-500">{n == null ? "未知" : n.toFixed(1) + "%"}</span></div>
    <div className="h-1.5 overflow-hidden rounded-full bg-slate-200 dark:bg-slate-800"><div className="h-full rounded-full bg-sky-500 transition-[width]" style={{ width: (n ?? 0) + "%" }} /></div>
    {detail ? <div className="break-all text-[11px] text-slate-500">{detail}</div> : null}
  </div>;
}
function gib(value?: number | null) {
  return value == null || !Number.isFinite(value) ? "—" : (value / 1073741824).toFixed(1);
}
function stamp(value?: string | null) {
  return value ? new Date(value).toLocaleTimeString() : "—";
}
function LocalRenderJob({ job }: { job: OverviewJob }) {
  const progress = job.render_progress;
  const waiting = progress?.operation === "waiting_hardware_render";
  const pending = job.state === "pending";
  const pct = pending || waiting ? null : percent(progress?.progress);
  const status = pending ? "队列等待" : waiting ? "等待硬件" : progress ? "编码 / 封装" : "准备中";
  return <Link to={"/tasks/" + job.task_id} className="block rounded-xl border border-slate-200 bg-white p-3 hover:border-sky-400 dark:border-slate-800 dark:bg-slate-950/60">
    <div className="flex items-start justify-between gap-3">
      <div className="min-w-0"><div className="break-words text-sm font-medium">{job.title}</div><div className="mt-1 text-[11px] text-slate-500">{job.original_stage === "dubbing" ? "P2 · 音频封装" : "P1 · 字幕渲染"} · {progress?.operation ?? status}{progress?.device_id ? ` · ${progress.device_id}` : ""}{progress?.encoder ? ` · ${progress.encoder}` : ""}</div></div>
      <span className={ "shrink-0 rounded-md px-2 py-1 text-[11px] " + (pending || waiting ? "bg-amber-100 text-amber-800 dark:bg-amber-950 dark:text-amber-300" : "bg-sky-100 text-sky-800 dark:bg-sky-950 dark:text-sky-300") }>{status}</span>
    </div>
    <div className="mt-3"><Meter label="处理进度" value={pct} /></div>
    <div className="mt-3 grid grid-cols-2 gap-2 text-xs sm:grid-cols-4">
      <div><div className="text-slate-500">帧率</div><div className="mt-1 font-mono">{formatRenderFps(pending || waiting ? null : progress?.fps ?? null)}</div></div>
      <div><div className="text-slate-500">速度</div><div className="mt-1 font-mono">{formatRenderSpeed(pending || waiting ? null : progress?.speed ?? null)}</div></div>
      <div><div className="text-slate-500">预计剩余</div><div className="mt-1 font-mono">{formatRenderDuration(pending || waiting ? null : progress?.eta_seconds ?? null)}</div></div>
      <div><div className="text-slate-500">遥测时间</div><div className="mt-1 font-mono">{stamp(progress?.observed_at)}</div></div>
    </div>
  </Link>;
}
export function LocalRenderNodeCard({ overview, resources, stale }: { overview: SystemOverview | null; resources: ResourceSnapshot | null; stale: boolean }) {
  const node = overview?.local_render;
  const intel = resources?.intel_gpu;
  const jobs = (overview?.jobs ?? []).filter(j => j.stage === "render" && !j.external && j.state !== "awaiting");
  const active = jobs.filter(j => j.state === "running");
  const queued = jobs.filter(j => j.state === "pending");
  const admission = node && node.capacity > 0 ? node.admitted / node.capacity * 100 : null;
  return <div className="mb-5 overflow-hidden rounded-2xl border border-slate-200 bg-slate-50/70 dark:border-slate-700 dark:bg-slate-950/40">
    <div className="flex flex-wrap items-center justify-between gap-3 border-b border-slate-200 bg-white px-5 py-4 dark:border-slate-800 dark:bg-slate-900">
      <div><div className="flex flex-wrap items-center gap-2"><span className={"h-2.5 w-2.5 rounded-full " + (node?.online === true ? "bg-emerald-500" : node?.online === false ? "bg-rose-500" : "bg-slate-400")} /><h2 className="text-base font-semibold">本机渲染节点</h2><span className="rounded-md bg-slate-100 px-2 py-1 text-[11px] dark:bg-slate-800">Rust Worker</span></div>
        <div className="mt-1 text-xs text-slate-500">{node?.online === true ? "服务在线" : node?.online === false ? "服务离线" : "服务状态未知"} · {node?.accepting === true ? "接收新任务" : node?.accepting === false ? "停止准入" : "准入未知"} · 采样 {stamp(overview?.sampled_at)}</div></div>
      <Link to="/queue/render" className="rounded-lg border border-slate-200 px-3 py-2 text-xs font-medium text-sky-700 hover:bg-sky-50 dark:border-slate-700 dark:text-sky-300 dark:hover:bg-slate-800">查看处理队列 →</Link>
    </div>
    <div className="space-y-5 p-4 sm:p-5">
      {stale ? <InlineNotice tone="warning">部分采样失败；以下可能是最近一次成功的快照，请参考采样时间。</InlineNotice> : null}
      <div className="grid grid-cols-2 gap-3 lg:grid-cols-4">
        <div className="rounded-xl bg-white p-3 dark:bg-slate-900"><Metric label="已准入 / 上限" value={node ? node.admitted + " / " + node.capacity : "—"} /><div className="mt-2"><Meter label="槽位占用" value={admission} /></div></div>
        <div className="rounded-xl bg-white p-3 dark:bg-slate-900"><Metric label="编码或封装遥测" value={node?.encoding ?? "—"} detail="非硬件等待的活动作业" /></div>
        <div className="rounded-xl bg-white p-3 dark:bg-slate-900"><Metric label="等待硬件" value={node?.hardware_waiting ?? "—"} detail="已领取但等待设备" /></div>
        <div className="rounded-xl bg-white p-3 dark:bg-slate-900"><Metric label="队列等待" value={node?.queued ?? "—"} detail={"近一小时失败 " + (node?.failures_1h ?? "—")} /></div>
      </div>
      <div className="grid gap-3 lg:grid-cols-2">
        <div className="space-y-3 rounded-xl border border-slate-200 bg-white p-4 dark:border-slate-800 dark:bg-slate-900">
          <div><h3 className="text-sm font-semibold">{intel?.model_name ?? "Intel GPU"} · 媒体引擎</h3><div className="mt-1 text-xs text-slate-500">{intel ? (intel.available ? "驱动采样可用" : "驱动采样不可用") : "设备信息未知"} · {intel?.driver ?? "驱动未知"} · {intel?.render_device ?? "设备路径未知"}</div></div>
          <Meter label="GPU 占用" value={intel?.usage_percent} />
          {(intel?.engines ?? []).map(e => <Meter key={e.name} label={e.name} value={e.percent} />)}
          {intel?.detail ? <div className="break-words text-xs text-slate-500">{intel.detail}</div> : null}
        </div>
        <div className="space-y-3 rounded-xl border border-slate-200 bg-white p-4 dark:border-slate-800 dark:bg-slate-900">
          <div><h3 className="text-sm font-semibold">宿主机资源</h3><div className="mt-1 text-xs text-slate-500">{resources?.cpu.cores ?? "—"} 逻辑核心 · Worker {node?.worker_slots ?? "—"} 槽 · 采样 {stamp(resources?.sampled_at)}</div></div>
          <Meter label="CPU" value={resources?.cpu.percent} />
          <Meter label="内存" value={resources?.memory.percent} detail={gib(resources?.memory.used_bytes) + " / " + gib(resources?.memory.total_bytes) + " GiB"} />
          {(resources?.disks ?? []).filter(d => d !== null).slice(0, 3).map((d, i) => <Meter key={d.path + i} label={d.path} value={d.percent} detail={gib(d.available_bytes) + " GiB 可用"} />)}
        </div>
      </div>
      {(resources?.nvidia_gpu?.devices ?? []).length > 0 ? <div className="grid gap-3 lg:grid-cols-2">{resources?.nvidia_gpu?.devices.map(g => <div key={g.index} className="space-y-2 rounded-xl border border-slate-200 bg-white p-4 dark:border-slate-800 dark:bg-slate-900"><div className="text-sm font-medium">{g.name} · CUDA / NVENC</div><Meter label="GPU" value={g.percent} /><Meter label="显存" value={g.total_mib && g.used_mib != null ? g.used_mib / g.total_mib * 100 : null} detail={(g.used_mib ?? "—") + " / " + (g.total_mib ?? "—") + " MiB"} /><div className="text-xs text-slate-500">温度 {g.temperature_c ?? "—"} °C · 功耗 {g.power_w ?? "—"} W</div></div>)}</div> : null}
      <LocalDeviceProfiles jobs={jobs}/>
      <div className="space-y-3">
        <div className="flex items-center justify-between"><h3 className="text-sm font-semibold">当前任务</h3><span className="text-xs text-slate-500">最近快照 · 已准入 {node?.admitted ?? "—"}</span></div>
        {active.length ? <div className="grid gap-3 xl:grid-cols-2">{active.map(j => <LocalRenderJob key={j.id} job={j} />)}</div> : <div className="rounded-lg border border-dashed border-slate-300 p-4 text-xs text-slate-500 dark:border-slate-700">{overview ? "当前快照没有已准入的本地渲染任务。" : "任务采样尚未就绪。"}</div>}
        {queued.length > 0 ? <details><summary className="cursor-pointer text-xs font-medium text-slate-500">展开等待队列（快照内 {queued.length} 条）</summary><div className="mt-3 grid gap-3 xl:grid-cols-2">{queued.map(j => <LocalRenderJob key={j.id} job={j} />)}</div></details> : null}
      </div>
    </div>
  </div>;
}
