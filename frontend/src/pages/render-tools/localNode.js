import { LocalDeviceProfiles } from "../../components/LocalDeviceProfiles.js";
import { Link, Metric, SectionHeader, TechnicalDetails, el } from "../../components/ui.js";
import { caption, date, keyedList, text } from "./dom.js";
import { duration, fps, percent, speed } from "./telemetry.js";

const gib = value => Number.isFinite(value) ? (value / 1073741824).toFixed(1) : "—";
const card = (...children) => el("div", { className: "rm-card vr-stack" }, children);

function meter(label, value, detail) {
  const n = percent(value);
  return el("div", {}, el("div", { className: "vr-caption vr-between" }, el("span", {}, label), el("span", {}, n == null ? "未知" : `${n.toFixed(1)}%`)),
    el("progress", { max: 100, value: n, hidden: n == null, "aria-label": label }), detail && caption(detail));
}

function localJob(job) {
  const node = Link({ to: `/tasks/${encodeURIComponent(job.task_id)}`, className: "rm-card vr-stack" });
  function update({ title, original_stage, state, render_progress: p }) {
    const waiting = p?.operation === "waiting_hardware_render", pending = state === "pending";
    const status = pending ? "队列等待" : waiting ? "等待硬件" : p ? "编码 / 封装" : "准备中";
    const stats = pending || waiting ? null : p;
    node.replaceChildren(el("div", { className: "vr-between" }, el("strong", {}, title), el("span", { className: "vr-chip" }, status)),
      caption([original_stage === "dubbing" ? "P2 · 音频封装" : "P1 · 字幕渲染", p?.operation ?? status, p?.device_id, p?.encoder].filter(Boolean).join(" · ")),
      meter("处理进度", stats?.progress), caption(`帧率 ${fps(stats?.fps)} · 速度 ${speed(stats?.speed)} · 预计剩余 ${duration(stats?.eta_seconds)} · 遥测时间 ${date(p?.observed_at)}`));
  }
  return { node, update };
}

export function admission(worker) {
  if (worker?.online === false) return { state: "offline", label: "本机离线，不计入可用容量" };
  if (worker?.online !== true) return { state: "unknown", label: "本机在线状态未知" };
  if (worker.accepting === false) return { state: "draining", label: "本机在线，已停止准入" };
  if (worker.accepting !== true) return { state: "unknown", label: "本机在线，准入未知" };
  return { state: "online", label: "本机在线，接收新任务" };
}

export function localNode(options) {
  const profiles = LocalDeviceProfiles(options);
  const badge = el("span", { className: "vr-chip" });
  const summary = caption(), slots = el("div", { className: "rm-metrics" }), devices = el("div", { className: "rm-grid" });
  const active = el("div", { className: "rm-grid" }), pending = el("div", { className: "rm-grid" });
  const running = keyedList(active, localJob), queued = keyedList(pending, localJob);
  const toggle = el("span"), empty = caption("任务采样尚未就绪。");
  const details = TechnicalDetails({ summary: toggle, children: pending, hidden: true });
  const node = el("div", { className: "rm-local vr-stack" },
    SectionHeader({ title: ["本机渲染节点 · Rust Worker ", badge], description: summary,
      actions: Link({ to: "/queue/render", children: "查看处理队列 →" }) }), slots, devices, profiles, el("h3", {}, "当前任务"), empty, active, details);
  let worker;
  function update(overview) {
    worker = overview?.local_render;
    const { state, label } = admission(worker);
    badge.dataset.state = state;
    text(badge, label);
    const reason = ["offline", "draining"].includes(state) ? "，当前不接收新任务" : "";
    text(summary, `配置 ${worker?.capacity ?? "—"} 槽${reason} · 采样 ${date(overview?.sampled_at)}`);
    slots.replaceChildren(card(Metric({ label: "已准入 / 配置上限", value: `${worker?.admitted ?? "—"} / ${worker?.capacity ?? "—"}` }),
      meter("槽位占用", worker?.capacity > 0 ? worker.admitted / worker.capacity * 100 : null)),
    card(Metric({ label: "编码或封装遥测", value: worker?.encoding ?? "—", detail: "非硬件等待的活动作业" })),
    card(Metric({ label: "等待硬件", value: worker?.hardware_waiting ?? "—", detail: "已领取但等待设备" })),
    card(Metric({ label: "队列等待", value: worker?.queued ?? "—", detail: `近一小时失败 ${worker?.failures_1h ?? "—"}` })));
    const jobs = (overview?.jobs ?? []).filter(j => j.stage === "render" && !j.external && j.state !== "awaiting");
    profiles.setJobs(overview ? jobs : undefined);
    const key = j => j.id ?? j.task_id;
    running.sync(jobs.filter(j => j.state === "running"), key);
    queued.sync(jobs.filter(j => j.state === "pending"), key);
    text(empty, overview ? "当前快照没有已准入的本地渲染任务。" : "任务采样尚未就绪。");
    empty.hidden = !!running.rows.size;
    details.hidden = !queued.rows.size;
    text(toggle, `展开等待队列（快照内 ${queued.rows.size} 条）`);
  }
  function resources(sample) {
    const { intel_gpu: intel, memory, cpu, disks, nvidia_gpu } = sample ?? {};
    devices.replaceChildren(card(el("h3", {}, `${intel?.model_name ?? "Intel GPU"} · 媒体引擎`),
      caption(`${intel ? intel.available ? "驱动采样可用" : "驱动采样不可用" : "设备信息未知"} · ${intel?.driver ?? "驱动未知"} · ${intel?.render_device ?? "设备路径未知"}`),
      meter("GPU 占用", intel?.usage_percent), intel?.engines?.map(e => meter(e.name, e.percent)), intel?.detail && caption(intel.detail)),
    card(el("h3", {}, "宿主机资源"), caption(`${cpu?.cores ?? "—"} 逻辑核心 · Worker ${worker?.worker_slots ?? "—"} 槽 · 采样 ${date(sample?.sampled_at)}`),
      meter("CPU", cpu?.percent), meter("内存", memory?.percent, `${gib(memory?.used_bytes)} / ${gib(memory?.total_bytes)} GiB`),
      disks?.filter(Boolean).slice(0, 3).map(d => meter(d.path, d.percent, `${gib(d.available_bytes)} GiB 可用`))),
    ...(nvidia_gpu?.devices ?? []).map(g => card(el("h3", {}, `${g.name} · CUDA / NVENC`), meter("GPU", g.percent),
      meter("显存", g.total_mib && g.used_mib != null ? g.used_mib / g.total_mib * 100 : null, `${g.used_mib ?? "—"} / ${g.total_mib ?? "—"} MiB`),
      caption(`温度 ${g.temperature_c ?? "—"} °C · 功耗 ${g.power_w ?? "—"} W`))));
  }
  return { node, update, resources };
}
