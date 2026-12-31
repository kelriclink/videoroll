const overlays = new Map([
  ["event-vfr", "事件缓存"], ["live-band", "实时字幕带"], ["live-full-frame", "实时全帧"],
  ["legacy-full-frame-fallback", "传统全帧（回退）"], ["cpu-libass", "CPU 烧录"], ["soft_sub", "软字幕封装"],
]);
const decoders = new Map([
  ["vaapi", "GPU 硬解"], ["cuda", "GPU 硬解"], ["software-upload", "软件解码后上传 GPU"], ["software", "软件解码"],
]);
const reasons = new Map([
  ["cache directory unavailable", "缓存目录不可用"], ["global cache budget exhausted", "全局缓存预算不足"],
  ["insufficient cache disk space", "缓存磁盘空间不足"], ["event cache build failed", "事件缓存构建失败"],
  ["event overlay failed", "事件纹理合成失败"], ["overlay unavailable", "字幕叠加不可用"],
  ["subtitle not eligible for event cache", "字幕不满足事件缓存条件"],
]);

export function RenderMetrics({ metrics }: { metrics?: Record<string, unknown> | null }) {
  if (!metrics) return null;
  const nested = metrics.render_metrics;
  const data = nested && typeof nested === "object" ? nested as Record<string, unknown> : metrics;
  const text = (key: string) => typeof data[key] === "string" ? data[key].trim() : "";
  const number = (key: string) => {
    const n = data[`subtitle_event_cache_${key}`];
    return typeof n === "number" && Number.isFinite(n) && n >= 0 ? n : null;
  };
  const mode = text("subtitle_overlay_mode"), decode = text("decode_mode");
  const path = text("pipeline") || text("backend"), encoder = text("encoder");
  const states = number("states"), textures = number("unique_textures"), ratio = number("savings_ratio");
  const bytes = number("bytes"), seconds = number("build_seconds"), height = data.subtitle_overlay_height;
  const fallback = ["gpu_fallback_reason", "subtitle_fallback_reason", "event_cache_skip_reason", "event_cache_build_fallback",
    "event_cache_overlay_fallback", "live_overlay_fallback", "cuda_overlay_fallback", "rate_control_fallback"]
    .map(text).filter(Boolean).map(reason => reasons.get(reason) ?? reason);
  if (!mode && !decode && !path && !encoder && states === null && !fallback.length) return null;
  const label = (value: string, names: Map<string, string>) => names.has(value) ? `${names.get(value)} (${value})` : value;
  const cache = [
    states !== null && `${states} 个状态`, textures !== null && `${textures} 张唯一纹理`,
    states !== null && textures !== null && states >= textures && `复用 ${states - textures} 次`,
    // Both renderers report states / output frames, NOT the fraction saved.
    ratio !== null && ratio <= 1 && `减少 ${((1 - ratio) * 100).toFixed(1)}% 栅格化帧`,
    bytes !== null && `${(bytes / 1048576).toFixed(2)} MiB`, seconds !== null && `构建 ${seconds.toFixed(2)} 秒`,
  ].filter(Boolean);
  return <div className="mt-3 space-y-1 break-words rounded-lg border border-slate-200 p-3 text-xs dark:border-slate-700">
    <div className="font-semibold">渲染路径{path && ` · ${path}`}{encoder && ` · ${encoder}`}</div>
    {decode && <div>解码：{label(decode, decoders)}</div>}
    {mode && <div>字幕合成：{label(mode, overlays)}{typeof height === "number" && height > 0 && ` · 高 ${height} px`}</div>}
    {cache.length > 0 && <div>字幕缓存：{cache.join(" · ")}</div>}
    {fallback.length > 0 && <div className="text-amber-700 dark:text-amber-300">回退原因：{fallback.join("；")}</div>}
  </div>;
}
