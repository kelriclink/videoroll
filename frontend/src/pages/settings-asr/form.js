// Only these defaults are persisted. File/download inputs and key status flags never enter the payload.
const defaults = {
  default_engine: "cuda-whisper", default_language: "auto", default_model: "large-v3",
  cuda_compute_type: "float16", cuda_num_beams: 1, cuda_batch_size: 4, cuda_auto_batch: true,
  cuda_vad_enabled: true, cuda_vad_threshold: 0.5, cuda_vad_min_silence_ms: 400, cuda_vad_speech_pad_ms: 400,
  cuda_vad_min_speech_ms: 0, cuda_language_detection_threshold: 0.5, cuda_language_detection_segments: 3,
  cuda_hotwords: "", cuda_initial_prompt: "", cuda_retry_low_confidence: true, cuda_retry_beam_size: 3,
  cuda_hallucination_silence_threshold: 2, cuda_batch_checkpoint_enabled: true, cuda_multilingual: false,
  cuda_encoder_retry_enabled: false, cuda_idle_unload_seconds: 0, cuda_repetition_penalty: 1, cuda_no_repeat_ngram_size: 0,
  openvino_device: "GPU.0", openvino_num_beams: 1, openvino_max_new_tokens: 448, openvino_vad_enabled: true,
  openvino_vad_threshold: 0.5, model_download_proxy: "", external_whisper_base_url: "", external_whisper_model: "whisper-1",
  external_whisper_batch_size: 1, external_whisper_max_concurrency: 1, external_whisper_vad_enabled: true,
  external_whisper_vad_threshold: 0.5, external_whisper_min_silence_ms: 2000, external_whisper_speech_pad_ms: 400,
  external_whisper_condition_on_previous_text: true, external_whisper_max_segment_seconds: 12, external_whisper_max_segment_chars: 120,
  groq_whisper_model: "whisper-large-v3-turbo", cloudflare_workers_ai_account_id: "", cloudflare_workers_ai_model: "@cf/openai/whisper-large-v3-turbo",
};
export const remote = { "external-whisper": "external_whisper", "groq-whisper": "groq_whisper", "cloudflare-workers-ai": "cloudflare_workers_ai" };
export const secrets = Object.values(remote).map(key => `${key}_api_key`);
export const ovModels = ["whisper-large-v3-int8-ov", "whisper-large-v3-fp16-ov"];
export const cudaModels = ["large-v3", "large-v3-turbo"];

export function fromServer(data) {
  if (!data?.default_engine) throw new Error("未返回 ASR 默认引擎");
  const values = {};
  for (const [key, fallback] of Object.entries(defaults)) {
    values[key] = typeof data[key] === typeof fallback ? data[key] : fallback;
  }
  for (const key of ["openvino_device", "external_whisper_model", "groq_whisper_model", "cloudflare_workers_ai_model"]) {
    values[key] = values[key].trim() || defaults[key];
  }
  return values;
}

export function switchModel(draft, previous) {
  const next = draft.default_engine;
  if (next === previous) return;
  if (next === "openvino") {
    draft.default_model = ovModels[0];
    draft.openvino_device = "GPU.0";
  } else if (next === "cuda-whisper" || (next === "auto-local" && (previous !== "cuda-whisper" || !draft.default_model.trim()))) {
    draft.default_model = cudaModels[0];
  } else if (next !== "auto-local" && ["openvino", "cuda-whisper", "auto-local"].includes(previous)) draft.default_model = "";
}

// The same parser is used for the remote test and the saved defaults, including empty inputs and zero pad.
const limits = {
  cuda_num_beams: [1, 8], cuda_vad_threshold: [0.1, 0.95], cuda_vad_min_silence_ms: [50, 5000],
  cuda_vad_speech_pad_ms: [0, 2000], cuda_vad_min_speech_ms: [0, 1000], cuda_language_detection_threshold: [0.1, 0.99],
  cuda_language_detection_segments: [1, 10], cuda_retry_beam_size: [2, 5], cuda_hallucination_silence_threshold: [0.5, 5],
  cuda_repetition_penalty: [1, 1.5], cuda_no_repeat_ngram_size: [0, 10],
  openvino_num_beams: [1, 16], openvino_max_new_tokens: [1, 4096], openvino_vad_threshold: [0.1, 0.95],
  external_whisper_batch_size: [1, 32], external_whisper_max_concurrency: [1, 8], external_whisper_vad_threshold: [0.1, 0.95],
  external_whisper_min_silence_ms: [50, 5000, 500], external_whisper_speech_pad_ms: [0, 2000, 180],
  external_whisper_max_segment_seconds: [1, 30, 6], external_whisper_max_segment_chars: [10, 500, 80],
};
export function payload(draft, keys) {
  const result = Object.fromEntries(Object.keys(defaults).map(key => [key, draft[key]]));
  for (const [key, [min, max, fallback = defaults[key]]] of Object.entries(limits)) {
    const n = Number.isFinite(draft[key]) ? draft[key] : fallback;
    const decimal = !Number.isInteger(min) || !Number.isInteger(max) || key === "external_whisper_max_segment_seconds";
    result[key] = Math.min(max, Math.max(min, decimal ? n : Math.trunc(n)));
  }
  const prefix = remote[draft.default_engine];
  if (prefix) result.default_model = draft[`${prefix}_model`];
  if (![1, 2, 4, 8].includes(result.cuda_batch_size)) result.cuda_batch_size = 4;
  result.cuda_hotwords = draft.cuda_hotwords.trim().slice(0, 500);
  result.cuda_initial_prompt = draft.cuda_initial_prompt.trim().slice(0, 1000);
  const idle = draft.cuda_idle_unload_seconds;
  result.cuda_idle_unload_seconds = idle > 0 ? Math.max(15, Math.min(300, Math.floor(idle))) : 0;
  for (const key of secrets) if (keys[key]?.trim()) result[key] = keys[key].trim();
  return result;
}

export function testPayload(kind, draft, keys) {
  if (kind === "proxy") return { proxy: draft.model_download_proxy.trim() || null, url: "https://huggingface.co/robots.txt" };
  const prefix = { external: "external_whisper", groq: "groq_whisper", cloudflare: "cloudflare_workers_ai" }[kind];
  const data = payload(draft, keys);
  const result = { api_key: keys[`${prefix}_api_key`]?.trim() || "", model: data[`${prefix}_model`] };
  if (kind === "cloudflare") result.account_id = data.cloudflare_workers_ai_account_id;
  if (kind === "external") {
    for (const key of ["base_url", "batch_size", "vad_enabled", "vad_threshold", "min_silence_ms", "speech_pad_ms", "condition_on_previous_text", "max_segment_seconds", "max_segment_chars"]) {
      result[key] = data[`external_whisper_${key}`];
    }
  }
  return result;
}
