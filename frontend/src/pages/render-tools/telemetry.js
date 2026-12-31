import { el } from "../../components/ui.js";
import { caption } from "./dom.js";

export const activeStates = new Set(["claimed", "running", "uploading"]);
const labels = new Map(Object.entries({ claimed: "已分配", running: "渲染中", uploading: "回传中", succeeded: "已完成", failed: "失败",
  lost: "节点失联", canceled: "已取消", queued: "等待中", paused: "已暂停（等待恢复）" }));
export const executionLabel = state => labels.get(state) ?? "未知";
export const fps = v => Number.isFinite(v) && v > 0 ? `${v.toFixed(v >= 100 ? 0 : 1)} FPS` : "—";
export const speed = v => Number.isFinite(v) && v > 0 ? `${v.toFixed(2)}x` : "—";
export const percent = v => Number.isFinite(v) ? Math.min(100, Math.max(0, v)) : null;
export const available = worker => worker.available_slots ?? Math.max(0, worker.max_concurrency - worker.active_jobs);

export function ago(iso) {
  const seconds = Math.max(0, Math.floor((Date.now() - Date.parse(iso)) / 1000));
  if (!Number.isFinite(seconds)) return "—";
  if (seconds < 60) return `${seconds} 秒前`;
  return seconds < 3600 ? `${Math.floor(seconds / 60)} 分钟前` : `${Math.floor(seconds / 3600)} 小时前`;
}

export function duration(value) {
  if (!Number.isFinite(value) || value < 0) return "—";
  const seconds = Math.round(value);
  const h = Math.floor(seconds / 3600), m = Math.floor((seconds % 3600) / 60);
  return `${h ? `${h}:${String(m).padStart(2, "0")}` : m}:${String(seconds % 60).padStart(2, "0")}`;
}

export function telemetry(execution) {
  const m = execution.metrics ?? {};
  function num(key) {
    const value = m[key];
    const number = typeof value === "string" && value.trim() ? Number(value) : value;
    return Number.isFinite(number) ? number : null;
  }
  const progress = percent(execution.progress);
  // FFmpeg encodes during 20–90% of the coordinator's overall progress.
  const render = percent(num("render_percent") ?? (progress == null ? null : (progress - 20) / 0.7));
  const total = num("duration_seconds"), out = num("out_time_seconds"), elapsed = num("elapsed_seconds"), rate = num("speed");
  let eta = num("eta_seconds");
  if (eta == null && total != null && out != null && rate > 0.001) eta = Math.max(0, (total - out) / rate);
  if (eta == null && elapsed != null && render > 0.1 && render < 100) eta = Math.max(0, elapsed * (100 / render - 1));
  return { progress, render, fps: num("fps"), speed: rate, eta, stage: m.stage || execution.state, device: m.device_name, pipeline: m.pipeline };
}

const overlays = new Map([["event-vfr", "事件缓存"], ["live-band", "实时字幕带"], ["live-full-frame", "实时全帧"],
  ["legacy-full-frame-fallback", "传统全帧（回退）"], ["cpu-libass", "CPU 烧录"], ["soft_sub", "软字幕封装"]]);
const decoders = new Map([["vaapi", "GPU 硬解"], ["cuda", "GPU 硬解"], ["software-upload", "软件解码后上传 GPU"], ["software", "软件解码"]]);
const reasons = new Map([["cache directory unavailable", "缓存目录不可用"], ["global cache budget exhausted", "全局缓存预算不足"],
  ["insufficient cache disk space", "缓存磁盘空间不足"], ["event cache build failed", "事件缓存构建失败"],
  ["event overlay failed", "事件纹理合成失败"], ["overlay unavailable", "字幕叠加不可用"], ["subtitle not eligible for event cache", "字幕不满足事件缓存条件"]]);

export function renderMetrics(metrics) {
  const data = metrics?.render_metrics ?? metrics ?? {};
  const str = key => typeof data[key] === "string" ? data[key].trim() : "";
  const cacheValue = key => {
    const n = data[`subtitle_event_cache_${key}`];
    return Number.isFinite(n) && n >= 0 ? n : null;
  };
  const mode = str("subtitle_overlay_mode"), decode = str("decode_mode"), height = data.subtitle_overlay_height;
  const path = str("pipeline") || str("backend"), encoder = str("encoder");
  const [states, textures, ratio, bytes, seconds] = ["states", "unique_textures", "savings_ratio", "bytes", "build_seconds"].map(cacheValue);
  const fallback = ["gpu_fallback_reason", "subtitle_fallback_reason", "event_cache_skip_reason", "event_cache_build_fallback",
    "event_cache_overlay_fallback", "live_overlay_fallback", "cuda_overlay_fallback", "rate_control_fallback"]
    .map(str).filter(Boolean).map(reason => reasons.get(reason) ?? reason);
  if (!mode && !decode && !path && !encoder && states === null && !fallback.length) return [];
  const label = (value, map) => map.has(value) ? `${map.get(value)} (${value})` : value;
  const cache = [states != null && `${states} 个状态`, textures != null && `${textures} 张唯一纹理`,
    states != null && textures != null && states >= textures && `复用 ${states - textures} 次`,
    ratio != null && ratio <= 1 && `减少 ${((1 - ratio) * 100).toFixed(1)}% 栅格化帧`,
    bytes != null && `${(bytes / 1048576).toFixed(2)} MiB`, seconds != null && `构建 ${seconds.toFixed(2)} 秒`].filter(Boolean);
  return [el("div", { className: "rm-card" }, el("strong", {}, ["渲染路径", path, encoder].filter(Boolean).join(" · ")),
    decode && caption(`解码：${label(decode, decoders)}`), mode && caption(`字幕合成：${label(mode, overlays)}${height > 0 ? ` · 高 ${height} px` : ""}`),
    cache.length > 0 && caption(`字幕缓存：${cache.join(" · ")}`), fallback.length > 0 && caption(`回退原因：${fallback.join("；")}`))];
}
