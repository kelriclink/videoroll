import { renderToStaticMarkup } from "react-dom/server";
import { expect, it } from "vitest";
import { RenderMetrics } from "./RenderMetrics";

it("shows actual hardware decode and texture reuse without conflating state ratio with savings", () => {
  const html = renderToStaticMarkup(<RenderMetrics metrics={{ encoder: "av1_vaapi", pipeline: "vaapi-overlay", decode_mode: "vaapi",
    subtitle_overlay_mode: "event-vfr", subtitle_overlay_height: 160, subtitle_event_cache_states: 10,
    subtitle_event_cache_unique_textures: 4, subtitle_event_cache_savings_ratio: 0.02,
    subtitle_event_cache_bytes: 1048576, subtitle_event_cache_build_seconds: 1.5 }} />);
  for (const value of ["GPU 硬解", "av1_vaapi", "vaapi-overlay", "event-vfr", "160 px", "复用 6 次", "98.0%", "1.00 MiB", "1.50 秒"]) expect(html).toContain(value);
});
it("handles historical and nested metrics, distinguishing uploads from GPU decoding", () => {
  const html = renderToStaticMarkup(<RenderMetrics metrics={{ render_metrics: { backend: "vaapi", decode_mode: "software-upload",
    subtitle_overlay_mode: "live-band", subtitle_fallback_reason: "global cache budget exhausted", gpu_fallback_reason: "<test>" } }} />);
  for (const value of ["vaapi", "软件解码后上传 GPU", "实时字幕带", "全局缓存预算不足", "&lt;test&gt;"]) expect(html).toContain(value);
  expect(html).not.toContain("GPU 硬解");
});
it("does not invent cache hits or decode for soft subtitles and missing telemetry", () => {
  const html = renderToStaticMarkup(<RenderMetrics metrics={{ subtitle_overlay_mode: "soft_sub", subtitle_event_cache_states: null }} />);
  expect(html).toContain("软字幕封装");
  expect(html).not.toMatch(/解码|复用/);
  expect(renderToStaticMarkup(<RenderMetrics metrics={{ decode_mode: {} }} />)).toBe("");
});
