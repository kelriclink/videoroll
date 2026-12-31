import { request } from "../../api.js";
import { InlineNotice, Metric, Section, SectionHeader, el } from "../../components/ui.js";
import { createRequestState } from "../../lib/requestState.js";
import { caption } from "./fields.js";

const seconds = n => Number.isFinite(n) ? `${(n / 1000).toFixed(2)}s` : "—";
const card = (...children) => el("div", { className: "asr-card vr-stack" }, children);
function poolView(pool) {
  const label = pool.engine === "openvino" ? "OpenVINO / VAD" : pool.engine === "cuda-whisper" ? "CUDA Whisper / CTranslate2" : pool.engine;
  const state = !pool.configured ? "未配置" : pool.running ? "执行中" : pool.queued ? "等待资源" : "空闲";
  return card(el("div", { className: "vr-between" }, el("strong", {}, label), el("span", { className: "vr-chip" }, state)),
    caption(`最近模型 ${pool.last_model || "未加载"} · 设备 ${pool.last_device || "—"} · 并发 ${pool.running ?? "—"}/${pool.max_concurrency ?? "—"} · 可用槽 ${pool.available_slots ?? "—"}`),
    el("div", { className: "asr-metrics" }, [["等待", pool.queued], ["执行", pool.running], ["成功", pool.completed], ["失败", pool.failed], ["取消", pool.canceled],
      ["平均执行", pool.completed ? seconds(pool.mean_ms) : "—"], ["最近准入等待", seconds(pool.last_queue_wait_ms)], ["累计准入等待", seconds(pool.total_queue_wait_ms)], ["准入延期", pool.admission_expired]]
      .map(([label, value]) => Metric({ label, value: value ?? "—" }))),
    pool.residents == null ? caption("常驻会话正在更新") : pool.residents.length ? pool.residents.map(r => caption(`${r.model || r.kind} · ${r.device} · PID ${r.pid ?? "—"} · 空闲 ${r.idle_seconds}s`))
      : caption(pool.running ? "推理会话执行中" : "无空闲常驻会话"));
}

function details({ cuda_runtime: c, cuda_adaptive: a, cuda_overlap: o, cuda_idle_seconds: idle, assignments, backends, ...data }) {
  return el("div", { className: "vr-stack" },
    caption(`PID ${data.pid ?? "—"} · 运行 ${Math.floor((data.uptime_seconds ?? 0) / 60)} 分钟 · 请求容量 ${data.max_inflight ?? "—"}（含等待） · ${data.auto_balance ? "支持自动分配" : "显式后端"}`),
    el("div", { className: "asr-grid" }, backends?.map(poolView)),
    o && card(`V100 并行准入：${o.enabled ? "实验模式" : "独占模式"}`, caption(`规划预算（非硬分区）：ASR ${o.asr_mib} · Demucs ${o.demucs_mib} · VoxCPM2 ${o.voxcpm_mib} · 安全余量 ${o.reserve_mib} MiB`)),
    idle > 0 && caption(`CUDA 模型空闲保留 ${idle}s`),
    a && card(`ASR 自适应突发：${a.enabled ? "实验模式" : "关闭"}`,
      caption(`每组最多 ${a.max_windows} 个窗口 · 软预算 ${seconds(a.budget_ms)} · 安全边界等待 ${seconds(a.drain_ms)} · 配音冷却 ${seconds(a.cooldown_ms)}`),
      caption(`请求 ${a.requested} · 独占成功 ${a.granted} · 回退并行 ${a.fallback} · 其他 ${a.other} · 剩余冷却 ${seconds(a.cooldown_remaining_ms)}`)),
    c && card(`CTranslate2 实时推理状态 · ${c.busy ? "推理忙碌" : c.loaded ? "模型常驻" : c.resident ? "GPU 权重已卸载" : "模型未加载"}`,
      caption(`模型 ${c.model || "—"} · ${c.device || "CUDA"} · ${c.compute_type || "—"} · 活动批次 ${c.active_batches ?? "—"} · 排队批次 ${c.queued_batches ?? "—"} · Workers ${c.workers ?? "—"}`),
      caption(`最近批量 ${c.last_batch_size ?? "—"} · 自适应目标 ${c.adaptive_batch_size ?? "—"} · OOM 回退 ${c.last_oom_retries ?? "—"} · 检查点命中 ${c.last_batch_checkpoint_hits ?? "—"} / 写入 ${c.last_batch_checkpoint_writes ?? "—"} · Encoder 复用 ${c.last_encoder_retry?.batches ?? "—"} 批`),
      caption(`GPU 等待 ${seconds(c.last_gpu_wait_ms)} · 模型加载 ${seconds(c.last_model_load_ms)} · 推理 ${seconds(c.last_inference_ms)} · VAD ${seconds(c.last_vad_ms)}`),
      caption(`最近窗口 ${c.last_audio_seconds ?? "—"}s / ${seconds(c.last_latency_ms)} · 字幕段 ${c.last_segments ?? "—"} · VAD 片段 ${c.last_vad_segments ?? "—"}`),
      caption(`语言 ${c.last_language || "—"} · 置信度 ${c.last_language_probability?.toFixed?.(3) ?? "—"} · 低置信度重试区间 ${c.last_retry_regions ?? "—"}`)),
    assignments?.length > 0 && card("当前视频设备分配", assignments.map(row => caption(row.task_id?.slice(0, 8), ` · ${row.engine} · ${row.mode === "auto-local" ? "自动" : "指定"} · ${row.reason}`))),
    caption("统计自管理进程启动起累计，含 ASR 窗口和 VAD 请求；平均耗时含模型准备与推理，不含管理队列等待。"));
}

export function runtimePanel(signal) {
  const state = createRequestState(null, { signal });
  const status = el("span", { className: "vr-chip" }, "读取中…");
  const body = el("div"), notice = el("div", { hidden: true });
  const node = Section({ className: "vr-stack", children: [SectionHeader({ title: "统一 ASR 推理管理进程", description: "Rust 子进程 · 本机 Unix Socket · 每 3 秒刷新，不启动模型", actions: status }), notice, body] });
  async function poll() {
    if (state.state.loading) return;
    const next = await state.run(async signal => {
      const data = await request("/subtitle/asr/runtime", { signal });
      if (data?.state === "online" && (!Array.isArray(data.backends) || data.backends.some(pool => !pool?.engine ||
        (pool.residents != null && !Array.isArray(pool.residents))) || (data.assignments != null && !Array.isArray(data.assignments)))) {
        throw new Error("ASR 运行状态响应不完整");
      }
      return data;
    });
    if (!next || signal.aborted) return;
    const { data, error } = next;
    notice.hidden = !error;
    if (error) {
      status.textContent = "状态不可用";
      notice.replaceChildren(InlineNotice({ tone: "warning", title: data ? "保留上次运行状态" : "运行状态读取失败", children: error.message }));
      return;
    }
    const online = data?.state === "online";
    status.textContent = online ? "在线" : "离线";
    body.replaceChildren(online ? details(data) : caption("管理进程未启动或当前版本尚未提供运行状态。"));
  }
  void poll();
  const timer = setInterval(poll, 3000);
  return { node, dispose: () => clearInterval(timer) };
}
