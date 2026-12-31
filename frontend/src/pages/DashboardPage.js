import { dashboardApi, systemOverview, systemResources, tasksApi } from "../api.js";
import BilibiliDiscoveryView from "../components/BilibiliDiscoveryView.js";
import StatusBadge from "../components/StatusBadge.js";
import {
  Button, ButtonLink, EmptyState, InlineNotice, Link, Metric, PageHeader,
  Section, SectionHeader, TechnicalDetails, el, pageStyles,
} from "../components/ui.js";
import { createRequestState, loadSlices } from "../lib/requestState.js";
import { subtitleProgress } from "../lib/subtitleProgress.js";
import { presentTaskError } from "../lib/taskPresentation.js";

const stages = new Map([
  ["download", "下载"], ["subtitle", "字幕 / ASR"], ["dubbing", "中文配音"], ["render", "P1 / P2 渲染"], ["publish", "投稿"],
]);
const cudaReasons = new Map([
  ["cuda_compute_ok", "实际张量计算通过"], ["cuda_compute_failed", "张量计算失败"],
  ["device_nodes_missing", "NVIDIA 设备节点缺失"], ["nvml_unavailable", "驱动查询失败"],
  ["probe_runtime_missing", "探测运行环境缺失"], ["probe_not_available", "未安装或未运行探测服务"],
  ["probe_stale", "探测已过期（可能正在计算）"], ["invalid_probe", "探测记录无效"],
]);

const taskPath = id => `/tasks/${encodeURIComponent(id)}`;
const caption = (...children) => el("div", { className: "vr-caption" }, children);
const detailLink = (to, children) => Link({ to, children });
function formatDate(value) {
  if (!value) return "—";
  const date = new Date(value);
  return Number.isFinite(date.getTime()) ? date.toLocaleString() : "—";
}

function formatBytes(value) {
  if (!Number.isFinite(value) || value < 0) return "—";
  const units = ["B", "KB", "MB", "GB", "TB"];
  let unit = 0;
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024;
    unit++;
  }
  return `${value.toFixed(value >= 100 || !unit ? 0 : 1)} ${units[unit]}`;
}

function usage(resource) {
  return `${formatBytes(resource.used_bytes)} / ${formatBytes(resource.total_bytes)}`;
}

function overviewPanel(overview, error) {
  const counts = overview?.counts;
  const snapshot = overview ? `数据库快照 · ${formatDate(overview.sampled_at)}` : "正在读取全局状态";
  const queue = overview ? (overview.paused ? "队列已暂停" : "队列运行中") : "状态未知";
  return Section({ className: "vr-stack", children: [
    SectionHeader({ title: "生产总览", description: snapshot, actions: el("span", { className: "vr-chip" }, queue) }),
    error && InlineNotice({ tone: "warning", children: `全局状态刷新失败：${error.message}。${overview ? "显示上次成功数据。" : "暂无可用数据。"}` }),
    el("div", { className: "dash-metrics" },
      Metric({ label: "正在制作", value: counts?.active ?? "—", detail: "当前工作流及未完成任务", tone: "info" }),
      Metric({ label: "需要处理", value: counts?.attention ?? "—", tone: counts?.attention ? "danger" : "neutral",
        detail: counts ? `Rust 任务 ${counts.native_attention ?? "—"} · 含历史记录` : "失败或未知回执" }),
      Metric({ label: "已停止", value: counts?.stopped ?? "—", detail: "暂停 / 取消" }),
      Metric({ label: "服务器今日完成", value: counts?.today_completed ?? "—", tone: "success" }),
      Metric({ label: "累计已发布", value: counts?.published ?? "—", tone: "success" })),
    el("div", { className: "dash-stages" }, [...stages].map(([key, label]) => {
      const row = overview?.stages?.find(stage => stage.stage === key);
      const empty = overview ? 0 : "—";
      return Link({ to: "/queue/render", className: "dash-card dash-stage", children: [
        el("strong", {}, label),
        el("div", { className: "vr-caption" }, el("strong", {}, row?.running ?? empty), ` 执行 / ${overview?.capacities?.[key] ?? "—"} 槽`),
        caption(`等待 ${row?.pending ?? empty} · 外部 ${row?.awaiting ?? empty}`),
      ] });
    })),
    overview?.gpu_deferred > 0 && InlineNotice({ tone: "warning",
      children: `${overview.gpu_deferred} 个当前任务曾因 GPU 准入不足被延后，等待资源释放。最近记录：${formatDate(overview.gpu_deferred_at)}。` }),
  ] });
}

function progressBar(label, percent, warning = false) {
  const value = Number.isFinite(percent) ? Math.min(100, Math.max(0, percent)) : 0;
  return el("progress", { max: 100, value, "aria-label": label, className: warning ? "dash-high" : "" });
}

function meter(label, percent, detail) {
  return el("div", { className: "dash-card" },
    el("div", { className: "vr-between vr-caption" }, label, el("code", {}, Number.isFinite(percent) ? `${percent.toFixed(1)}%` : "—")),
    progressBar(label, percent, percent >= 90), el("div", {}, detail));
}

function gpuCard(gpu) {
  const known = Number.isFinite(gpu.used_mib) && gpu.total_mib > 0;
  return el("div", { className: "dash-card dash-gpu" }, gpu.name,
    meter("CUDA 显存", known ? gpu.used_mib / gpu.total_mib * 100 : null, known ? `${gpu.used_mib} / ${gpu.total_mib} MiB` : "未知"),
    caption(`GPU ${gpu.percent ?? "—"}% · ${gpu.temperature_c ?? "—"}°C · ${gpu.power_w ?? "—"} W`));
}

function resourcePanel(resources, worker) {
  const { cpu, memory, nvidia_gpu: nvidia, intel_gpu: intel, cuda_readiness: cuda, disks } = resources ?? {};
  const online = worker?.online === true ? "在线" : worker?.online === false ? "离线" : "未知";
  const ready = cuda?.ready === true ? "正常" : cuda?.ready === false ? "异常，等待自动恢复" : "未知";
  return Section({ className: "vr-stack", children: [
    SectionHeader({ title: "本机资源与模型运行", actions: detailLink("/render", "渲染节点 →"),
      description: `${resources ? `采样 ${formatDate(resources.sampled_at)}` : "采样未就绪"} · GPU 数据来源为驱动` }),
    cuda && el("div", { className: "dash-card vr-actions" }, `CUDA 计算就绪：${ready}`,
      caption(cudaReasons.get(cuda.reason) ?? cuda.reason),
      cuda.sampled_at_unix > 0 && caption(`最近探测：${formatDate(cuda.sampled_at_unix * 1000)}`)),
    el("div", { className: "dash-resources" },
      meter("CPU", cpu?.percent, cpu ? `${cpu.cores} 逻辑核心` : "不可用"),
      meter("系统内存", memory?.percent, memory ? usage(memory) : "不可用"),
      nvidia?.devices?.map(gpuCard),
      intel && meter(intel.model_name ?? "Intel 渲染 GPU", intel.usage_percent, intel.detail ?? intel.render_device ?? "不可用"),
      disks?.map((disk, index) => disk && meter(index ? "媒体存储" : "系统盘", disk.percent, usage(disk)))),
    el("div", { className: "vr-actions" },
      el("span", { className: "vr-chip" }, `Rust Worker：${online} · ${worker?.worker_slots ?? "—"} 执行槽`),
      nvidia?.processes?.map(process => el("span", { className: "vr-chip" }, `${process.role} · ${process.used_mib} MiB`))),
  ] });
}

function failedTask(task) {
  const error = presentTaskError(task.error_message, task.error_code);
  const title = task.display_title?.trim() || task.source_url?.trim() || `任务 ${task.id.slice(0, 8)}`;
  const to = taskPath(task.id);
  return el("div", { className: "dash-row vr-stack" },
    el("div", { className: "vr-between" },
      el("div", {}, Link({ to, className: "vr-title-link", children: title }),
        el("p", { className: "vr-error" }, error?.title ?? "任务需要处理"),
        error?.detail && el("p", {}, error.detail), error?.actionHint && caption(error.actionHint)),
      ButtonLink({ to, children: "处理" })),
    task.error_message && TechnicalDetails({ "data-task": task.id, children: el("pre", {}, task.error_message) }));
}

function pipelineJob(job) {
  const { stage, asr_assignment: asr, render_progress: render, dubbing_progress: dubbing, download_progress: download } = job;
  const progress = { render: render?.progress, subtitle: job.subtitle_progress, download: download?.progress,
    publish: job.publish_progress, dubbing: dubbing?.progress }[stage];
  const eta = stage === "download" ? download?.eta_seconds : stage === "render" ? render?.eta_seconds : null;
  const status = job.state === "pending" ? "排队中" : job.state === "awaiting" ? "外部执行"
    : render?.operation === "waiting_hardware_render" ? "等待编码器" : "执行中";
  const subtitle = subtitleProgress(job);
  const meta = [stages.get(stage) ?? stage, [asr?.engine, asr?.model].filter(Boolean).join(" "), dubbing?.stage,
    Number.isFinite(render?.fps) && render.fps > 0 && `${render.fps.toFixed(1)} FPS`,
    Number.isFinite(render?.speed) && render.speed > 0 && `${render.speed.toFixed(2)}×`,
    Number.isFinite(eta) && eta >= 0 && `剩余约 ${Math.ceil(eta / 60)} 分钟`,
    stage === "download" && Number.isFinite(download?.speed) && `${formatBytes(download.speed)}/s`, formatDate(job.updated_at)];
  return Link({ to: taskPath(job.task_id), className: "dash-card dash-job", children: [
    el("div", { className: "vr-between" }, el("div", { className: "vr-truncate", title: job.title }, job.title), el("span", { className: "vr-chip" }, status)),
    el("div", { className: "vr-actions vr-caption" }, meta.filter(Boolean).map(text => el("span", {}, text))),
    subtitle && caption(subtitle),
    Number.isFinite(progress) && el("div", { className: "vr-actions vr-caption" }, progressBar(job.title, progress), `${Math.round(progress)}%`),
    job.error ? el("div", { className: "vr-clamp dash-job-error" }, job.error === "GPU not ready" ? "等待 GPU 显存准入（不消耗重试）" : job.error)
      : dubbing?.message && el("div", { className: "vr-truncate vr-caption" }, dubbing.message),
  ] });
}

function videoRow({ task, final_asset: asset }) {
  const title = task.display_title?.trim() || asset.storage_key?.split("/").at(-1) || asset.storage_key || "视频成品";
  const to = taskPath(task.id);
  return el("div", { className: "dash-row vr-between" },
    el("div", {}, Link({ to, className: "vr-title-link vr-truncate", children: title }),
      el("p", { className: "vr-caption vr-actions" }, StatusBadge({ status: task.status, compact: true }), formatDate(asset.created_at))),
    el("div", { className: "vr-actions" },
      ButtonLink({ size: "xs", href: tasksApi.assetDownloadUrl(task.id, asset.id), children: "下载" }),
      ButtonLink({ size: "xs", to, children: "详情" })));
}

function systemAlerts(alerts, memory) {
  const percent = Number(memory?.percent);
  if (!alerts.length && !(percent >= 90)) return caption("系统未报告需要处理的告警。");
  return Section({ className: "vr-stack", children: [
    SectionHeader({ title: "系统提醒", description: "只在存在需要关注的系统状态时显示。", actions: detailLink("/operations", "进入运维") }),
    percent >= 90 && InlineNotice({ tone: "warning", children: `内存占用较高：${percent.toFixed(1)}%（${usage(memory)}）` }),
    alerts.slice(0, 4).map(alert => InlineNotice({ title: alert.title, tone: alert.severity === "critical" ? "danger" : "warning",
      children: alert.message || "检测到需要处理的系统告警。" })),
  ] });
}

/** 参考页面：路由器为每次挂载提供独立 root 和 signal。视图构造函数不持有
 * 页面状态；不要因资源帧刷新整页，否则会丢掉展开的错误详情和 B 站按钮焦点。 */
export default function DashboardPage({ root, signal, realtime }) {
  pageStyles(new URL("./DashboardPage.css", import.meta.url), { signal });
  // 工作台的跨页链接用 Link。筛选页若已自行更新视图，则可从上下文取 navigate：
  // await navigate("/tasks?status=FAILED", { replace: true, shallow: true }); // 仅同路径不重挂
  const overview = createRequestState(null, { signal });
  const extras = createRequestState(null, { signal });
  let resources = null;
  let alerts = [];
  let videos = null;
  let failedSignature;
  const summary = el("div");
  const resource = el("div");
  const warnings = el("div", { hidden: true });
  const failures = el("div", { hidden: true });
  const jobs = el("div");
  const recent = el("div");
  const notices = el("div");
  const refresh = Button({ children: "刷新", onClick: reload });
  root.classList.add("dash");
  root.append(
    PageHeader({ title: "工作台", description: "全局生产流水线、实时资源与 Agent 活动，集中掌握任务进度。", actions: [
      refresh, ButtonLink({ to: "/tasks", children: "全部任务" }), ButtonLink({ to: "/tasks/new", tone: "primary", children: "新建任务" }),
    ] }),
    warnings, summary, resource, failures,
    Section({ className: "vr-stack", children: [
      SectionHeader({ title: "正在制作", description: "这里只展示业务阶段；执行器、批次和 Agent 细节放到工作流诊断。", actions: detailLink("/queue/render", "查看处理队列") }), jobs,
    ] }),
    Section({ className: "vr-stack", children: [
      SectionHeader({ title: "最近视频成品", description: "可进入任务详情继续发布、下载或加入播控。", actions: detailLink("/videos", "管理全部") }), recent,
    ] }),
    BilibiliDiscoveryView({ compact: true, signal }), notices);

  let lastWorker;
  let lastSample;
  let lastAlerts;
  function showResources() {
    const worker = overview.state.data?.local_render;
    const workerKey = `${worker?.online}:${worker?.worker_slots}`;
    if (workerKey !== lastWorker || lastSample !== resources) {
      resource.replaceChildren(resourcePanel(resources, worker));
      lastWorker = workerKey;
    }
    if (lastAlerts !== alerts || lastSample !== resources) {
      notices.replaceChildren(systemAlerts(alerts, resources?.memory));
      lastAlerts = alerts;
    }
    lastSample = resources;
  }

  // HTTP 与实时帧共享资源快照；迟到的旧采样不能覆盖已展示的新采样。
  function updateSample(next) {
    if (!next || Date.parse(next.sampled_at) < Date.parse(resources?.sampled_at)) return;
    resources = next;
  }

  function showOverview({ data, error, loading }) {
    if (loading) return;
    summary.replaceChildren(overviewPanel(data, error));
    const active = data?.jobs ?? [];
    jobs.replaceChildren(active.length ? el("div", { className: "dash-jobs" }, active.slice(0, 12).map(pipelineJob))
      : EmptyState({ children: data ? "当前没有活动队列。" : "等待数据库快照…" }));
    const tasks = data?.attention_tasks ?? [];
    // 总数或时间变化时，保留已展开的技术详情。
    const signature = JSON.stringify(tasks.map(t => [t.id, t.display_title, t.source_url, t.error_code, t.error_message]));
    if (signature !== failedSignature) {
      failedSignature = signature;
      failures.hidden = !tasks.length;
      failures.replaceChildren(Section({ children: [
        SectionHeader({ title: "需要处理", description: "优先显示会阻断生产流程的失败任务。", actions: detailLink("/tasks?status=FAILED", "查看全部") }),
        tasks.map(failedTask),
      ] }));
    }
    showResources();
  }

  function showExtras({ data, loading }) {
    if (loading) return;
    // 轮询错误用页内提示而非反复 toast；只替换成功分片，失败项继续显示上次值。
    // 用户触发的写操作则用页面上下文中的 feedback.confirm / feedback.toast。
    const errors = [];
    if (data) {
      const { core, optional } = data;
      if (core.ok) videos = core.value;
      else errors.push(core.error.message);
      if (optional.alerts.ok) alerts = optional.alerts.value;
      else errors.push("系统告警暂时不可用");
      if (optional.resources.ok) updateSample(optional.resources.value);
      else errors.push("主机资源采样暂时不可用");
    }
    warnings.hidden = !errors.length;
    if (errors.length) warnings.replaceChildren(InlineNotice({ title: "工作台部分数据未能刷新", tone: "warning", children: [
      "已保留成功加载的数据。", TechnicalDetails({ children: el("pre", {}, errors.join("\n")) }),
    ] }));
    if (videos?.length) recent.replaceChildren(...videos.map(videoRow));
    else recent.replaceChildren(EmptyState({ children: videos ? "暂无视频成品。" : data ? "视频成品暂时不可用。" : "加载中…" }));
    showResources();
  }

  // 每组至多一个在途请求。createRequestState 将页面 signal 传递给本次读取；
  // loadSlices 并发收集成功与失败，避免可选接口失败拖垮工作台。
  function loadOverview() {
    if (!overview.state.loading) return overview.run(signal => systemOverview({ signal }));
  }
  function loadExtras() {
    if (!extras.state.loading) return extras.run(signal => loadSlices(() => dashboardApi.videos({ signal }), {
      alerts: () => dashboardApi.alerts({ signal }), resources: () => systemResources({ signal }),
    }));
  }
  function reload() {
    loadOverview();
    loadExtras();
  }
  overview.subscribe(showOverview);
  extras.subscribe(showExtras);
  reload();
  // 仅订阅 resources。普通资源帧直接更新视图，不重复查聚合；重连才重取快照。
  realtime.subscribe(["resources"], event => {
    if (event.name !== "system.resources.sample") return;
    updateSample(event.data);
    showResources();
  }, reload, { signal });
  const overviewTimer = setInterval(loadOverview, 5_000);
  const extrasTimer = setInterval(loadExtras, 30_000);
  // 在途请求和订阅由 signal 自动释放；原生定时器需手工回收。
  return () => {
    clearInterval(overviewTimer);
    clearInterval(extrasTimer);
  };
}
