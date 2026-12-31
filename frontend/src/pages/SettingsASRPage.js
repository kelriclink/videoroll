import { request } from "../api.js";
import { Button, InlineNotice, PageHeader, Section, SectionHeader, Select, SettingsSaveBar, el, pageStyles } from "../components/ui.js";
import { createRequestState, loadSlices } from "../lib/requestState.js";
import { createUnsavedChangesGuard } from "../lib/unsavedChanges.js";
import { beforeLeave } from "../router.js";
import { actions, caption, differs, engines, fields, mergeDraft, option, stack } from "./settings-asr/fields.js";
import { cudaModels, fromServer, ovModels, payload, remote, secrets, switchModel, testPayload } from "./settings-asr/form.js";
import { runtimePanel } from "./settings-asr/runtime.js";
import { modelManager } from "./settings-asr/models.js";

const grid = (...children) => el("div", { className: "asr-grid" }, children);
const base = "/subtitle/asr/settings";

function testButton(kind, label, signal, getBody) {
  const output = el("div", { hidden: true });
  const button = Button({ children: label, onClick: async () => {
    if (button.disabled || signal.aborted) return;
    button.disabled = true;
    button.textContent = "测试中…";
    output.hidden = true;
    try {
      const path = kind === "proxy" ? "/subtitle/models/proxy/test" : `/subtitle/asr/${kind}/test`;
      const res = await request(path, { signal, json: getBody() });
      if (signal.aborted) return;
      output.replaceChildren(InlineNotice({ tone: res.ok ? "success" : "danger", title: `${res.ok ? "连接成功" : "测试失败"} · ${res.elapsed_ms}ms · HTTP ${res.status_code ?? "—"}`,
        children: [kind === "proxy" ? `${res.url} · ${res.used_proxy ? "已使用代理" : "未使用代理"}` : `识别段数 ${res.segments ?? "—"}`,
          kind === "external" && ` · 最长 ${res.longest_segment_seconds ?? "—"}s / ${res.longest_segment_chars ?? "—"} 字符`,
          res.text && el("p", {}, res.text), res.error && el("p", {}, res.error)] }));
    } catch (error) {
      if (!signal.aborted) output.replaceChildren(InlineNotice({ tone: "danger", children: error.message }));
    } finally { button.disabled = false; button.textContent = label; output.hidden = false; }
  } });
  return stack(actions(button), output);
}

function environment(data) {
  const installed = value => value == null ? "未知" : value ? "已安装" : "未安装";
  return grid(...[["默认 ASR 引擎", data.asr_engine], ["CUDA Whisper 运行时", installed(data.cuda_asr_installed)],
    ["CTranslate2 模型目录", data.whisper_model_dir], ["当前模型", data.whisper_model],
    ["CUDA 设备 / 精度", `${data.whisper_device ?? "CUDA:0"} · ${data.whisper_compute_type ?? "—"}`],
    ["OpenVINO", `${installed(data.openvino_installed)} · ${data.openvino_device ?? "—"} · ${data.openvino_model ?? "—"}`],
    ["实际 CPU 线程 / Worker", `${data.whisper_cpu_threads_effective ?? "—"} / ${data.whisper_num_workers_effective ?? "—"}`],
    ["faster-whisper", installed(data.faster_whisper_installed)]].map(([label, value]) => el("div", { className: "asr-card" }, caption(label), value ?? "—")));
}

export default function SettingsASRPage({ root, signal, feedback }) {
  pageStyles(new URL("./SettingsASRPage.css", import.meta.url), { signal });
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm });
  const state = createRequestState(null, { signal });
  const runtime = runtimePanel(signal);
  const env = el("div", {}, "正在读取环境配置…"), notice = stack("正在读取 ASR 默认参数…");
  const refresh = Button({ children: "刷新", onClick: () => { void load(); void manager.load(); } });
  const form = el("fieldset", { className: "vr-stack", hidden: true });
  const picker = Select({ "aria-label": "选择本地模型目录", hidden: true });
  const manager = modelManager({ signal, feedback, onModels: rows => {
    picker.replaceChildren(option("", "选择本地模型目录…"), ...rows.map(row => option(row.path, `${row.name} · ${row.path}`)));
    picker.hidden = !rows.length;
  } });
  let saved, draft, keys = {}, keyStatus = {}, busy = false, bar = el("div", { hidden: true });
  root.classList.add("settings-asr");
  root.append(PageHeader({ title: "语音识别（ASR）", description: "管理 OpenVINO、CUDA Whisper 和在线 ASR 引擎，各自保留独立推理参数。", actions: refresh }),
    runtime.node, Section({ className: "vr-stack", children: [SectionHeader({ title: "当前配置（后端环境变量）" }), env] }), notice, form, manager.node, bar);

  function update() {
    form.disabled = refresh.disabled = busy || state.state.loading;
    if (!saved) return;
    const dirty = differs(saved, draft) || secrets.some(key => keys[key]?.trim());
    guard.setEnabled(dirty);
    const next = SettingsSaveBar({ dirty, busy: form.disabled, saveLabel: "保存默认 ASR", dirtyLabel: "有未保存的 ASR 默认配置", onSave: save,
      onDiscard: () => { draft = { ...saved }; keys = {}; render(); } });
    bar.replaceWith(next); bar = next;
  }
  function render() {
    const { select, number, check, text, set, controls } = fields(draft, (key, previous) => {
      if (key === "default_engine") {
        switchModel(draft, previous);
        controls.default_model.value = draft.default_model;
        controls.openvino_device.value = draft.openvino_device;
        showEngine();
      }
      sync();
    });
    const secret = (key, label) => fields(keys, update).text(key, label, { type: "password", autocomplete: "new-password", placeholder: keyStatus[key] ? "已设置（留空则不修改）" : "未设置" });
    const test = (kind, label) => testButton(kind, label, signal, () => testPayload(kind, draft, keys));
    const model = text("default_model", "默认模型（size / repo id / 本地路径）");
    const presets = actions();
    picker.onchange = () => { if (picker.value) set("default_model", picker.value); picker.value = ""; };
    const local = stack(model, presets, picker, caption("OpenVINO 使用 Whisper IR 模型目录；CUDA Whisper 使用 CTranslate2 模型目录。"));
    const precision = Select({ "aria-label": "OpenVINO 模型精度", children: [option("", "使用自定义路径或环境默认"), option(ovModels[0], "Large-v3 INT8 · 推荐 · 双路推理"), option(ovModels[1], "Large-v3 FP16 · 单路推理")],
      onChange: e => set("default_model", e.target.value) });
    const panels = {
      openvino: stack(el("strong", {}, "OpenVINO GenAI"), grid(el("label", { className: "vr-field" }, "OpenVINO 模型精度", precision),
        select("openvino_device", "OpenVINO 设备", [option("GPU.0", "GPU.0 · Intel Arc A380"), "CPU"]), number("openvino_num_beams", "Beam 数", 1, 16),
        number("openvino_max_new_tokens", "最大生成 Tokens", 1, 2048), check("openvino_vad_enabled", "启用 Silero VAD"), number("openvino_vad_threshold", "VAD 阈值", 0.1, 0.95, 0.05)),
        caption("INT8 空闲时可开放双路，渲染占用显卡时收紧为单路。FP16 为单路高精度选项。")),
      "cuda-whisper": stack(el("strong", {}, "CUDA Whisper · 推理与质量控制"), grid(
        select("cuda_compute_type", "CUDA 计算精度", [option("float16", "FP16（生产基线）"), option("int8_float16", "INT8 权重 / FP16 计算")]),
        number("cuda_num_beams", "首轮 Beam size", 1, 8), select("cuda_batch_size", "初始 Batch Size", [1, 2, 4, 8]), check("cuda_auto_batch", "自适应 Batch（OOM 自动降档）"),
        check("cuda_vad_enabled", "启用 Silero VAD"), number("cuda_vad_threshold", "VAD 阈值", 0.1, 0.95, 0.05),
        number("cuda_vad_min_silence_ms", "最短静音（ms）", 50, 5000, 10), number("cuda_vad_speech_pad_ms", "Speech Pad（ms）", 0, 2000, 10), number("cuda_vad_min_speech_ms", "最短语音（ms）", 0, 1000, 10),
        number("cuda_language_detection_threshold", "语言检测阈值", 0.1, 0.99, 0.01), number("cuda_language_detection_segments", "语言检测片段数", 1, 10),
        check("cuda_retry_low_confidence", "低置信度区域单次重试"), number("cuda_retry_beam_size", "重试 Beam size", 2, 5), number("cuda_hallucination_silence_threshold", "静音幻觉保护阈值（秒，仅二次识别）", 0.5, 5, 0.1),
        check("cuda_batch_checkpoint_enabled", "持久化 GPU 批次检查点"), check("cuda_multilingual", "多语言逐片段检测（自动语言时）"), check("cuda_encoder_retry_enabled", "Encoder 复用重试（实验，GPU 独占）"),
        number("cuda_idle_unload_seconds", "GPU 空闲卸载（0 关闭，15–300 秒）", 0, 300, 15), number("cuda_repetition_penalty", "重复惩罚（1 关闭）", 1, 1.5, 0.05), number("cuda_no_repeat_ngram_size", "禁止重复 N-gram（0 关闭）", 0, 10)),
        text("cuda_hotwords", "Hotwords（逗号分隔，最多 500 字符）", { maxlength: 500, placeholder: "人物名,游戏名,专业术语" }),
        text("cuda_initial_prompt", "Initial Prompt（最多 1000 字符）", { rows: 3, maxlength: 1000, placeholder: "简要描述视频主题、人物和专有名词" }),
        caption("CUDA 设备 0。自动模式按空闲显存调整批次；低置信度区域重识别失败时保留首轮结果。")),
      "external-whisper": stack(el("strong", {}, "在线 Whisper（自建 faster-whisper / OpenAI 兼容）"),
        text("external_whisper_base_url", "服务地址", { placeholder: "http://192.168.1.10:8000/v1", hint: "填写生产机能访问的地址，也可填写完整 /v1/audio/transcriptions 地址。" }),
        secret("external_whisper_api_key", "API Key（可选，仅保存不回显）"), grid(text("external_whisper_model", "模型名"), number("external_whisper_batch_size", "推理 Batch Size", 1, 32),
          number("external_whisper_max_concurrency", "服务端最大并发", 1, 8), number("external_whisper_max_segment_seconds", "语义分段硬上限（秒）", 1, 30, 0.5),
          number("external_whisper_max_segment_chars", "语义分段硬上限（字符）", 10, 500), check("external_whisper_vad_enabled", "启用服务端 VAD"),
          number("external_whisper_vad_threshold", "VAD 阈值", 0.1, 0.95, 0.05), number("external_whisper_min_silence_ms", "最短静音（ms）", 50, 5000, 10),
          number("external_whisper_speech_pad_ms", "Speech Pad（ms）", 0, 2000, 10), check("external_whisper_condition_on_previous_text", "继承上一片段文本上下文")), test("external", "测试在线 Whisper")),
      "groq-whisper": stack(el("strong", {}, "GroqCloud Whisper"), caption("45 秒 FLAC 分片，重叠 5 秒；成功分片保存检查点。"), secret("groq_whisper_api_key", "Groq API Key"),
        select("groq_whisper_model", "Groq Whisper 模型", ["whisper-large-v3-turbo", "whisper-large-v3"]), test("groq", "测试 Groq ASR")),
      "cloudflare-workers-ai": stack(el("strong", {}, "Cloudflare Workers AI（原生 ASR）"), caption("推荐使用 @cf/openai/whisper-large-v3-turbo 以获得原生时间轴。"),
        grid(text("cloudflare_workers_ai_account_id", "Cloudflare Account ID"), text("cloudflare_workers_ai_model", "Cloudflare ASR 模型")), secret("cloudflare_workers_ai_api_key", "Cloudflare API Token"), test("cloudflare", "测试 Cloudflare ASR")),
    };
    function showEngine() {
      const engine = draft.default_engine;
      local.hidden = !!remote[engine];
      for (const [key, panel] of Object.entries(panels)) panel.hidden = key !== (engine === "auto-local" ? "cuda-whisper" : engine);
      presets.replaceChildren(...[...(engine === "openvino" ? ovModels : cudaModels), ""].map(name => Button({ size: "xs", children: name || "使用环境默认", onClick: () => set("default_model", name) })));
    }
    function sync() {
      precision.value = ovModels.includes(draft.default_model) ? draft.default_model : "";
      for (const key of ["threshold", "min_silence_ms", "speech_pad_ms", "min_speech_ms"]) controls[`cuda_vad_${key}`].disabled = !draft.cuda_vad_enabled;
      controls.cuda_retry_beam_size.disabled = !draft.cuda_retry_low_confidence;
      controls.openvino_vad_threshold.disabled = !draft.openvino_vad_enabled;
      update();
    }
    form.replaceChildren(Section({ className: "vr-stack", children: [SectionHeader({ title: "默认 ASR 参数", description: "任务使用 auto 或未指定模型时采用这些数据库设置。远程引擎以各自的模型名为准。" }),
      grid(select("default_engine", "默认引擎", [...engines(), "mock"]), text("default_language", "默认语言", { placeholder: "auto / zh / en" })), local, ...Object.values(panels),
      text("model_download_proxy", "模型下载代理", { placeholder: "http://127.0.0.1:7890 / socks5://127.0.0.1:1080", hint: "留空不使用代理，保存后对模型下载生效。" }), test("proxy", "检测代理")] }));
    form.hidden = false;
    showEngine(); sync();
  }
  async function load() {
    const pending = state.run(signal => loadSlices(() => request(base, { signal }), { env: () => request("/subtitle/settings", { signal }) }));
    update();
    const next = await pending;
    if (!next || signal.aborted) return;
    notice.replaceChildren();
    try {
      const { core, optional } = next.data;
      if (optional.env.value) env.replaceChildren(environment(optional.env.value));
      else {
        if (!env.childElementCount) env.replaceChildren();
        notice.append(InlineNotice({ tone: "warning", children: "运行环境配置暂不可用。" }));
      }
      if (!core.ok) throw new Error(core.error.message);
      const values = fromServer(core.value);
      draft = mergeDraft(saved, draft, values, [["default_engine", "default_model"]]);
      saved = values;
      for (const key of secrets) keyStatus[key] = !!core.value[`${key}_set`];
      render();
    } catch (error) {
      notice.append(InlineNotice({ tone: "danger", title: "读取默认配置失败，请刷新重试", children: error.message }));
    } finally { notice.hidden = !notice.childElementCount; update(); }
  }
  async function save() {
    if (form.disabled || !saved || signal.aborted) return;
    busy = true; update();
    try {
      const json = payload(draft, keys);
      await request(base, { method: "PUT", json, signal });
      if (signal.aborted) return;
      keys = {};
      for (const key of secrets) if (json[key]) keyStatus[key] = true;
      saved = fromServer(json); draft = { ...saved }; render();
      feedback.toast({ kind: "success", title: "已保存默认 ASR" });
      await load();
    } catch (error) {
      if (!signal.aborted) feedback.toast({ kind: "error", title: "保存 ASR 失败", message: error.message });
    } finally { busy = false; if (!signal.aborted) update(); }
  }
  void load();
  return runtime.dispose;
}
