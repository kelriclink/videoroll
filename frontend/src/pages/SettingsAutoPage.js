import { publishApi, request, subtitleApi, translateApi } from "../api.js";
import { LocalDeviceProfiles } from "../components/LocalDeviceProfiles.js";
import { ModelChoiceSelect } from "../components/ModelChoiceSelect.js";
import { TranslationStyleOptions } from "../components/TranslationStyleOptions.js";
import { Button, InlineNotice, Link, PageHeader, Section, SectionHeader, el, pageStyles } from "../components/ui.js";
import { scopedSave } from "./settings-asr/scopedSave.js";
import { createRequestState, loadSlices } from "../lib/requestState.js";
import { createUnsavedChangesGuard } from "../lib/unsavedChanges.js";
import { normalizeYouTubeSubtitleMode } from "../lib/youtubeSubtitles.js";
import { beforeLeave } from "../router.js";
import { actions, caption, differs, engines, fields, mergeDraft, option } from "./settings-asr/fields.js";

const platforms = { bilibili: "哔哩哔哩", douyin: "抖音", xiaohongshu: "小红书", kuaishou: "快手" };
const defaults = {
  formats: ["srt", "ass"], burn_in: true, soft_sub: false, ass_style: "clean_white",
  primary_font_scale_percent: 100, secondary_font_scale_percent: 100,
  asr_engine: "auto", asr_language: "auto", asr_model: "", youtube_subtitle_mode: "target",
  translate_enabled: true, translate_provider: "openai", translate_model_provider_id: "", translate_model_id: "",
  target_lang: "zh", translate_style: "口语自然", translate_enable_summary: true, bilingual: false,
  auto_publish: true, auto_publish_platforms: [], publish_typeid_mode: "ai_summary", publish_title_prefix: "【熟肉】",
  auto_dub_p2: false, auto_dub_p2_prefix: "【熟肉/中配】", publish_translate_title: true,
  publish_use_youtube_cover: true, publish_enable_reprint: true,
};

function snapshot(profile, enabled) {
  const result = {};
  for (const [key, fallback] of Object.entries(defaults)) {
    const value = profile[key];
    result[key] = typeof fallback === "boolean" ? value === true : value ?? fallback;
  }
  result.formats = defaults.formats.filter(v => profile.formats.includes(v));
  const selected = Array.isArray(profile.auto_publish_platforms) ? profile.auto_publish_platforms : [];
  result.auto_publish_platforms = selected.filter(p => !enabled || enabled.includes(p)).sort();
  result.youtube_subtitle_mode = normalizeYouTubeSubtitleMode(profile.youtube_subtitle_mode, profile.prefer_youtube_subtitles);
  result.asr_model = result.asr_model.trim();
  if (result.translate_model_provider_id === "legacy") result.translate_model_provider_id = "";
  for (const key of ["publish_title_prefix", "auto_dub_p2_prefix"]) result[key] = result[key].trim() || defaults[key];
  result.publish_typeid_mode = result.publish_typeid_mode.toLowerCase();
  return result;
}

export function autoProfilePatch(saved, draft, enabled) {
  if (!saved) throw new Error("请先加载自动处理配置");
  const next = snapshot(draft, enabled);
  for (const key of ["primary_font_scale_percent", "secondary_font_scale_percent"]) {
    if (next[key] === "") next[key] = 100;
  }
  const patch = {};
  for (const key of Object.keys(draft)) {
    if (!Object.hasOwn(defaults, key) || !Object.hasOwn(saved, key)) throw new Error(`无法比较自动处理配置字段：${key}`);
    if (differs(saved[key], next[key])) patch[key] = next[key];
  }
  if ("youtube_subtitle_mode" in patch) patch.prefer_youtube_subtitles = next.youtube_subtitle_mode !== "off";
  if ("translate_model_provider_id" in patch) patch.translate_model_id = next.translate_model_id;
  if ("publish_title_prefix" in patch) patch.publish_title_prefix = draft.publish_title_prefix;
  return patch;
}

const grid = (...children) => el("div", { className: "auto-grid" }, children);
const panel = (title, ...children) => Section({ className: "vr-stack", children: [SectionHeader({ title }), ...children] });
const link = (to, children) => Link({ to: `/settings/${to}`, children });

export default function SettingsAutoPage({ root, signal, feedback }) {
  pageStyles(new URL("./SettingsAutoPage.css", import.meta.url), { signal });
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm });
  const state = createRequestState(null, { signal });
  let saved, draft, enabled = null, models = [], providers = [];
  let dirty = false, gpuDirty = false, busy = false;
  const form = el("fieldset", { className: "vr-stack", hidden: true });
  const notices = el("div", { className: "vr-stack" }, "正在读取自动处理配置…");
  const refresh = Button({ children: "刷新", onClick: () => load() });
  let bar = el("div", { hidden: true });
  root.classList.add("settings-auto");
  const saveBar = scopedSave(root, signal);
  const gpu = LocalDeviceProfiles({ signal, feedback, onDirty: value => {
    if (gpuDirty !== value) { gpuDirty = value; update(); }
  } });
  root.append(PageHeader({ title: "自动处理", description: "新建自动任务的处理策略：获取素材 → 字幕与翻译 → 视频生成 → 发布。", actions: refresh }),
    gpu, notices, form, bar);

  function update() {
    refresh.disabled = form.disabled = busy || state.state.loading;
    if (!saved) { guard.setEnabled(gpuDirty); return; }
    dirty = Object.keys(autoProfilePatch(saved, draft, enabled)).length > 0;
    guard.setEnabled(dirty || gpuDirty);
    const next = saveBar({ dirty, busy: form.disabled, onSave: save, cleanLabel: "自动处理主表已同步", dirtyLabel: "自动处理主表待保存",
      saveLabel: "保存自动处理主表", local: gpuDirty && "GPU 配置", locate: () => gpu.saveButton,
      onDiscard: () => { draft = structuredClone(saved); render(); },
      extraActions: Button({ tone: "warning", children: "恢复默认", disabled: form.disabled, onClick: restore }) });
    bar.replaceWith(next); bar = next;
  }
  async function restore() {
    if (!await feedback.confirm({ title: "恢复默认配置", message: "只修改自动处理草稿，清空投稿通道并保留当前翻译模型，仍需保存。独立 GPU 配置不受影响。", confirmLabel: "恢复默认", tone: "warning", signal }) || signal.aborted) return;
    draft = { ...structuredClone(defaults), translate_model_provider_id: draft.translate_model_provider_id, translate_model_id: draft.translate_model_id };
    render();
  }
  function render() {
    const { text, number, check, select, controls } = fields(draft, key => {
      if (key === "asr_engine") showModels();
      sync();
    });
    function multi(key, value, label, disabled = false) {
      return el("label", { className: "vr-actions" }, el("input", { type: "checkbox", disabled, name: key, value,
        checked: draft[key].includes(value), onChange: e => {
          draft[key] = draft[key].filter(v => v !== value);
          if (e.target.checked) draft[key].push(value);
          sync();
        } }), label);
    }
    const modelChoice = ModelChoiceSelect({ providers, providerId: draft.translate_model_provider_id, modelId: draft.translate_model_id,
      onChange: (id, model) => { draft.translate_model_provider_id = id; draft.translate_model_id = model; update(); } });
    const asr = el("div"), reuse = caption(), warning = InlineNotice({ tone: "warning", children: "AI 分区需要模型服务和摘要上下文，否则回退到平台预测或手动分区。" });
    const skipped = InlineNotice({ tone: "warning", children: "当前未选择可用通道，自动模式将跳过投稿。" });
    function showModels() {
      const extra = draft.asr_engine === "groq-whisper" ? ["whisper-large-v3-turbo", "whisper-large-v3"]
        : draft.asr_engine === "cloudflare-workers-ai" ? ["@cf/openai/whisper-large-v3-turbo"] : [];
      asr.replaceChildren(select("asr_model", "ASR 模型（可选）", [option("", "使用引擎默认模型"), ...extra, ...models.map(m => option(m.path, `${m.name} · ${m.path}`))]));
    }
    function sync() {
      modelChoice.hidden = controls.translate_enable_summary.disabled = draft.translate_provider !== "openai";
      controls.auto_dub_p2_prefix.disabled = !draft.auto_dub_p2;
      reuse.textContent = { off: "不复用字幕，直接使用 ASR。", target: "优先复用目标语字幕并跳过翻译，未命中回退到 ASR。", auto_source: "优先翻译自动生成的原语言字幕，没有时回退到 ASR。" }[draft.youtube_subtitle_mode];
      warning.hidden = draft.publish_typeid_mode !== "ai_summary" || (!modelChoice.hidden && draft.translate_enable_summary);
      skipped.hidden = !enabled || !draft.auto_publish || draft.auto_publish_platforms.some(p => enabled.includes(p));
      update();
    }
    showModels();
    form.replaceChildren(
      panel("字幕与视频", actions(multi("formats", "srt", "SRT"), multi("formats", "ass", "ASS"), check("burn_in", "硬字幕（burn-in）"), check("soft_sub", "软字幕（mkv）")),
        caption("硬字幕使用共享 GPU 调度并保留原始帧率；软字幕仅封装。字号按视频分辨率自适应，100% 为默认值。"),
        grid(number("primary_font_scale_percent", "主字幕字号（%）", 25, 300), number("secondary_font_scale_percent", "辅字幕字号（%）", 25, 300)),
        select("ass_style", "字幕样式", ["clean_white"])),
      panel("翻译", select("youtube_subtitle_mode", "YouTube 字幕复用", [option("off", "关闭，直接走 ASR"), option("target", "优先目标语言字幕"), option("auto_source", "优先自动生成原语言字幕")]), reuse,
        actions(check("translate_enabled", "启用翻译"), check("bilingual", "双语")),
        grid(text("target_lang", "目标语言"), select("translate_provider", "翻译方式", [option("openai", "模型服务"), option("index_translate", "Index-Translate 官方免费服务")])),
        modelChoice, select("translate_style", "翻译风格", TranslationStyleOptions()), check("translate_enable_summary", "在长视频批次之间保留摘要上下文"), link("translate", "管理翻译 / RAG 设置")),
      panel("ASR（语音识别）", grid(select("asr_engine", "ASR 引擎", [option("auto", "使用系统默认"), ...engines()]), text("asr_language", "识别语言", { placeholder: "auto / zh / en" })), asr,
        caption("留空时使用 ", link("asr", "ASR 设置"), " 中的默认模型；远程引擎沿用其中的服务配置。")),
      panel("投稿（多平台）", check("auto_publish", "自动投稿"), caption("只有勾选且在 ", link("publish", "投稿设置"), " 中启用的通道才接收自动投稿。"),
        actions(Object.entries(platforms).map(([id, label]) => multi("auto_publish_platforms", id, label + (!enabled ? "（未知）" : enabled.includes(id) ? "" : "（未启用）"), !enabled?.includes(id)))), skipped,
        actions(check("publish_enable_reprint", "启用转载（copyright=2）"), check("publish_use_youtube_cover", "使用 YouTube 封面")),
        select("publish_typeid_mode", "投稿分区策略", [option("ai_summary", "AI（根据字幕总结）"), option("bilibili_predict", "B站预测（标题/文件）"), option("meta", "手动（使用 meta.typeid）")]), warning,
        grid(check("publish_translate_title", "标题自动翻译"), text("publish_title_prefix", "标题前缀")),
        check("auto_dub_p2", "将中文配音加入自动处理流程（独立于自动投稿）"), text("auto_dub_p2_prefix", "双分 P 共同标题前缀（P1 / P2）", { maxlength: 30 }),
        caption("不选 B站也可配音。B站追加 P2 成功时同步更新标题，失败时保留 P1 标题。投稿前的 AI 规则见", link("review", "审核设置"), "。")));
    form.hidden = false;
    sync();
  }

  async function load() {
    const pending = state.run(signal => loadSlices(() => subtitleApi.autoProfile({ signal }), {
      models: () => subtitleApi.models({ signal }), platforms: () => publishApi.platformSettings({ signal }), providers: () => translateApi.modelProviders({ signal }),
    }));
    update();
    const result = await pending;
    if (!result || signal.aborted) return;
    notices.replaceChildren();
    try {
      const { core, optional } = result.data;
      if (!core.ok || !Array.isArray(core.value?.formats)) throw new Error(core.error?.message ?? "自动处理配置不完整");
      const map = optional.platforms.value?.platforms;
      if (map && typeof map === "object" && !Array.isArray(map)) enabled = Object.keys(platforms).filter(id => map[id] === true);
      else notices.append(InlineNotice({ tone: "warning", children: "投稿平台读取失败，保留原通道配置。" }));
      if (Array.isArray(optional.models.value)) models = optional.models.value;
      else notices.append(InlineNotice({ tone: "warning", children: "本地模型目录暂不可用。" }));
      if (Array.isArray(optional.providers.value)) providers = optional.providers.value;
      else notices.append(InlineNotice({ tone: "warning", children: "翻译服务目录暂不可用。" }));
      const next = snapshot(core.value, enabled);
      for (const key of ["ass_style", "asr_engine", "asr_language", "target_lang", "translate_provider", "translate_style", "publish_typeid_mode"]) next[key] ||= defaults[key];
      if (next.translate_model_provider_id && !providers.some(p => p.id === next.translate_model_provider_id && p.models?.some(m => m.id === next.translate_model_id))) {
        notices.append(InlineNotice({ tone: "warning", children: `目录中未找到已保存的模型 ${next.translate_model_provider_id} / ${next.translate_model_id}，未重新选择时保留原值。` }));
      }
      draft = mergeDraft(saved, draft, next, [["translate_model_provider_id", "translate_model_id"]]);
      saved = next;
      render();
    } catch (error) {
      notices.append(InlineNotice({ tone: "danger", title: "读取失败，请刷新重试", children: error.message }));
    } finally {
      notices.hidden = !notices.childElementCount;
      update();
    }
  }
  async function save() {
    if (!dirty || form.disabled || signal.aborted) return;
    try {
      if (!draft.formats.length) throw new Error("至少选择一种输出格式");
      const patch = autoProfilePatch(saved, draft, enabled);
      for (const key of ["primary_font_scale_percent", "secondary_font_scale_percent"]) {
        if (key in patch && (!Number.isInteger(patch[key]) || patch[key] < 25 || patch[key] > 300)) throw new Error("主辅字幕字号必须是 25–300 的整数百分比");
      }
      if (!Object.keys(patch).length) return;
      busy = true; update();
      await request("/subtitle/auto/profile", { method: "PUT", json: patch, signal });
      if (signal.aborted) return;
      saved = snapshot({ ...draft, ...patch }, enabled);
      draft = structuredClone(saved);
      // Rebind immediately: a failed follow-up GET must leave the new snapshot editable.
      render();
      feedback.toast({ kind: "success", title: "已保存自动处理配置" });
      await load();
    } catch (error) {
      if (!signal.aborted) feedback.toast({ kind: "error", title: "无法保存自动处理配置", message: error.message });
    } finally { busy = false; if (!signal.aborted) update(); }
  }
  void load();
  return guard.dispose;
}
