import { useCallback, useReducer } from "react";

export type ASRDefaults = {
  default_engine: string;
  default_language: string;
  default_model: string;
  cuda_compute_type?: string;
  cuda_num_beams?: number;
  cuda_batch_size?: number;
  cuda_auto_batch?: boolean;
  cuda_vad_enabled?: boolean;
  cuda_vad_threshold?: number;
  cuda_vad_min_silence_ms?: number;
  cuda_vad_speech_pad_ms?: number;
  cuda_vad_min_speech_ms?: number;
  cuda_language_detection_threshold?: number;
  cuda_language_detection_segments?: number;
  cuda_hotwords?: string;
  cuda_initial_prompt?: string;
  cuda_retry_low_confidence?: boolean;
  cuda_retry_beam_size?: number;
  cuda_hallucination_silence_threshold?: number;
  cuda_batch_checkpoint_enabled?: boolean;
  cuda_multilingual?: boolean;
  cuda_encoder_retry_enabled?: boolean;
  cuda_idle_unload_seconds?: number;
  cuda_repetition_penalty?: number;
  cuda_no_repeat_ngram_size?: number;
  openvino_device: string;
  openvino_num_beams: number;
  openvino_max_new_tokens: number;
  openvino_vad_enabled: boolean;
  openvino_vad_threshold: number;
  model_download_proxy?: string;
  external_whisper_base_url: string;
  external_whisper_model: string;
  external_whisper_api_key_set: boolean;
  external_whisper_batch_size: number;
  external_whisper_max_concurrency: number;
  external_whisper_vad_enabled: boolean;
  external_whisper_vad_threshold: number;
  external_whisper_min_silence_ms: number;
  external_whisper_speech_pad_ms: number;
  external_whisper_condition_on_previous_text: boolean;
  external_whisper_max_segment_seconds: number;
  external_whisper_max_segment_chars: number;
  groq_whisper_model: string;
  groq_whisper_api_key_set: boolean;
  cloudflare_workers_ai_account_id: string;
  cloudflare_workers_ai_model: string;
  cloudflare_workers_ai_api_key_set: boolean;
};

export type ASRFormState = {
  downloadModel: string;
  downloadEngine: string;
  downloadName: string;
  downloadRevision: string;
  downloadForce: boolean;
  uploadName: string;
  defaultEngine: string;
  defaultLanguage: string;
  defaultModel: string;
  cudaComputeType: string;
  cudaNumBeams: string;
  cudaBatchSize: string;
  cudaAutoBatch: boolean;
  cudaVadEnabled: boolean;
  cudaVadThreshold: string;
  cudaVadMinSilenceMs: string;
  cudaVadSpeechPadMs: string;
  cudaVadMinSpeechMs: string;
  cudaLanguageDetectionThreshold: string;
  cudaLanguageDetectionSegments: string;
  cudaHotwords: string;
  cudaInitialPrompt: string;
  cudaRetryLowConfidence: boolean;
  cudaRetryBeamSize: string;
  cudaHallucinationSilenceThreshold: string;
  cudaBatchCheckpointEnabled: boolean;
  cudaMultilingual: boolean;
  cudaEncoderRetryEnabled: boolean;
  cudaIdleUnloadSeconds: string;
  cudaRepetitionPenalty: string;
  cudaNoRepeatNgramSize: string;
  openvinoDevice: string;
  openvinoNumBeams: string;
  openvinoMaxNewTokens: string;
  openvinoVadEnabled: boolean;
  openvinoVadThreshold: string;
  modelDownloadProxy: string;
  externalWhisperBaseUrl: string;
  externalWhisperModel: string;
  externalWhisperApiKey: string;
  externalWhisperBatchSize: string;
  externalWhisperMaxConcurrency: string;
  externalWhisperVadEnabled: boolean;
  externalWhisperVadThreshold: string;
  externalWhisperMinSilenceMs: string;
  externalWhisperSpeechPadMs: string;
  externalWhisperConditionOnPreviousText: boolean;
  externalWhisperMaxSegmentSeconds: string;
  externalWhisperMaxSegmentChars: string;
  groqWhisperModel: string;
  groqWhisperApiKey: string;
  cloudflareAccountId: string;
  cloudflareModel: string;
  cloudflareApiKey: string;
};

export const initialASRForm: ASRFormState = {
  downloadModel: "large-v3",
  downloadEngine: "cuda-whisper",
  downloadName: "",
  downloadRevision: "",
  downloadForce: false,
  uploadName: "",
  defaultEngine: "cuda-whisper",
  defaultLanguage: "auto",
  defaultModel: "large-v3",
  cudaComputeType: "float16",
  cudaNumBeams: "1",
  cudaBatchSize: "4",
  cudaAutoBatch: true,
  cudaVadEnabled: true,
  cudaVadThreshold: "0.5",
  cudaVadMinSilenceMs: "400",
  cudaVadSpeechPadMs: "400",
  cudaVadMinSpeechMs: "0",
  cudaLanguageDetectionThreshold: "0.5",
  cudaLanguageDetectionSegments: "3",
  cudaHotwords: "",
  cudaInitialPrompt: "",
  cudaRetryLowConfidence: true,
  cudaRetryBeamSize: "3",
  cudaHallucinationSilenceThreshold: "2",
  cudaBatchCheckpointEnabled: true,
  cudaMultilingual: false,
  cudaEncoderRetryEnabled: false,
  cudaIdleUnloadSeconds: "0",
  cudaRepetitionPenalty: "1",
  cudaNoRepeatNgramSize: "0",
  openvinoDevice: "GPU.0",
  openvinoNumBeams: "1",
  openvinoMaxNewTokens: "448",
  openvinoVadEnabled: true,
  openvinoVadThreshold: "0.5",
  modelDownloadProxy: "",
  externalWhisperBaseUrl: "",
  externalWhisperModel: "whisper-1",
  externalWhisperApiKey: "",
  externalWhisperBatchSize: "1",
  externalWhisperMaxConcurrency: "1",
  externalWhisperVadEnabled: true,
  externalWhisperVadThreshold: "0.5",
  externalWhisperMinSilenceMs: "2000",
  externalWhisperSpeechPadMs: "400",
  externalWhisperConditionOnPreviousText: true,
  externalWhisperMaxSegmentSeconds: "12",
  externalWhisperMaxSegmentChars: "120",
  groqWhisperModel: "whisper-large-v3-turbo",
  groqWhisperApiKey: "",
  cloudflareAccountId: "",
  cloudflareModel: "@cf/openai/whisper-large-v3-turbo",
  cloudflareApiKey: "",
};

type ASRFormAction =
  | { type: "field"; field: keyof ASRFormState; value: ASRFormState[keyof ASRFormState] }
  | { type: "defaults"; defaults: ASRDefaults };

export function asrFormReducer(state: ASRFormState, action: ASRFormAction): ASRFormState {
  if (action.type === "field") {
    return { ...state, [action.field]: action.value };
  }

  const defaults = action.defaults;
  return {
    ...state,
    defaultEngine: defaults.default_engine || state.defaultEngine,
    defaultLanguage: defaults.default_language || state.defaultLanguage,
    defaultModel: typeof defaults.default_model === "string" ? defaults.default_model : state.defaultModel,
    cudaComputeType: defaults.cuda_compute_type || "float16",
    cudaNumBeams: String(defaults.cuda_num_beams ?? 1),
    cudaBatchSize: String(defaults.cuda_batch_size ?? 4),
    cudaAutoBatch: defaults.cuda_auto_batch ?? true,
    cudaVadEnabled: defaults.cuda_vad_enabled ?? true,
    cudaVadThreshold: String(defaults.cuda_vad_threshold ?? 0.5),
    cudaVadMinSilenceMs: String(defaults.cuda_vad_min_silence_ms ?? 400),
    cudaVadSpeechPadMs: String(defaults.cuda_vad_speech_pad_ms ?? 400),
    cudaVadMinSpeechMs: String(defaults.cuda_vad_min_speech_ms ?? 0),
    cudaLanguageDetectionThreshold: String(defaults.cuda_language_detection_threshold ?? 0.5),
    cudaLanguageDetectionSegments: String(defaults.cuda_language_detection_segments ?? 3),
    cudaHotwords: defaults.cuda_hotwords ?? "",
    cudaInitialPrompt: defaults.cuda_initial_prompt ?? "",
    cudaRetryLowConfidence: defaults.cuda_retry_low_confidence ?? true,
    cudaRetryBeamSize: String(defaults.cuda_retry_beam_size ?? 3),
    cudaHallucinationSilenceThreshold: String(defaults.cuda_hallucination_silence_threshold ?? 2),
    cudaBatchCheckpointEnabled: defaults.cuda_batch_checkpoint_enabled ?? true,
    cudaMultilingual: defaults.cuda_multilingual ?? false,
    cudaEncoderRetryEnabled: defaults.cuda_encoder_retry_enabled ?? false,
    cudaIdleUnloadSeconds: String(defaults.cuda_idle_unload_seconds ?? 0),
    cudaRepetitionPenalty: String(defaults.cuda_repetition_penalty ?? 1),
    cudaNoRepeatNgramSize: String(defaults.cuda_no_repeat_ngram_size ?? 0),
    openvinoDevice: defaults.openvino_device?.trim() || state.openvinoDevice,
    openvinoNumBeams:
      typeof defaults.openvino_num_beams === "number" && defaults.openvino_num_beams > 0
        ? String(defaults.openvino_num_beams)
        : state.openvinoNumBeams,
    openvinoMaxNewTokens:
      typeof defaults.openvino_max_new_tokens === "number" && defaults.openvino_max_new_tokens > 0
        ? String(defaults.openvino_max_new_tokens)
        : state.openvinoMaxNewTokens,
    openvinoVadEnabled:
      typeof defaults.openvino_vad_enabled === "boolean" ? defaults.openvino_vad_enabled : state.openvinoVadEnabled,
    openvinoVadThreshold:
      typeof defaults.openvino_vad_threshold === "number"
        ? String(defaults.openvino_vad_threshold)
        : state.openvinoVadThreshold,
    modelDownloadProxy:
      typeof defaults.model_download_proxy === "string" ? defaults.model_download_proxy : state.modelDownloadProxy,
    externalWhisperBaseUrl:
      typeof defaults.external_whisper_base_url === "string"
        ? defaults.external_whisper_base_url
        : state.externalWhisperBaseUrl,
    externalWhisperModel:
      defaults.external_whisper_model?.trim() || state.externalWhisperModel,
    externalWhisperBatchSize:
      typeof defaults.external_whisper_batch_size === "number"
        ? String(defaults.external_whisper_batch_size)
        : state.externalWhisperBatchSize,
    externalWhisperMaxConcurrency:
      typeof defaults.external_whisper_max_concurrency === "number"
        ? String(defaults.external_whisper_max_concurrency)
        : state.externalWhisperMaxConcurrency,
    externalWhisperVadEnabled:
      typeof defaults.external_whisper_vad_enabled === "boolean"
        ? defaults.external_whisper_vad_enabled
        : state.externalWhisperVadEnabled,
    externalWhisperVadThreshold:
      typeof defaults.external_whisper_vad_threshold === "number"
        ? String(defaults.external_whisper_vad_threshold)
        : state.externalWhisperVadThreshold,
    externalWhisperMinSilenceMs:
      typeof defaults.external_whisper_min_silence_ms === "number"
        ? String(defaults.external_whisper_min_silence_ms)
        : state.externalWhisperMinSilenceMs,
    externalWhisperSpeechPadMs:
      typeof defaults.external_whisper_speech_pad_ms === "number"
        ? String(defaults.external_whisper_speech_pad_ms)
        : state.externalWhisperSpeechPadMs,
    externalWhisperConditionOnPreviousText:
      typeof defaults.external_whisper_condition_on_previous_text === "boolean"
        ? defaults.external_whisper_condition_on_previous_text
        : state.externalWhisperConditionOnPreviousText,
    externalWhisperMaxSegmentSeconds:
      typeof defaults.external_whisper_max_segment_seconds === "number"
        ? String(defaults.external_whisper_max_segment_seconds)
        : state.externalWhisperMaxSegmentSeconds,
    externalWhisperMaxSegmentChars:
      typeof defaults.external_whisper_max_segment_chars === "number"
        ? String(defaults.external_whisper_max_segment_chars)
        : state.externalWhisperMaxSegmentChars,
    groqWhisperModel: defaults.groq_whisper_model?.trim() || state.groqWhisperModel,
    cloudflareAccountId:
      typeof defaults.cloudflare_workers_ai_account_id === "string"
        ? defaults.cloudflare_workers_ai_account_id
        : state.cloudflareAccountId,
    cloudflareModel: defaults.cloudflare_workers_ai_model?.trim() || state.cloudflareModel,
  };
}

export function useASRForm() {
  const [state, dispatch] = useReducer(asrFormReducer, initialASRForm);
  const applyDefaults = useCallback(
    (defaults: ASRDefaults) => dispatch({ type: "defaults", defaults }),
    [],
  );
  const setField = <K extends keyof ASRFormState>(field: K) => (value: ASRFormState[K]) => {
    dispatch({ type: "field", field, value });
  };

  return {
    ...state,
    setDownloadModel: setField("downloadModel"),
    setDownloadEngine: setField("downloadEngine"),
    setDownloadName: setField("downloadName"),
    setDownloadRevision: setField("downloadRevision"),
    setDownloadForce: setField("downloadForce"),
    setUploadName: setField("uploadName"),
    setDefaultEngine: setField("defaultEngine"),
    setDefaultLanguage: setField("defaultLanguage"),
    setDefaultModel: setField("defaultModel"),
    setCudaComputeType: setField("cudaComputeType"),
    setCudaNumBeams: setField("cudaNumBeams"),
    setCudaBatchSize: setField("cudaBatchSize"),
    setCudaAutoBatch: setField("cudaAutoBatch"),
    setCudaVadEnabled: setField("cudaVadEnabled"),
    setCudaVadThreshold: setField("cudaVadThreshold"),
    setCudaVadMinSilenceMs: setField("cudaVadMinSilenceMs"),
    setCudaVadSpeechPadMs: setField("cudaVadSpeechPadMs"),
    setCudaVadMinSpeechMs: setField("cudaVadMinSpeechMs"),
    setCudaLanguageDetectionThreshold: setField("cudaLanguageDetectionThreshold"),
    setCudaLanguageDetectionSegments: setField("cudaLanguageDetectionSegments"),
    setCudaHotwords: setField("cudaHotwords"),
    setCudaInitialPrompt: setField("cudaInitialPrompt"),
    setCudaRetryLowConfidence: setField("cudaRetryLowConfidence"),
    setCudaRetryBeamSize: setField("cudaRetryBeamSize"),
    setCudaHallucinationSilenceThreshold: setField("cudaHallucinationSilenceThreshold"),
    setCudaBatchCheckpointEnabled: setField("cudaBatchCheckpointEnabled"),
    setCudaMultilingual: setField("cudaMultilingual"),
    setCudaEncoderRetryEnabled: setField("cudaEncoderRetryEnabled"),
    setCudaIdleUnloadSeconds: setField("cudaIdleUnloadSeconds"),
    setCudaRepetitionPenalty: setField("cudaRepetitionPenalty"),
    setCudaNoRepeatNgramSize: setField("cudaNoRepeatNgramSize"),
    setOpenvinoDevice: setField("openvinoDevice"),
    setOpenvinoNumBeams: setField("openvinoNumBeams"),
    setOpenvinoMaxNewTokens: setField("openvinoMaxNewTokens"),
    setOpenvinoVadEnabled: setField("openvinoVadEnabled"),
    setOpenvinoVadThreshold: setField("openvinoVadThreshold"),
    setModelDownloadProxy: setField("modelDownloadProxy"),
    setExternalWhisperBaseUrl: setField("externalWhisperBaseUrl"),
    setExternalWhisperModel: setField("externalWhisperModel"),
    setExternalWhisperApiKey: setField("externalWhisperApiKey"),
    setExternalWhisperBatchSize: setField("externalWhisperBatchSize"),
    setExternalWhisperMaxConcurrency: setField("externalWhisperMaxConcurrency"),
    setExternalWhisperVadEnabled: setField("externalWhisperVadEnabled"),
    setExternalWhisperVadThreshold: setField("externalWhisperVadThreshold"),
    setExternalWhisperMinSilenceMs: setField("externalWhisperMinSilenceMs"),
    setExternalWhisperSpeechPadMs: setField("externalWhisperSpeechPadMs"),
    setExternalWhisperConditionOnPreviousText: setField("externalWhisperConditionOnPreviousText"),
    setExternalWhisperMaxSegmentSeconds: setField("externalWhisperMaxSegmentSeconds"),
    setExternalWhisperMaxSegmentChars: setField("externalWhisperMaxSegmentChars"),
    setGroqWhisperModel: setField("groqWhisperModel"),
    setGroqWhisperApiKey: setField("groqWhisperApiKey"),
    setCloudflareAccountId: setField("cloudflareAccountId"),
    setCloudflareModel: setField("cloudflareModel"),
    setCloudflareApiKey: setField("cloudflareApiKey"),
    applyDefaults,
  };
}
