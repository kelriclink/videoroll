import { subtitleApi } from "../../api.js";
import { Input, Select, el } from "../../components/ui.js";
import { ModelChoiceSelect } from "../../components/ModelChoiceSelect.js";
import { TranslationStyleOptions } from "../../components/TranslationStyleOptions.js";
import { normalizeYouTubeSubtitleMode } from "../../lib/youtubeSubtitles.js";
import { jobStatusLabel } from "../../lib/executionPresentation.js";
import { subtitleProgress } from "../../lib/subtitleProgress.js";
import { action, actions, blocked, caption, card, check, date, failure, field, grid, option, progress, rows, section, select, stack } from "./ui.js";
import { quality } from "./quality.js";
import { dubbing } from "./dubbing.js";

const engines = [["auto", "自动（后端默认）"], "mock", ["openvino", "OpenVINO · Intel Arc"], ["cuda-whisper", "CUDA Whisper · NVIDIA"],
  ["auto-local", "本地自动负载均衡"], ["external-whisper", "在线 Whisper"], ["groq-whisper", "GroqCloud"], ["cloudflare-workers-ai", "Cloudflare Workers AI"]];
const remote = { "groq-whisper": ["whisper-large-v3-turbo", "whisper-large-v3"], "cloudflare-workers-ai": ["@cf/openai/whisper-large-v3-turbo"] };
const checkbox = () => Input({ type: "checkbox" });

export function subtitle(c, panel) {
  const { data: d, id, signal, watch } = c;
  const fields = {
    srt: checkbox(), ass: checkbox(), burn_in: checkbox(), soft_sub: checkbox(), use_intel_gpu: checkbox(),
    video_codec: select([["av1", "AV1 · 体积更小"], ["h264", "H.264 · 兼容性更好"]]),
    video_preset: Input({ placeholder: "后端默认" }), video_crf: Input({ placeholder: "默认质量", inputmode: "numeric" }),
    asr_engine: select(engines), asr_language: Input({ placeholder: "auto / zh / en" }), asr_model: Select({ children: [] }),
    youtube_subtitle_mode: select([["off", "关闭，直接识别语音"], ["target", "优先目标语言字幕"], ["auto_source", "优先自动生成原语言字幕"]]),
    translate_enabled: checkbox(), bilingual: checkbox(), target_lang: Input(), translate_enable_summary: checkbox(),
    translate_provider: select(["mock", "noop", ["openai", "OpenAI"], ["index_translate", "Index-Translate 免费 API"]]),
    translate_style: Select({ children: TranslationStyleOptions() }), translate_parallelism: select([["", "跟随全局设置"], ...Array.from({ length: 8 }, (_, i) => [i + 1, `${i + 1} 路`])]),
  };
  for (const [key, input] of Object.entries(fields)) input.name = key;
  const models = stack(), warning = caption(), reason = caption(), jobs = stack(), sourceHint = caption();
  const advanced = stack(models, actions(check("生成摘要", fields.translate_enable_summary), field("翻译并行度", fields.translate_parallelism)), warning);
  const submit = action(c, "提交字幕任务", () => c.submitSubtitle(false), { tone: "primary" });
  const resume = action(c, "从失败处继续", () => c.submitSubtitle(true), { title: "沿用失败作业的完整配置和自动投稿等后续流程，不采用当前表单。" });
  const settings = el("fieldset", { className: "vr-stack" },
    actions(check("SRT", fields.srt), check("ASS", fields.ass), check("烧录硬字幕", fields.burn_in), check("封装软字幕", fields.soft_sub), check("使用 Intel GPU", fields.use_intel_gpu)),
    grid(field("视频编码", fields.video_codec), field("编码预设", fields.video_preset), field("质量参数 CRF", fields.video_crf)),
    el("h3", {}, "语音识别"), grid(field("识别引擎", fields.asr_engine), field("识别语言", fields.asr_language), field("语音模型", fields.asr_model), field("YouTube 字幕", fields.youtube_subtitle_mode)),
    sourceHint, el("h3", {}, "字幕翻译"), actions(check("启用翻译", fields.translate_enabled), check("双语字幕", fields.bilingual)),
    grid(field("翻译服务", fields.translate_provider), field("目标语言", fields.target_lang), field("翻译风格", fields.translate_style)), advanced);
  panel.append(section("字幕与渲染", [settings, reason, actions(submit, resume)]), section("字幕作业", jobs));
  dubbing(c, panel);
  quality(c, panel);
  let providerId = "", modelId = "", revision = 0, initialized = false;
  function change() { revision++; c.mark("subtitle", true); }
  function syncAdvanced() {
    const intel = fields.use_intel_gpu.checked;
    const av1 = fields.video_codec.value === "av1";
    fields.video_crf.placeholder = intel ? `Intel QP 默认 ${av1 ? 24 : 23}` : `默认 ${av1 ? 24 : 18}`;
    fields.video_preset.placeholder = intel ? "驱动默认" : av1 ? "默认 4（0–13）" : "默认 veryfast";
    sourceHint.textContent = { off: "直接识别语音，按需翻译。", target: "目标语言字幕可用时直接复用并跳过翻译，否则回退到语音识别。",
      auto_source: "优先获取自动生成的原语言字幕并按需翻译，不可用时回退到语音识别。" }[fields.youtube_subtitle_mode.value] ?? "";
    advanced.hidden = fields.translate_provider.value !== "openai";
    warning.textContent = fields.translate_enabled.checked && d.translation?.openai_api_key_set === false ? "尚未设置 OpenAI 密钥，请核对翻译设置。" : "";
  }
  function syncModels(value) {
    const input = fields.asr_model;
    const choices = remote[fields.asr_engine.value];
    input.replaceChildren(option("", "使用环境默认"), ...(choices ? choices.map(key => option(key)) : d.models.map(item => option(item.path, item.name))));
    if (value && ![...input.options].some(item => item.value === value)) input.append(option(value, `${value}（已配置）`));
    input.value = value || "";
  }
  settings.addEventListener("input", change);
  settings.addEventListener("change", event => {
    if (event.target === fields.asr_engine) syncModels("");
    syncAdvanced();
    change();
  });
  watch("profile models providers translation", changes => {
    const p = d.profile;
    const init = p && !initialized;
    if (init) {
      initialized = true;
      const config = { ...p, srt: (p.formats ?? ["srt"]).includes("srt"), ass: p.formats?.includes("ass"),
        video_codec: (p.video_codec || "av1").toLowerCase(), asr_language: p.asr_language || "auto", asr_engine: p.asr_engine || "auto",
        target_lang: p.target_lang || "zh", translate_style: p.translate_style || "口语自然", translate_provider: p.translate_provider || "openai",
        youtube_subtitle_mode: normalizeYouTubeSubtitleMode(p.youtube_subtitle_mode, p.prefer_youtube_subtitles), translate_parallelism: "" };
      for (const [key, input] of Object.entries(fields)) {
        if (input.type === "checkbox") input.checked = Boolean(config[key]);
        else if (key !== "asr_model") {
          const value = String(config[key] ?? "");
          if (input instanceof HTMLSelectElement && value && ![...input.options].some(item => item.value === value)) input.append(option(value));
          input.value = value;
        }
      }
      providerId = p.translate_model_provider_id === "legacy" ? "" : p.translate_model_provider_id || "";
      modelId = p.translate_model_id || "";
    }
    if (init || changes.has("models")) syncModels(init ? p.asr_model?.trim() : fields.asr_model.value);
    if (init || changes.has("providers")) models.replaceChildren(ModelChoiceSelect({ providers: d.providers, providerId, modelId,
      onChange: (provider, model) => { providerId = provider; modelId = model; change(); } }));
    syncAdvanced();
  });
  function payload() {
    const { srt, ass, ...body } = Object.fromEntries(Object.entries(fields).map(([key, node]) => [key, node.type === "checkbox" ? node.checked : node.value.trim()]));
    const formats = [srt && "srt", ass && "ass"].filter(Boolean);
    if (!formats.length) throw new Error("请至少选择一种字幕格式");
    const crf = body.video_crf ? Number(body.video_crf) : null;
    if (crf !== null && !Number.isSafeInteger(crf)) throw new Error("视频质量参数必须是整数");
    const openai = body.translate_provider === "openai";
    return { ...body, formats, resume: false, ass_style: "clean_white", video_preset: body.video_preset || null, video_crf: crf,
      asr_model: body.asr_model || null, prefer_youtube_subtitles: body.youtube_subtitle_mode !== "off",
      translate_model_provider_id: providerId, translate_model_id: modelId,
      translate_enable_summary: openai ? body.translate_enable_summary : null,
      translate_parallelism: openai && body.translate_parallelism ? Number(body.translate_parallelism) : null };
  }
  function unavailable(resuming) {
    if (d.task?.status === "PUBLISHED") return "任务已发布；如需重新生成字幕，请创建新任务。";
    if (d.task?.status === "CANCELED") return "请先恢复任务。";
    if (!c.available("assets") || !c.available("subtitles")) return "请先读取资产和字幕作业。";
    if (!resuming && !c.available("profile")) return "请先读取自动处理配置。";
    if (!c.assets("video_raw").length && !c.youtube()) return "请先上传原视频。";
    return "";
  }
  c.submitSubtitle = resuming => c.write(resuming ? "已继续字幕任务" : "已提交字幕任务", async () => {
    const why = unavailable(resuming);
    if (why) throw new Error(why);
    const rev = revision;
    const body = resuming ? null : payload();
    if (!c.assets("video_raw").length) await c.downloadSource();
    signal.throwIfAborted();
    if (!c.ready() || unavailable(resuming)) throw new Error("任务状态已变化，未提交字幕作业");
    const result = resuming ? await subtitleApi.resume(id, { signal }) : await subtitleApi.submit(id, body, { signal });
    if (!resuming && revision === rev) c.mark("subtitle", false);
    await c.refresh();
    return result.job_id;
  });
  watch("task assets profile subtitles errors", () => {
    settings.disabled = !initialized;
    reason.textContent = unavailable(false) || (!c.assets("video_raw").length ? "提交时会先下载 YouTube 源视频。" : "");
    blocked(c, submit, unavailable(false));
    resume.hidden = d.task?.status !== "FAILED" && !d.subtitles.some(item => item.status === "failed");
    blocked(c, resume, unavailable(true));
  });
  const show = rows(jobs, job => card(actions(el("strong", {}, jobStatusLabel(job.status)), caption(job.id, " · ", date(job.updated_at))),
    progress("进度", job.progress), caption(subtitleProgress({ ...job, stage: "subtitle", state: job.status, subtitle_progress: job.progress })), failure(job.error_message)), "暂无字幕作业");
  watch("subtitles", () => show(d.subtitles));
}
