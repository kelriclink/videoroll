import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { useConfirm } from "../components/feedbackContext";
import { SettingsSaveBar } from "../components/ui";
import { type ASRDefaults, useASRForm } from "../features/settings-asr/form";
import { useUnsavedChangesGuard } from "../hooks/useUnsavedChangesGuard";
import { fetchJson } from "../lib/http";
import { ORCHESTRATOR_URL } from "../lib/urls";

type WhisperSettings = {
  asr_engine: string;
  whisper_model: string;
  whisper_model_dir: string;
  whisper_device: string;
  whisper_compute_type: string;
  openvino_model: string;
  openvino_device: string;
  openvino_num_beams: number;
  openvino_max_new_tokens: number;
  openvino_vad_enabled: boolean;
  openvino_vad_threshold: number;
  whisper_cpu_threads: number;
  whisper_num_workers: number;
  whisper_cpu_threads_effective: number;
  whisper_num_workers_effective: number;
  faster_whisper_installed: boolean;
  openvino_installed: boolean;
  cuda_asr_installed?: boolean;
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

type ExternalWhisperTestResponse = {
  ok: boolean;
  status_code?: number | null;
  elapsed_ms: number;
  text: string;
  segments: number;
  longest_segment_seconds: number;
  longest_segment_chars: number;
  error?: string | null;
};

type CloudflareWorkersAITestResponse = {
  ok: boolean;
  status_code?: number | null;
  elapsed_ms: number;
  text: string;
  segments: number;
  error?: string | null;
};

type GroqWhisperTestResponse = {
  ok: boolean;
  status_code?: number | null;
  elapsed_ms: number;
  text: string;
  segments: number;
  error?: string | null;
};

type WhisperModelInfo = {
  name: string;
  path: string;
  size_bytes?: number | null;
};


type ModelProxyTestResponse = {
  ok: boolean;
  url: string;
  used_proxy?: string | null;
  status_code?: number | null;
  elapsed_ms: number;
  error?: string | null;
};

function formatBytes(n?: number | null): string {
  if (!n || n <= 0) return "-";
  const units = ["B", "KB", "MB", "GB", "TB"];
  let v = n;
  let u = 0;
  while (v >= 1024 && u < units.length - 1) {
    v /= 1024;
    u++;
  }
  return `${v.toFixed(u === 0 ? 0 : 1)} ${units[u]}`;
}

function asrDefaultsSnapshot(defaults: ASRDefaults): string {
  return JSON.stringify({
    defaultEngine: defaults.default_engine || "cuda-whisper",
    defaultLanguage: defaults.default_language || "auto",
    effectiveDefaultModel: defaults.default_model || "",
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
    openvinoDevice: defaults.openvino_device?.trim() || "GPU",
    openvinoNumBeams: String(Math.max(1, Number(defaults.openvino_num_beams || 1))),
    openvinoMaxNewTokens: String(Math.max(1, Number(defaults.openvino_max_new_tokens || 448))),
    openvinoVadEnabled: Boolean(defaults.openvino_vad_enabled),
    openvinoVadThreshold: String(defaults.openvino_vad_threshold ?? 0.5),
    modelDownloadProxy: defaults.model_download_proxy || "",
    externalWhisperBaseUrl: defaults.external_whisper_base_url || "",
    externalWhisperModel: defaults.external_whisper_model || "whisper-1",
    externalWhisperBatchSize: String(defaults.external_whisper_batch_size ?? 1),
    externalWhisperMaxConcurrency: String(defaults.external_whisper_max_concurrency ?? 1),
    externalWhisperVadEnabled: Boolean(defaults.external_whisper_vad_enabled),
    externalWhisperVadThreshold: String(defaults.external_whisper_vad_threshold ?? 0.5),
    externalWhisperMinSilenceMs: String(defaults.external_whisper_min_silence_ms ?? 2000),
    externalWhisperSpeechPadMs: String(defaults.external_whisper_speech_pad_ms ?? 400),
    externalWhisperConditionOnPreviousText: defaults.external_whisper_condition_on_previous_text ?? true,
    externalWhisperMaxSegmentSeconds: String(defaults.external_whisper_max_segment_seconds ?? 12),
    externalWhisperMaxSegmentChars: String(defaults.external_whisper_max_segment_chars ?? 120),
    groqWhisperModel: defaults.groq_whisper_model || "whisper-large-v3-turbo",
    cloudflareAccountId: defaults.cloudflare_workers_ai_account_id || "",
    cloudflareModel: defaults.cloudflare_workers_ai_model || "@cf/openai/whisper-large-v3-turbo",
  });
}

export default function SettingsASRPage() {
  const confirm = useConfirm();
  const savedDefaultsSnapshotRef = useRef("");
  const {
    downloadModel, setDownloadModel,
    downloadEngine, setDownloadEngine,
    downloadName, setDownloadName,
    downloadRevision, setDownloadRevision,
    downloadForce, setDownloadForce,
    uploadName, setUploadName,
    defaultEngine, setDefaultEngine,
    defaultLanguage, setDefaultLanguage,
    defaultModel, setDefaultModel,
    cudaComputeType, setCudaComputeType,
    cudaNumBeams, setCudaNumBeams,
    cudaBatchSize, setCudaBatchSize,
    cudaAutoBatch, setCudaAutoBatch,
    cudaVadEnabled, setCudaVadEnabled,
    cudaVadThreshold, setCudaVadThreshold,
    cudaVadMinSilenceMs, setCudaVadMinSilenceMs,
    cudaVadSpeechPadMs, setCudaVadSpeechPadMs,
    cudaVadMinSpeechMs, setCudaVadMinSpeechMs,
    cudaLanguageDetectionThreshold, setCudaLanguageDetectionThreshold,
    cudaLanguageDetectionSegments, setCudaLanguageDetectionSegments,
    cudaHotwords, setCudaHotwords,
    cudaInitialPrompt, setCudaInitialPrompt,
    cudaRetryLowConfidence, setCudaRetryLowConfidence,
    cudaRetryBeamSize, setCudaRetryBeamSize,
    cudaHallucinationSilenceThreshold, setCudaHallucinationSilenceThreshold,
    cudaBatchCheckpointEnabled, setCudaBatchCheckpointEnabled,
    cudaMultilingual, setCudaMultilingual,
    cudaEncoderRetryEnabled, setCudaEncoderRetryEnabled,
    cudaIdleUnloadSeconds, setCudaIdleUnloadSeconds,
    cudaRepetitionPenalty, setCudaRepetitionPenalty,
    cudaNoRepeatNgramSize, setCudaNoRepeatNgramSize,
    openvinoDevice, setOpenvinoDevice,
    openvinoNumBeams, setOpenvinoNumBeams,
    openvinoMaxNewTokens, setOpenvinoMaxNewTokens,
    openvinoVadEnabled, setOpenvinoVadEnabled,
    openvinoVadThreshold, setOpenvinoVadThreshold,
    modelDownloadProxy, setModelDownloadProxy,
    externalWhisperBaseUrl, setExternalWhisperBaseUrl,
    externalWhisperModel, setExternalWhisperModel,
    externalWhisperApiKey, setExternalWhisperApiKey,
    externalWhisperBatchSize, setExternalWhisperBatchSize,
    externalWhisperMaxConcurrency, setExternalWhisperMaxConcurrency,
    externalWhisperVadEnabled, setExternalWhisperVadEnabled,
    externalWhisperVadThreshold, setExternalWhisperVadThreshold,
    externalWhisperMinSilenceMs, setExternalWhisperMinSilenceMs,
    externalWhisperSpeechPadMs, setExternalWhisperSpeechPadMs,
    externalWhisperConditionOnPreviousText, setExternalWhisperConditionOnPreviousText,
    externalWhisperMaxSegmentSeconds, setExternalWhisperMaxSegmentSeconds,
    externalWhisperMaxSegmentChars, setExternalWhisperMaxSegmentChars,
    groqWhisperModel, setGroqWhisperModel,
    groqWhisperApiKey, setGroqWhisperApiKey,
    cloudflareAccountId, setCloudflareAccountId,
    cloudflareModel, setCloudflareModel,
    cloudflareApiKey, setCloudflareApiKey,
    applyDefaults,
  } = useASRForm();
  const [settings, setSettings] = useState<WhisperSettings | null>(null);
  const [asrDefaults, setAsrDefaults] = useState<ASRDefaults | null>(null);
  const [models, setModels] = useState<WhisperModelInfo[] | null>(null);
  type ASRResident = { pid: number | null; model: string | null; kind: string; device: string; idle_seconds: number };
  type ASRPool = { engine: string; configured: boolean; queued: number; running: number; max_concurrency?: number; available_slots?: number; completed: number; failed: number; canceled: number; last_ms: number; mean_ms: number; last_queue_wait_ms?: number; total_queue_wait_ms?: number; admission_expired?: number; last_model: string; last_device: string; residents: ASRResident[] | null };
  type ASRRuntime = {
    cuda_idle_seconds?: number;
    cuda_adaptive?: {enabled:boolean;max_windows:number;budget_ms:number;cooldown_ms:number;drain_ms:number;wait_threshold_ms:number;requested:number;granted:number;fallback:number;other:number;group_attempts:number;cooldown_remaining_ms:number};
    cuda_overlap?: {enabled:boolean;asr_mib:number;demucs_mib:number;voxcpm_mib:number;reserve_mib:number;allocator_enforced:boolean};
    cuda_runtime?: {available:boolean;resident:boolean;loaded?:boolean;busy?:boolean;model?:string;device?:string;compute_type?:string;active_batches?:number|null;queued_batches?:number|null;workers?:number;last_latency_ms?:number;last_gpu_wait_ms?:number;last_model_load_ms?:number;last_inference_ms?:number;last_vad_ms?:number;last_audio_load_ms?:number;last_audio_seconds?:number;last_batch_size?:number;adaptive_batch_size?:number;last_oom_retries?:number;last_batch_checkpoint_hits?:number;last_batch_checkpoint_writes?:number;last_encoder_retry?:{batches:number;candidates:number;replacements:number;elapsed_ms:number};last_retry_regions?:number;last_retry_segments?:number;last_vad_segments?:number;last_segments?:number;last_language?:string|null;last_language_probability?:number|null};
    assignments?: {task_id:string;engine:string;reason:string;mode:string}[];
    auto_balance?: boolean; state: string; pid?: number; uptime_seconds?: number; transport: string; max_inflight?: number; backends: ASRPool[];
  };
  const [runtime, setRuntime] = useState<ASRRuntime | null>(null);
  useEffect(() => {
    let active = true;
    let pending = false;
    async function poll() {
      if (pending) return;
      pending = true;
      try {
        const data = await fetchJson<ASRRuntime>(`${ORCHESTRATOR_URL}/subtitle/asr/runtime`);
        if (active) setRuntime(data);
      } catch {
        if (active) setRuntime(null);
      } finally { pending = false; }
    }
    void poll();
    const timer = window.setInterval(poll, 3000);
    return () => { active = false; window.clearInterval(timer); };
  }, []);

  const [error, setError] = useState<string | null>(null);
  const [busy, setBusy] = useState(false);

  const [uploadFile, setUploadFile] = useState<File | null>(null);
  const [proxyTestBusy, setProxyTestBusy] = useState(false);
  const [proxyTestResult, setProxyTestResult] = useState<ModelProxyTestResponse | null>(null);
  const [externalWhisperTestBusy, setExternalWhisperTestBusy] = useState(false);
  const [externalWhisperTestResult, setExternalWhisperTestResult] = useState<ExternalWhisperTestResponse | null>(null);
  const [groqWhisperTestBusy, setGroqWhisperTestBusy] = useState(false);
  const [groqWhisperTestResult, setGroqWhisperTestResult] = useState<GroqWhisperTestResponse | null>(null);
  const [cloudflareTestBusy, setCloudflareTestBusy] = useState(false);
  const [cloudflareTestResult, setCloudflareTestResult] = useState<CloudflareWorkersAITestResponse | null>(null);

  const refresh = useCallback(async () => {
    setError(null);
    try {
      const [s, m, a] = await Promise.all([
        fetchJson<WhisperSettings>(`${ORCHESTRATOR_URL}/subtitle/settings`),
        fetchJson<WhisperModelInfo[]>(`${ORCHESTRATOR_URL}/subtitle/models`),
        fetchJson<ASRDefaults>(`${ORCHESTRATOR_URL}/subtitle/asr/settings`),
      ]);
      setSettings(s);
      setModels(m);
      setAsrDefaults(a);
      savedDefaultsSnapshotRef.current = asrDefaultsSnapshot(a);
      applyDefaults(a);
    } catch (e: unknown) {
      setError(e instanceof Error ? e.message : String(e));
    }
  }, [applyDefaults]);

  useEffect(() => {
    refresh();
  }, [refresh]);

  const knownSizes = useMemo(() => ["large-v3", "large-v3-turbo"], []);
  const openvinoSizes = useMemo(() => ["tiny", "base", "small", "medium", "large-v3"], []);
  const openvinoPool = runtime?.backends.find((pool) => pool.engine === "openvino");

  const effectiveDefaultModel =
    defaultEngine === "external-whisper"
      ? externalWhisperModel
      : defaultEngine === "groq-whisper"
        ? groqWhisperModel
        : defaultEngine === "cloudflare-workers-ai"
          ? cloudflareModel
          : defaultModel;
  const currentDefaultsSnapshot = JSON.stringify({
    defaultEngine,
    defaultLanguage,
    effectiveDefaultModel,
    cudaComputeType,
    cudaNumBeams: String(Math.min(8, Math.max(1, Number.parseInt(cudaNumBeams, 10) || 1))),
    cudaBatchSize: String([1, 2, 4, 8].includes(Number.parseInt(cudaBatchSize, 10)) ? Number.parseInt(cudaBatchSize, 10) : 4),
    cudaAutoBatch,
    cudaVadEnabled,
    cudaVadThreshold: String(Math.min(0.95, Math.max(0.1, Number.parseFloat(cudaVadThreshold || "0.5") || 0.5))),
    cudaVadMinSilenceMs: String(Math.min(5000, Math.max(50, Number.parseInt(cudaVadMinSilenceMs || "400", 10) || 400))),
    cudaVadSpeechPadMs: String(Math.min(2000, Math.max(0, Number.parseInt(cudaVadSpeechPadMs || "400", 10) || 0))),
    cudaVadMinSpeechMs: String(Math.min(1000, Math.max(0, Number.parseInt(cudaVadMinSpeechMs || "0", 10) || 0))),
    cudaLanguageDetectionThreshold: String(Math.min(0.99, Math.max(0.1, Number.parseFloat(cudaLanguageDetectionThreshold || "0.5") || 0.5))),
    cudaLanguageDetectionSegments: String(Math.min(10, Math.max(1, Number.parseInt(cudaLanguageDetectionSegments || "3", 10) || 3))),
    cudaHotwords,
    cudaInitialPrompt,
    cudaRetryLowConfidence,
    cudaRetryBeamSize: String(Math.min(5, Math.max(2, Number.parseInt(cudaRetryBeamSize || "3", 10) || 3))),
    cudaHallucinationSilenceThreshold: String(Math.min(5, Math.max(0.5, Number.parseFloat(cudaHallucinationSilenceThreshold || "2") || 2))),
    cudaBatchCheckpointEnabled,
    cudaMultilingual,
    cudaEncoderRetryEnabled,
    cudaIdleUnloadSeconds: String(Number(cudaIdleUnloadSeconds) > 0 ? Math.min(300, Math.max(15, Math.floor(Number(cudaIdleUnloadSeconds)))) : 0),
    cudaRepetitionPenalty: String(Math.min(1.5, Math.max(1, Number.parseFloat(cudaRepetitionPenalty || "1") || 1))),
    cudaNoRepeatNgramSize: String(Math.min(10, Math.max(0, Number.parseInt(cudaNoRepeatNgramSize || "0", 10) || 0))),
    openvinoDevice,
    openvinoNumBeams: String(Math.max(1, Number.parseInt(openvinoNumBeams || "1", 10) || 1)),
    openvinoMaxNewTokens: String(Math.max(1, Number.parseInt(openvinoMaxNewTokens || "448", 10) || 448)),
    openvinoVadEnabled,
    openvinoVadThreshold: String(
      Math.min(0.95, Math.max(0.1, Number.isFinite(Number.parseFloat(openvinoVadThreshold || "0.5")) ? Number.parseFloat(openvinoVadThreshold || "0.5") : 0.5)),
    ),
    modelDownloadProxy,
    externalWhisperBaseUrl,
    externalWhisperModel,
    externalWhisperBatchSize,
    externalWhisperMaxConcurrency,
    externalWhisperVadEnabled,
    externalWhisperVadThreshold,
    externalWhisperMinSilenceMs,
    externalWhisperSpeechPadMs,
    externalWhisperConditionOnPreviousText,
    externalWhisperMaxSegmentSeconds,
    externalWhisperMaxSegmentChars,
    groqWhisperModel,
    cloudflareAccountId,
    cloudflareModel,
  });
  const isDefaultsDirty =
    Boolean(asrDefaults) &&
    (
      savedDefaultsSnapshotRef.current !== currentDefaultsSnapshot ||
      Boolean(externalWhisperApiKey.trim()) ||
      Boolean(groqWhisperApiKey.trim()) ||
      Boolean(cloudflareApiKey.trim())
    );
  useUnsavedChangesGuard(isDefaultsDirty, { message: "离开当前页面会丢失尚未保存的 ASR 默认配置。" });

  const discardDefaults = useCallback(() => {
    if (!asrDefaults) return;
    applyDefaults(asrDefaults);
    setExternalWhisperApiKey("");
    setGroqWhisperApiKey("");
    setCloudflareApiKey("");
    setError(null);
  }, [applyDefaults, asrDefaults, setCloudflareApiKey, setExternalWhisperApiKey, setGroqWhisperApiKey]);

  async function saveDefaults() {
    setBusy(true);
    setError(null);
    try {
      const openvinoNumBeamsValue = Math.max(1, Number.parseInt(openvinoNumBeams || "1", 10) || 1);
      const openvinoMaxNewTokensValue = Math.max(1, Number.parseInt(openvinoMaxNewTokens || "448", 10) || 448);
      const parsedOpenvinoVadThreshold = Number.parseFloat(openvinoVadThreshold || "0.5");
      const openvinoVadThresholdValue = Math.min(
        0.95,
        Math.max(0.1, Number.isFinite(parsedOpenvinoVadThreshold) ? parsedOpenvinoVadThreshold : 0.5),
      );
      const parsedCudaVadThreshold = Number.parseFloat(cudaVadThreshold || "0.5");
      const cudaBatchSizeValue = [1, 2, 4, 8].includes(Number.parseInt(cudaBatchSize, 10)) ? Number.parseInt(cudaBatchSize, 10) : 4;
      const cudaVadThresholdValue = Math.min(0.95, Math.max(0.1, Number.isFinite(parsedCudaVadThreshold) ? parsedCudaVadThreshold : 0.5));
      const cudaVadMinSilenceMsValue = Math.min(5000, Math.max(50, Number.parseInt(cudaVadMinSilenceMs || "400", 10) || 400));
      const cudaVadSpeechPadMsValue = Math.min(2000, Math.max(0, Number.parseInt(cudaVadSpeechPadMs || "400", 10) || 0));
      const cudaVadMinSpeechMsValue = Math.min(1000, Math.max(0, Number.parseInt(cudaVadMinSpeechMs || "0", 10) || 0));
      const cudaLanguageDetectionThresholdValue = Math.min(0.99, Math.max(0.1, Number.parseFloat(cudaLanguageDetectionThreshold || "0.5") || 0.5));
      const cudaLanguageDetectionSegmentsValue = Math.min(10, Math.max(1, Number.parseInt(cudaLanguageDetectionSegments || "3", 10) || 3));
      const cudaRetryBeamSizeValue = Math.min(5, Math.max(2, Number.parseInt(cudaRetryBeamSize || "3", 10) || 3));
      const cudaHallucinationSilenceThresholdValue = Math.min(5, Math.max(0.5, Number.parseFloat(cudaHallucinationSilenceThreshold || "2") || 2));
      const externalWhisperBatchSizeValue = Math.min(32, Math.max(1, Number.parseInt(externalWhisperBatchSize || "1", 10) || 1));
      const externalWhisperMaxConcurrencyValue = Math.min(8, Math.max(1, Number.parseInt(externalWhisperMaxConcurrency || "1", 10) || 1));
      const externalWhisperVadThresholdValue = Math.min(0.95, Math.max(0.1, Number.parseFloat(externalWhisperVadThreshold || "0.5") || 0.5));
      const externalWhisperMinSilenceMsValue = Math.min(5000, Math.max(50, Number.parseInt(externalWhisperMinSilenceMs || "500", 10) || 500));
      const externalWhisperSpeechPadMsValue = Math.min(2000, Math.max(0, Number.parseInt(externalWhisperSpeechPadMs || "180", 10) || 0));
      const externalWhisperMaxSegmentSecondsValue = Math.min(30, Math.max(1, Number.parseFloat(externalWhisperMaxSegmentSeconds || "6") || 6));
      const externalWhisperMaxSegmentCharsValue = Math.min(500, Math.max(10, Number.parseInt(externalWhisperMaxSegmentChars || "80", 10) || 80));
      await fetchJson(`${ORCHESTRATOR_URL}/subtitle/asr/settings`, {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          default_engine: defaultEngine,
          default_language: defaultLanguage,
          default_model: effectiveDefaultModel,
          cuda_compute_type: cudaComputeType,
          cuda_num_beams: Math.min(8, Math.max(1, Number.parseInt(cudaNumBeams, 10) || 1)),
          cuda_batch_size: cudaBatchSizeValue,
          cuda_auto_batch: cudaAutoBatch,
          cuda_vad_enabled: cudaVadEnabled,
          cuda_vad_threshold: cudaVadThresholdValue,
          cuda_vad_min_silence_ms: cudaVadMinSilenceMsValue,
          cuda_vad_speech_pad_ms: cudaVadSpeechPadMsValue,
          cuda_vad_min_speech_ms: cudaVadMinSpeechMsValue,
          cuda_language_detection_threshold: cudaLanguageDetectionThresholdValue,
          cuda_language_detection_segments: cudaLanguageDetectionSegmentsValue,
          cuda_hotwords: cudaHotwords.trim().slice(0, 500),
          cuda_initial_prompt: cudaInitialPrompt.trim().slice(0, 1000),
          cuda_retry_low_confidence: cudaRetryLowConfidence,
          cuda_retry_beam_size: cudaRetryBeamSizeValue,
          cuda_hallucination_silence_threshold: cudaHallucinationSilenceThresholdValue,
          cuda_batch_checkpoint_enabled: cudaBatchCheckpointEnabled,
          cuda_multilingual: cudaMultilingual,
          cuda_encoder_retry_enabled: cudaEncoderRetryEnabled,
          cuda_idle_unload_seconds: Number(cudaIdleUnloadSeconds) > 0 ? Math.min(300, Math.max(15, Math.floor(Number(cudaIdleUnloadSeconds)))) : 0,
          cuda_repetition_penalty: Math.min(1.5, Math.max(1, Number.parseFloat(cudaRepetitionPenalty || "1") || 1)),
          cuda_no_repeat_ngram_size: Math.min(10, Math.max(0, Number.parseInt(cudaNoRepeatNgramSize || "0", 10) || 0)),
          openvino_device: openvinoDevice,
          openvino_num_beams: openvinoNumBeamsValue,
          openvino_max_new_tokens: openvinoMaxNewTokensValue,
          openvino_vad_enabled: openvinoVadEnabled,
          openvino_vad_threshold: openvinoVadThresholdValue,
          model_download_proxy: modelDownloadProxy,
          external_whisper_base_url: externalWhisperBaseUrl,
          external_whisper_model: externalWhisperModel,
          external_whisper_batch_size: externalWhisperBatchSizeValue,
          external_whisper_max_concurrency: externalWhisperMaxConcurrencyValue,
          external_whisper_vad_enabled: externalWhisperVadEnabled,
          external_whisper_vad_threshold: externalWhisperVadThresholdValue,
          external_whisper_min_silence_ms: externalWhisperMinSilenceMsValue,
          external_whisper_speech_pad_ms: externalWhisperSpeechPadMsValue,
          external_whisper_condition_on_previous_text: externalWhisperConditionOnPreviousText,
          external_whisper_max_segment_seconds: externalWhisperMaxSegmentSecondsValue,
          external_whisper_max_segment_chars: externalWhisperMaxSegmentCharsValue,
          ...(externalWhisperApiKey.trim() ? { external_whisper_api_key: externalWhisperApiKey.trim() } : {}),
          groq_whisper_model: groqWhisperModel,
          ...(groqWhisperApiKey.trim() ? { groq_whisper_api_key: groqWhisperApiKey.trim() } : {}),
          cloudflare_workers_ai_account_id: cloudflareAccountId,
          cloudflare_workers_ai_model: cloudflareModel,
          ...(cloudflareApiKey.trim() ? { cloudflare_workers_ai_api_key: cloudflareApiKey.trim() } : {}),
        }),
      });
      setExternalWhisperApiKey("");
      setGroqWhisperApiKey("");
      setCloudflareApiKey("");
      await refresh();
    } catch (e: unknown) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setBusy(false);
    }
  }

  return (
    <div className="space-y-4">
      <div className="px-1">
        <h2 className="text-xl font-semibold tracking-tight text-slate-950">语音识别（ASR）</h2>
        <div className="mt-1 text-sm text-slate-600">管理 OpenVINO、CUDA Whisper（CTranslate2）及在线 ASR 引擎，各引擎保留独立推理参数。</div>
        {error ? <div className="mt-3 text-sm text-rose-700">{error}</div> : null}
      </div>

      <div className="vr-section">
        <div className="flex flex-wrap items-center justify-between gap-2">
          <div>
            <div className="text-sm font-semibold">统一 ASR 推理管理进程</div>
            <div className="mt-1 text-xs text-slate-500">Rust 子进程 · 本机 Unix Socket · 每 3 秒刷新 · 不启动模型</div>
          </div>
          <div className={["text-sm font-medium",runtime?.state === "online" ? "text-emerald-700" : "text-slate-500"].join(" ")}>
            {runtime?.state === "online" ? "在线" : runtime ? "离线" : "状态不可用"}
          </div>
        </div>
        {runtime?.state === "online" ? (
          <>
            <div className="mt-2 text-xs text-slate-500">PID {runtime.pid} · 运行 {Math.floor((runtime.uptime_seconds ?? 0)/60)} 分钟 · 请求容量 {runtime.max_inflight ?? "-"}（含等待） · {runtime.auto_balance ? "支持自动分配" : "显式后端"}</div>
            <div className="mt-3 grid gap-3 lg:grid-cols-2">
              {runtime.backends.map(pool => (
                <div className="rounded border border-slate-200 p-3" key={pool.engine}>
                  <div className="flex justify-between gap-2 text-sm">
                    <span className="font-medium">{pool.engine === "openvino" ? "OpenVINO / VAD" : "CUDA Whisper / CTranslate2"}</span>
                    <span className={pool.configured ? "text-emerald-700" : "text-slate-500"}>{!pool.configured ? "未配置" : pool.running ? "执行中" : pool.queued ? "等待资源" : "空闲"}</span>
                  </div>
                  <div className="mt-2 text-xs text-slate-600">最近模型：{pool.last_model || "未加载"} · 设备：{pool.last_device || "-"}</div>
                  <div className="mt-3 grid grid-cols-3 gap-2 text-xs">
                    {[["等待", pool.queued], ["执行", pool.running], ["成功", pool.completed], ["失败", pool.failed], ["取消", pool.canceled], ["平均执行", pool.completed ? `${(pool.mean_ms/1000).toFixed(2)}s` : "-"], ["最近准入等待", pool.last_queue_wait_ms == null ? "-" : `${(pool.last_queue_wait_ms/1000).toFixed(2)}s`], ["累计准入等待", pool.total_queue_wait_ms == null ? "-" : `${(pool.total_queue_wait_ms/1000).toFixed(1)}s`], ["准入延期", pool.admission_expired ?? 0]].map(([label,value]) => (
                      <div key={label} className="rounded bg-slate-50 p-2"><div className="text-slate-500">{label}</div><div className="mt-1 text-sm font-medium">{value}</div></div>
                    ))}
                  </div>
                  <div className="mt-3 text-xs text-slate-600">
                    {pool.residents === null ? "常驻会话正在更新" : pool.residents.length ? pool.residents.map(r => <div key={r.pid ?? r.kind}>{r.model || r.kind} · {r.device} · PID {r.pid} · 空闲 {r.idle_seconds}s</div>) : pool.running ? "推理会话执行中" : "无空闲常驻会话"}
                  </div>
                </div>
              ))}
            </div>
            {runtime.cuda_overlap ? <div className="mt-3 rounded border p-3 text-xs text-slate-600">
              <div className="font-medium">V100 并行准入：{runtime.cuda_overlap.enabled ? "实验模式" : "独占模式"}</div>
              <div className="mt-1">规划预算：ASR {runtime.cuda_overlap.asr_mib} MiB · Demucs {runtime.cuda_overlap.demucs_mib} MiB · VoxCPM2 {runtime.cuda_overlap.voxcpm_mib} MiB · 安全余量 {runtime.cuda_overlap.reserve_mib} MiB</div>
              <div className="mt-1">预算为准入规划，并非 CUDA 硬显存分区。</div>
            </div> : null}
            {runtime.cuda_idle_seconds ? <div className="mt-2 text-xs text-slate-600">CUDA 模型空闲保留 {runtime.cuda_idle_seconds}s</div> : null}
            {runtime.cuda_adaptive ? <div className="mt-3 rounded border p-3 text-xs text-slate-600">
              <div className="font-medium">ASR 自适应突发：{runtime.cuda_adaptive.enabled ? "实验模式" : "关闭"}</div>
              <div className="mt-1">每组最多 {runtime.cuda_adaptive.max_windows} 个窗口 · {runtime.cuda_adaptive.budget_ms/1000}s 软预算 · 安全边界等待 {runtime.cuda_adaptive.drain_ms/1000}s · 配音冷却 {runtime.cuda_adaptive.cooldown_ms/1000}s</div>
              <div className="mt-1">请求 {runtime.cuda_adaptive.requested} · 独占成功 {runtime.cuda_adaptive.granted} · 回退并行 {runtime.cuda_adaptive.fallback} · 其他 {runtime.cuda_adaptive.other} · 剩余冷却 {(runtime.cuda_adaptive.cooldown_remaining_ms/1000).toFixed(1)}s</div>
            </div> : null}
            {runtime.cuda_runtime ? <div className="mt-3 rounded border p-3 text-xs text-slate-600">
              <div className="flex flex-wrap items-center justify-between gap-2">
                <span className="font-medium">CTranslate2 实时推理状态</span>
                <span className={runtime.cuda_runtime.busy ? "text-amber-700" : runtime.cuda_runtime.loaded ? "text-emerald-700" : "text-slate-500"}>
                  {runtime.cuda_runtime.busy ? "推理忙碌" : runtime.cuda_runtime.loaded ? "模型常驻" : runtime.cuda_runtime.resident ? "GPU 权重已卸载" : "模型未加载"}
                </span>
              </div>
              <div className="mt-1">模型 {runtime.cuda_runtime.model || "-"} · {runtime.cuda_runtime.device || "CUDA"} · {runtime.cuda_runtime.compute_type || "-"}</div>
              <div className="mt-1">Active batches {runtime.cuda_runtime.active_batches ?? "-"} · Queued batches {runtime.cuda_runtime.queued_batches ?? "-"} · Workers {runtime.cuda_runtime.workers ?? "-"}</div>
              <div className="mt-1">最近 Batch {runtime.cuda_runtime.last_batch_size ?? "-"} · 自适应目标 {runtime.cuda_runtime.adaptive_batch_size ?? "-"} · OOM 回退 {runtime.cuda_runtime.last_oom_retries ?? 0}</div>
              <div className="mt-1">批次检查点 命中 {runtime.cuda_runtime.last_batch_checkpoint_hits ?? 0} · 写入 {runtime.cuda_runtime.last_batch_checkpoint_writes ?? 0} · Encoder 复用 {runtime.cuda_runtime.last_encoder_retry?.batches ?? 0} 批</div>
              <div className="mt-1">GPU 等待 {(runtime.cuda_runtime.last_gpu_wait_ms ?? 0)/1000}s · 模型加载 {(runtime.cuda_runtime.last_model_load_ms ?? 0)/1000}s · 推理 {(runtime.cuda_runtime.last_inference_ms ?? 0)/1000}s · VAD {(runtime.cuda_runtime.last_vad_ms ?? 0)/1000}s</div>
              <div className="mt-1">最近窗口 {runtime.cuda_runtime.last_audio_seconds ?? 0}s / {(runtime.cuda_runtime.last_latency_ms ?? 0) / 1000}s · 字幕段 {runtime.cuda_runtime.last_segments ?? 0} · VAD 片段 {runtime.cuda_runtime.last_vad_segments ?? 0}</div>
              <div className="mt-1">语言 {runtime.cuda_runtime.last_language || "-"} · 语言置信度 {runtime.cuda_runtime.last_language_probability == null ? "-" : runtime.cuda_runtime.last_language_probability.toFixed(3)} · 低置信度重试区间 {runtime.cuda_runtime.last_retry_regions ?? 0}</div>
            </div> : null}
            {runtime.assignments?.length ? <div className="mt-3 rounded border p-3 text-xs">
              <div className="mb-2 font-medium">当前视频设备分配</div>
              {runtime.assignments.map(a => <div className="flex flex-wrap justify-between gap-2 py-1" key={a.task_id + a.engine}>
                <span className="font-mono">{a.task_id.slice(0,8)}</span><span>{a.engine}</span><span>{a.mode === "auto-local" ? "自动" : "指定"} · {a.reason}</span>
              </div>)}
            </div> : null}
            <div className="mt-2 text-xs text-slate-500">统计自管理进程启动起累计，包含 ASR 窗口及 VAD 请求；平均耗时含后端模型准备与推理，不含管理队列等待。</div>
          </>
        ) : <div className="mt-3 text-sm text-slate-500">管理进程未启动或当前版本尚未提供运行状态。</div>}
      </div>

      <div className="vr-section">
        <div className="flex items-center justify-between">
          <div className="text-sm font-semibold">当前配置（来自后端环境变量）</div>
          <button onClick={() => refresh()} className="rounded border px-3 py-2 text-sm hover:bg-slate-50">
            刷新
          </button>
        </div>
        {!settings ? (
          <div className="mt-2 text-sm text-slate-500">加载中…</div>
        ) : (
          <div className="mt-3 grid gap-3 lg:grid-cols-2">
            <div className="rounded border p-3">
              <div className="text-xs text-slate-500">默认 ASR 引擎</div>
              <div className="mt-1 text-sm font-medium">{settings.asr_engine}</div>
            </div>
            <div className="rounded border p-3">
              <div className="text-xs text-slate-500">CUDA Whisper 运行时</div>
              <div className={["mt-1 text-sm font-medium", settings.cuda_asr_installed ? "text-emerald-700" : "text-rose-700"].join(" ")}>{settings.cuda_asr_installed ? "已安装" : "未安装"}</div>
            </div>
            <div className="rounded border p-3 lg:col-span-2">
              <div className="text-xs text-slate-500">CTranslate2 模型目录</div>
              <div className="mt-1 break-all font-mono text-sm">{settings.whisper_model_dir}</div>
            </div>
            <div className="rounded border p-3">
              <div className="text-xs text-slate-500">当前模型</div>
              <div className="mt-1 break-all font-mono text-sm">{defaultModel || settings.whisper_model || "large-v3"}</div>
            </div>
            <div className="rounded border p-3">
              <div className="text-xs text-slate-500">CUDA 设备 / 精度</div>
              <div className="mt-1 font-mono text-sm">CUDA:0 · {cudaComputeType}</div>
            </div>
          </div>
        )}
        <div className="mt-3 text-xs text-slate-500">
          OpenVINO 与 CUDA Whisper 可分别选择；现有本地 CUDA 自动调度策略保持不变。
        </div>      </div>

      <div className="vr-section">
        <div className="text-sm font-semibold">默认 ASR 参数（存储在数据库）</div>
        <div className="mt-2 text-xs text-slate-500">
          当任务中选择 <span className="font-mono">engine=auto</span> / <span className="font-mono">language=auto</span> / 未指定 model 时，会使用这里的默认值。
        </div>

        {!asrDefaults ? <div className="mt-2 text-sm text-slate-500">加载中…</div> : null}
        {["cuda-whisper","auto-local"].includes(defaultEngine) ? (
          <div className="mt-3 grid gap-3 rounded border p-3 lg:grid-cols-2">
            <label className="block text-sm">
              CUDA 计算精度
              <select className="mt-1 block w-full rounded border px-2 py-2" value={cudaComputeType} onChange={(e) => setCudaComputeType(e.target.value)}>
                <option value="float16">FP16（生产基线）</option>
                <option value="int8_float16">INT8 权重 / FP16 计算（对照）</option>
              </select>
            </label>
            <label className="block text-sm">
              首轮 Beam size
              <input className="mt-1 block w-full rounded border px-2 py-2" type="number" min={1} max={8} value={cudaNumBeams} onChange={(e) => setCudaNumBeams(e.target.value)} />
            </label>
            <label className="block text-sm">
              初始 Batch Size
              <select className="mt-1 block w-full rounded border px-2 py-2" value={cudaBatchSize} onChange={(e) => setCudaBatchSize(e.target.value)}>
                <option value="1">1（最低显存）</option><option value="2">2</option><option value="4">4（默认）</option><option value="8">8</option>
              </select>
            </label>
            <label className="flex items-center gap-2 rounded border px-3 py-2 text-sm">
              <input type="checkbox" checked={cudaAutoBatch} onChange={(e) => setCudaAutoBatch(e.target.checked)} />
              自适应 Batch（2 / 4 / 8，OOM 自动降档）
            </label>
            <div className="text-xs text-slate-500 lg:col-span-2">CUDA 设备 0。自动模式连续成功后逐步扩容，显存不足时自动缩批；共享 Demucs / VoxCPM2 时根据实时空闲显存限制最大批次。关闭自动模式时使用指定批次。</div>
          </div>
        ) : null}

        <div className="mt-3 grid gap-3 lg:grid-cols-2">
          <label className="block">
            <div className="mb-1 text-xs text-slate-600">默认引擎</div>
            <select className="w-full rounded border px-3 py-2 text-sm" value={defaultEngine} onChange={(e) => {
              const next = e.target.value;
              if (next === "openvino" && defaultEngine !== next) { setDefaultModel("whisper-large-v3-int8-ov"); setOpenvinoDevice("GPU.0"); }
              else if (next === "auto-local" && (!defaultModel.trim() || defaultEngine === "openvino")) setDefaultModel("large-v3");
              else if (next === "cuda-whisper" && defaultEngine !== next) setDefaultModel("large-v3");
              else if (["openvino","cuda-whisper","auto-local"].includes(defaultEngine) && next !== defaultEngine) setDefaultModel("");
              setDefaultEngine(next);
            }}>

              <option value="openvino">OpenVINO（Intel Arc / CPU）</option>
              <option value="cuda-whisper">CUDA Whisper（NVIDIA / V100）</option>
              <option value="auto-local">本地 CUDA 自动调度</option>
              <option value="external-whisper">在线 Whisper（自建 faster-whisper / OpenAI 兼容）</option>
              <option value="groq-whisper">groq-whisper（GroqCloud，自动切片）</option>
              <option value="cloudflare-workers-ai">cloudflare-workers-ai（原生时间轴）</option>
              <option value="mock">mock</option>
            </select>
          </label>

          <label className="block">
            <div className="mb-1 text-xs text-slate-600">默认语言 <span className="font-mono text-[10px] text-slate-400">default_language</span></div>
            <input className="w-full rounded border px-3 py-2 text-sm" value={defaultLanguage} onChange={(e) => setDefaultLanguage(e.target.value)} placeholder="auto / zh / en ..." />
          </label>

          <label className="block lg:col-span-2">
            <div className="mb-1 text-xs text-slate-600">默认模型（size / repo id / 本地路径） <span className="font-mono text-[10px] text-slate-400">default_model</span></div>
            <input
              className="w-full rounded border px-3 py-2 text-sm"
              value={defaultModel}
              onChange={(e) => setDefaultModel(e.target.value)}
              placeholder={defaultEngine === "openvino" ? "whisper-large-v3-int8-ov / whisper-large-v3-fp16-ov / 本地 OpenVINO 模型目录" : "large-v3 / large-v3-turbo / CTranslate2 模型目录"}
            />
            <div className="mt-2 flex flex-wrap gap-2">
              {(defaultEngine === "openvino" ? ["whisper-large-v3-int8-ov", "whisper-large-v3-fp16-ov"] : knownSizes).map((s) => (
                <button
                  key={s}
                  type="button"
                  className="rounded border px-2 py-1 text-xs hover:bg-slate-50"
                  onClick={() => setDefaultModel(s)}
                >
                  {s}
                </button>
              ))}
              <button type="button" className="rounded border px-2 py-1 text-xs hover:bg-slate-50" onClick={() => setDefaultModel("")}>
                (use env default)
              </button>
            </div>
            {models && models.length > 0 ? (
              <div className="mt-2">
                <select
                  className="w-full rounded border px-3 py-2 text-sm"
                  value=""
                  onChange={(e) => setDefaultModel(e.target.value)}
                >
                  <option value="">选择本地模型目录…</option>
                  {models.map((m) => (
                    <option key={m.name} value={m.path}>
                      {m.name} · {m.path}
                    </option>
                  ))}
                </select>
              </div>
            ) : null}
            <div className="mt-2 text-xs text-slate-500">OpenVINO 使用导出的 Whisper IR 模型目录；CUDA Whisper 使用 CTranslate2 模型目录。</div>
          </label>

          {defaultEngine === "openvino" ? (
            <div className="rounded border border-sky-100 bg-sky-50/50 p-3 lg:col-span-2">
              <div className="text-sm font-medium">OpenVINO GenAI · {openvinoPool?.configured ? "运行时已就绪" : runtime ? "运行时不可用" : "状态检测中"}</div>
              <div className="mt-1 text-xs text-slate-600">A380 推理池 · 并发 {openvinoPool?.running ?? 0}/{openvinoPool?.max_concurrency ?? 1} · 可用槽位 {openvinoPool?.available_slots ?? 0} · 最近设备 {openvinoPool?.last_device || openvinoDevice} · 成功 {openvinoPool?.completed ?? 0} · 失败 {openvinoPool?.failed ?? 0}</div>
              <div className="mt-3 grid gap-3 lg:grid-cols-2">
                <label className="block text-sm">OpenVINO 模型精度<select className="mt-1 w-full rounded border px-3 py-2" value={defaultModel} onChange={e => setDefaultModel(e.target.value)}><option value="whisper-large-v3-int8-ov">Large-v3 INT8 · 推荐 · 双路推理</option><option value="whisper-large-v3-fp16-ov">Large-v3 FP16 · 单路推理</option></select></label>
                <label className="block text-sm">OpenVINO 设备<select className="mt-1 w-full rounded border px-3 py-2" value={openvinoDevice} onChange={e => setOpenvinoDevice(e.target.value)}><option value="GPU.0">GPU.0 · Intel Arc A380</option><option value="CPU">CPU</option></select></label>
                <label className="block text-sm">Beam 数<input type="number" min={1} max={16} className="mt-1 w-full rounded border px-3 py-2" value={openvinoNumBeams} onChange={e => setOpenvinoNumBeams(e.target.value)} /></label>
                <label className="block text-sm">最大生成 Tokens<input type="number" min={1} max={2048} className="mt-1 w-full rounded border px-3 py-2" value={openvinoMaxNewTokens} onChange={e => setOpenvinoMaxNewTokens(e.target.value)} /></label>
                <label className="block text-sm">VAD 阈值<input type="number" min={0.1} max={0.95} step={0.05} disabled={!openvinoVadEnabled} className="mt-1 w-full rounded border px-3 py-2" value={openvinoVadThreshold} onChange={e => setOpenvinoVadThreshold(e.target.value)} /></label>
                <label className="flex items-center gap-2 text-sm"><input type="checkbox" checked={openvinoVadEnabled} onChange={e => setOpenvinoVadEnabled(e.target.checked)} />启用 Silero VAD</label>
              </div>
              <div className="mt-2 text-xs text-slate-500">A380 默认使用 INT8；无渲染任务时可开放两路，渲染占用显卡时自动收紧为一路。FP16 保留为单路高精度选项，不改变 CUDA 参数。</div>
            </div>
          ) : null}

          {defaultEngine === "external-whisper" ? (
            <div className="rounded border border-amber-100 bg-amber-50/60 p-3 lg:col-span-2">
              <div className="text-sm font-medium text-slate-800">在线 Whisper（自建 faster-whisper / OpenAI 兼容）</div>
              <div className="mt-1 text-xs text-slate-600">
                填写 VideoRoll 生产机能够访问的 Whisper 服务地址。支持 `http://192.168.1.10:8000`、`http://192.168.1.10:8000/v1`，也可直接填写完整的 `/v1/audio/transcriptions` 地址。
              </div>
              <div className="mt-3 grid gap-3 lg:grid-cols-2">
                <label className="block lg:col-span-2">
                  <div className="mb-1 text-xs text-slate-600">服务地址 <span className="font-mono text-[10px] text-slate-400">external_whisper_base_url</span></div>
                  <input className="w-full rounded border px-3 py-2 text-sm" value={externalWhisperBaseUrl} onChange={(e) => setExternalWhisperBaseUrl(e.target.value)} placeholder="http://192.168.1.10:8000/v1" />
                  <div className="mt-1 text-xs text-slate-500">
                    请求由 subtitle-worker 发出；如果 faster-whisper 在另一台机器上，请填写生产机可达的 IP/域名，不要填写你浏览器电脑的 127.0.0.1。
                  </div>
                </label>
                <label className="block lg:col-span-2">
                  <div className="mb-1 text-xs text-slate-600">API Key（可选，仅保存不回显） <span className="font-mono text-[10px] text-slate-400">external_whisper_api_key</span></div>
                  <input type="password" className="w-full rounded border px-3 py-2 text-sm" value={externalWhisperApiKey} onChange={(e) => setExternalWhisperApiKey(e.target.value)} placeholder={asrDefaults?.external_whisper_api_key_set ? "已设置（留空则继续使用已保存 Key）" : "本地服务无需鉴权可留空"} />
                </label>
                <label className="block">
                  <div className="mb-1 text-xs text-slate-600">模型名 <span className="font-mono text-[10px] text-slate-400">external_whisper_model</span></div>
                  <input className="w-full rounded border px-3 py-2 text-sm" value={externalWhisperModel} onChange={(e) => setExternalWhisperModel(e.target.value)} placeholder="whisper-1" />
                  <div className="mt-1 text-xs text-slate-500">服务端固定模型时保持默认 `whisper-1` 即可；如果你的服务要求指定模型 ID，可在这里填写。</div>
                </label>
                <label className="block">
                  <div className="mb-1 text-xs text-slate-600">推理 Batch Size</div>
                  <input type="number" min={1} max={32} className="w-full rounded border px-3 py-2 text-sm" value={externalWhisperBatchSize} onChange={(e) => setExternalWhisperBatchSize(e.target.value)} />
                  <div className="mt-1 text-xs text-slate-500">字幕优先建议 1。大于 1 会启用 batched pipeline，吞吐更高但上游 segment 往往更粗。</div>
                </label>
                <label className="block">
                  <div className="mb-1 text-xs text-slate-600">服务端最大并发</div>
                  <input type="number" min={1} max={8} className="w-full rounded border px-3 py-2 text-sm" value={externalWhisperMaxConcurrency} onChange={(e) => setExternalWhisperMaxConcurrency(e.target.value)} />
                  <div className="mt-1 text-xs text-slate-500">跨任务共享的在线 Whisper 推理准入槽位，默认 1；只有服务端有足够 GPU 显存/worker 时才提高。</div>
                </label>
                <label className="block">
                  <div className="mb-1 text-xs text-slate-600">语义分段硬上限（秒）</div>
                  <input type="number" min={1} max={30} step={0.5} className="w-full rounded border px-3 py-2 text-sm" value={externalWhisperMaxSegmentSeconds} onChange={(e) => setExternalWhisperMaxSegmentSeconds(e.target.value)} />
                  <div className="mt-1 text-xs text-slate-500">不是固定切片长度。系统优先按句末标点、语音停顿和弱标点找自然边界，仅在没有合适边界时用该值兜底。</div>
                </label>
                <label className="block">
                  <div className="mb-1 text-xs text-slate-600">语义分段硬上限（字符）</div>
                  <input type="number" min={10} max={500} className="w-full rounded border px-3 py-2 text-sm" value={externalWhisperMaxSegmentChars} onChange={(e) => setExternalWhisperMaxSegmentChars(e.target.value)} />
                </label>
                <label className="flex items-center gap-2 self-end rounded border border-slate-200 px-3 py-2">
                  <input type="checkbox" checked={externalWhisperVadEnabled} onChange={(e) => setExternalWhisperVadEnabled(e.target.checked)} />
                  <span className="text-sm text-slate-700">启用服务端 VAD</span>
                </label>
                <label className="block">
                  <div className="mb-1 text-xs text-slate-600">VAD 阈值</div>
                  <input type="number" min={0.1} max={0.95} step={0.05} className="w-full rounded border px-3 py-2 text-sm" value={externalWhisperVadThreshold} onChange={(e) => setExternalWhisperVadThreshold(e.target.value)} />
                </label>
                <label className="block">
                  <div className="mb-1 text-xs text-slate-600">最短静音（ms）</div>
                  <input type="number" min={50} max={5000} step={10} className="w-full rounded border px-3 py-2 text-sm" value={externalWhisperMinSilenceMs} onChange={(e) => setExternalWhisperMinSilenceMs(e.target.value)} />
                  <div className="mt-1 text-xs text-slate-500">默认 2000ms。VAD 只负责过滤真正的长静音；较短停顿会保留给字幕语义边界评分器使用。</div>
                </label>
                <label className="block">
                  <div className="mb-1 text-xs text-slate-600">Speech Pad（ms）</div>
                  <input type="number" min={0} max={2000} step={10} className="w-full rounded border px-3 py-2 text-sm" value={externalWhisperSpeechPadMs} onChange={(e) => setExternalWhisperSpeechPadMs(e.target.value)} />
                  <div className="mt-1 text-xs text-slate-500">默认 400ms，与 faster-whisper 的保守 VAD 路径一致，降低句首句尾被裁掉的风险。</div>
                </label>
                <label className="flex items-center gap-2 rounded border border-slate-200 px-3 py-2 lg:col-span-2">
                  <input type="checkbox" checked={externalWhisperConditionOnPreviousText} onChange={(e) => setExternalWhisperConditionOnPreviousText(e.target.checked)} />
                  <span className="text-sm text-slate-700">继承上一片段文本上下文（默认开启；连续语音更连贯，仍配合 no-speech / hallucination 过滤）</span>
                </label>
                <div className="flex items-end">
                  <button
                    type="button"
                    disabled={externalWhisperTestBusy}
                    className="rounded border px-3 py-2 text-sm hover:bg-white disabled:opacity-50"
                    onClick={async () => {
                      setExternalWhisperTestBusy(true);
                      setExternalWhisperTestResult(null);
                      setError(null);
                      try {
                        const result = await fetchJson<ExternalWhisperTestResponse>(`${ORCHESTRATOR_URL}/subtitle/asr/external/test`, {
                          method: "POST",
                          headers: { "Content-Type": "application/json" },
                          body: JSON.stringify({
                            base_url: externalWhisperBaseUrl,
                            api_key: externalWhisperApiKey,
                            model: externalWhisperModel,
                            batch_size: Math.min(32, Math.max(1, Number.parseInt(externalWhisperBatchSize || "1", 10) || 1)),
                            vad_enabled: externalWhisperVadEnabled,
                            vad_threshold: Math.min(0.95, Math.max(0.1, Number.parseFloat(externalWhisperVadThreshold || "0.5") || 0.5)),
                            min_silence_ms: Math.min(5000, Math.max(50, Number.parseInt(externalWhisperMinSilenceMs || "2000", 10) || 2000)),
                            speech_pad_ms: Math.min(2000, Math.max(0, Number.parseInt(externalWhisperSpeechPadMs || "400", 10) || 400)),
                            condition_on_previous_text: externalWhisperConditionOnPreviousText,
                            max_segment_seconds: Math.min(30, Math.max(1, Number.parseFloat(externalWhisperMaxSegmentSeconds || "12") || 12)),
                            max_segment_chars: Math.min(500, Math.max(10, Number.parseInt(externalWhisperMaxSegmentChars || "120", 10) || 120)),
                          }),
                        });
                        setExternalWhisperTestResult(result);
                      } catch (e: unknown) {
                        setExternalWhisperTestResult({
                          ok: false,
                          elapsed_ms: 0,
                          text: "",
                          segments: 0,
                          longest_segment_seconds: 0,
                          longest_segment_chars: 0,
                          error: e instanceof Error ? e.message : String(e),
                        });
                      } finally {
                        setExternalWhisperTestBusy(false);
                      }
                    }}
                  >
                    {externalWhisperTestBusy ? "测试中…" : "测试在线 Whisper"}
                  </button>
                </div>
              </div>
              {externalWhisperTestResult ? (
                <div className="mt-3 rounded-lg border border-slate-200 bg-slate-50 p-3 text-xs">
                  <div className={externalWhisperTestResult.ok ? "text-emerald-700" : "text-rose-700"}>{externalWhisperTestResult.ok ? "连接成功" : "测试失败"} · {externalWhisperTestResult.elapsed_ms}ms</div>
                  {externalWhisperTestResult.ok ? (
                    <div className="mt-1 text-slate-600">
                      segments: {externalWhisperTestResult.segments} · 最长 {externalWhisperTestResult.longest_segment_seconds.toFixed(2)}s · 最长 {externalWhisperTestResult.longest_segment_chars} 字符
                    </div>
                  ) : null}
                  {externalWhisperTestResult.text ? <div className="mt-1 break-all text-slate-700">返回：{externalWhisperTestResult.text}</div> : null}
                  {externalWhisperTestResult.error ? <div className="mt-1 break-all text-rose-700">{externalWhisperTestResult.error}</div> : null}
                </div>
              ) : null}
            </div>
          ) : null}

          {defaultEngine === "cloudflare-workers-ai" ? (
            <div className="rounded border border-sky-100 bg-sky-50/60 p-3 lg:col-span-2">
              <div className="text-sm font-medium text-slate-800">Cloudflare Workers AI（原生 ASR）</div>
              <div className="mt-1 text-xs text-slate-600">
                直接调用 Cloudflare `/ai/run`，解析模型返回的 segments；推荐使用 `@cf/openai/whisper-large-v3-turbo` 以获得时间轴。
              </div>
              <div className="mt-3 grid gap-3 lg:grid-cols-2">
                <label className="block">
                  <div className="mb-1 text-xs text-slate-600">Cloudflare Account ID</div>
                  <input className="w-full rounded border px-3 py-2 text-sm" value={cloudflareAccountId} onChange={(e) => setCloudflareAccountId(e.target.value)} placeholder="Cloudflare Account ID" />
                </label>
                <label className="block">
                  <div className="mb-1 text-xs text-slate-600">Cloudflare ASR 模型</div>
                  <input className="w-full rounded border px-3 py-2 text-sm" value={cloudflareModel} onChange={(e) => setCloudflareModel(e.target.value)} placeholder="@cf/openai/whisper-large-v3-turbo" />
                </label>
                <label className="block lg:col-span-2">
                  <div className="mb-1 text-xs text-slate-600">Cloudflare API Token（仅保存，不回显）</div>
                  <input type="password" className="w-full rounded border px-3 py-2 text-sm" value={cloudflareApiKey} onChange={(e) => setCloudflareApiKey(e.target.value)} placeholder={asrDefaults?.cloudflare_workers_ai_api_key_set ? "已设置（留空则不修改）" : "Cloudflare API Token"} />
                </label>
                <div className="flex items-end">
                  <button
                    type="button"
                    disabled={cloudflareTestBusy}
                    className="rounded border px-3 py-2 text-sm hover:bg-white disabled:opacity-50"
                    onClick={async () => {
                      setCloudflareTestBusy(true);
                      setCloudflareTestResult(null);
                      setError(null);
                      try {
                        const result = await fetchJson<CloudflareWorkersAITestResponse>(`${ORCHESTRATOR_URL}/subtitle/asr/cloudflare/test`, {
                          method: "POST",
                          headers: { "Content-Type": "application/json" },
                          body: JSON.stringify({ account_id: cloudflareAccountId, api_key: cloudflareApiKey, model: cloudflareModel }),
                        });
                        setCloudflareTestResult(result);
                      } catch (e: unknown) {
                        setCloudflareTestResult({ ok: false, elapsed_ms: 0, text: "", segments: 0, error: e instanceof Error ? e.message : String(e) });
                      } finally {
                        setCloudflareTestBusy(false);
                      }
                    }}
                  >
                    {cloudflareTestBusy ? "测试中…" : "测试 Cloudflare ASR"}
                  </button>
                </div>
              </div>
              {cloudflareTestResult ? (
                <div className="mt-3 rounded-lg border border-slate-200 bg-slate-50 p-3 text-xs">
                  <div className={cloudflareTestResult.ok ? "text-emerald-700" : "text-rose-700"}>{cloudflareTestResult.ok ? "连接成功" : "测试失败"} · {cloudflareTestResult.elapsed_ms}ms · segments={cloudflareTestResult.segments}</div>
                  {cloudflareTestResult.text ? <div className="mt-1 break-all text-slate-700">返回：{cloudflareTestResult.text}</div> : null}
                  {cloudflareTestResult.error ? <div className="mt-1 break-all text-rose-700">{cloudflareTestResult.error}</div> : null}
                </div>
              ) : null}
            </div>
          ) : null}

          {defaultEngine === "groq-whisper" ? (
            <div className="rounded border border-orange-100 bg-orange-50/60 p-3 lg:col-span-2">
              <div className="text-sm font-medium text-slate-800">GroqCloud Whisper（专用接入）</div>
              <div className="mt-1 text-xs text-slate-600">
                调用 Groq 的 `/openai/v1/audio/transcriptions`。音频会按固定 45 秒转为无损 FLAC 分片，并保留 5 秒重叠；网络断开或上游 5xx/524 时每片最多重试 5 次。成功分片会保存检查点，点击“继续字幕”可从失败分片继续，并合并原始时间轴。
              </div>
              <div className="mt-3 grid gap-3 lg:grid-cols-2">
                <label className="block lg:col-span-2">
                  <div className="mb-1 text-xs text-slate-600">Groq API Key（仅保存，不回显）</div>
                  <input type="password" className="w-full rounded border px-3 py-2 text-sm" value={groqWhisperApiKey} onChange={(e) => setGroqWhisperApiKey(e.target.value)} placeholder={asrDefaults?.groq_whisper_api_key_set ? "已设置（留空则不修改）" : "gsk_..."} />
                </label>
                <label className="block">
                  <div className="mb-1 text-xs text-slate-600">Groq Whisper 模型</div>
                  <select className="w-full rounded border px-3 py-2 text-sm" value={groqWhisperModel} onChange={(e) => setGroqWhisperModel(e.target.value)}>
                    <option value="whisper-large-v3-turbo">whisper-large-v3-turbo（推荐）</option>
                    <option value="whisper-large-v3">whisper-large-v3（高准确率）</option>
                  </select>
                </label>
                <div className="flex items-end">
                  <button
                    type="button"
                    disabled={groqWhisperTestBusy}
                    className="rounded border px-3 py-2 text-sm hover:bg-white disabled:opacity-50"
                    onClick={async () => {
                      setGroqWhisperTestBusy(true);
                      setGroqWhisperTestResult(null);
                      setError(null);
                      try {
                        const result = await fetchJson<GroqWhisperTestResponse>(`${ORCHESTRATOR_URL}/subtitle/asr/groq/test`, {
                          method: "POST",
                          headers: { "Content-Type": "application/json" },
                          body: JSON.stringify({ api_key: groqWhisperApiKey, model: groqWhisperModel }),
                        });
                        setGroqWhisperTestResult(result);
                      } catch (e: unknown) {
                        setGroqWhisperTestResult({ ok: false, elapsed_ms: 0, text: "", segments: 0, error: e instanceof Error ? e.message : String(e) });
                      } finally {
                        setGroqWhisperTestBusy(false);
                      }
                    }}
                  >
                    {groqWhisperTestBusy ? "测试中…" : "测试 Groq ASR"}
                  </button>
                </div>
              </div>
              {groqWhisperTestResult ? (
                <div className="mt-3 rounded-lg border border-slate-200 bg-slate-50 p-3 text-xs">
                  <div className={groqWhisperTestResult.ok ? "text-emerald-700" : "text-rose-700"}>{groqWhisperTestResult.ok ? "连接成功" : "测试失败"} · {groqWhisperTestResult.elapsed_ms}ms · segments={groqWhisperTestResult.segments}</div>
                  {groqWhisperTestResult.text ? <div className="mt-1 break-all text-slate-700">返回：{groqWhisperTestResult.text}</div> : null}
                  {groqWhisperTestResult.error ? <div className="mt-1 break-all text-rose-700">{groqWhisperTestResult.error}</div> : null}
                </div>
              ) : null}
            </div>
          ) : null}

          {["cuda-whisper", "auto-local"].includes(defaultEngine) ? (
            <div className="rounded border border-sky-100 bg-sky-50/50 p-3 lg:col-span-2">
              <div className="text-sm font-medium text-slate-800">CUDA Whisper VAD、语言检测与质量控制</div>
              <div className="mt-1 text-xs text-slate-600">以下参数独立于 OpenVINO。首轮批量识别保留词级时间戳；低置信度区域最多进行一次受控重识别，失败时保留首轮结果。</div>
              <div className="mt-3 grid gap-3 lg:grid-cols-2">
                <label className="flex items-center gap-2 rounded border border-slate-200 px-3 py-2 text-sm">
                  <input type="checkbox" checked={cudaVadEnabled} onChange={(e) => setCudaVadEnabled(e.target.checked)} />
                  启用 Silero VAD
                </label>
                <label className="block text-sm">
                  VAD 阈值
                  <input type="number" min={0.1} max={0.95} step={0.05} disabled={!cudaVadEnabled} className="mt-1 w-full rounded border px-3 py-2 disabled:bg-slate-100" value={cudaVadThreshold} onChange={(e) => setCudaVadThreshold(e.target.value)} />
                </label>
                <label className="block text-sm">
                  最短静音（ms）
                  <input type="number" min={50} max={5000} step={10} disabled={!cudaVadEnabled} className="mt-1 w-full rounded border px-3 py-2 disabled:bg-slate-100" value={cudaVadMinSilenceMs} onChange={(e) => setCudaVadMinSilenceMs(e.target.value)} />
                </label>
                <label className="block text-sm">
                  Speech Pad（ms）
                  <input type="number" min={0} max={2000} step={10} disabled={!cudaVadEnabled} className="mt-1 w-full rounded border px-3 py-2 disabled:bg-slate-100" value={cudaVadSpeechPadMs} onChange={(e) => setCudaVadSpeechPadMs(e.target.value)} />
                </label>
                <label className="block text-sm">
                  最短语音（ms）
                  <input type="number" min={0} max={1000} step={10} disabled={!cudaVadEnabled} className="mt-1 w-full rounded border px-3 py-2 disabled:bg-slate-100" value={cudaVadMinSpeechMs} onChange={(e) => setCudaVadMinSpeechMs(e.target.value)} />
                </label>
                <label className="block text-sm">
                  语言检测阈值
                  <input type="number" min={0.1} max={0.99} step={0.05} className="mt-1 w-full rounded border px-3 py-2" value={cudaLanguageDetectionThreshold} onChange={(e) => setCudaLanguageDetectionThreshold(e.target.value)} />
                </label>
                <label className="block text-sm">
                  语言检测片段数
                  <input type="number" min={1} max={10} step={1} className="mt-1 w-full rounded border px-3 py-2" value={cudaLanguageDetectionSegments} onChange={(e) => setCudaLanguageDetectionSegments(e.target.value)} />
                </label>
                <label className="flex items-center gap-2 rounded border border-slate-200 px-3 py-2 text-sm">
                  <input type="checkbox" checked={cudaRetryLowConfidence} onChange={(e) => setCudaRetryLowConfidence(e.target.checked)} />
                  低置信度区域单次重试
                </label>
                <label className="block text-sm">
                  重试 Beam size
                  <input type="number" min={2} max={5} step={1} disabled={!cudaRetryLowConfidence} className="mt-1 w-full rounded border px-3 py-2 disabled:bg-slate-100" value={cudaRetryBeamSize} onChange={(e) => setCudaRetryBeamSize(e.target.value)} />
                </label>
                <label className="block text-sm">
                  静音幻觉保护阈值（秒，仅二次识别）
                  <input type="number" min={0.5} max={5} step={0.1} className="mt-1 w-full rounded border px-3 py-2" value={cudaHallucinationSilenceThreshold} onChange={(e) => setCudaHallucinationSilenceThreshold(e.target.value)} />
                </label>
                <label className="flex items-center gap-2 rounded border border-slate-200 px-3 py-2 text-sm">
                  <input type="checkbox" checked={cudaBatchCheckpointEnabled} onChange={(e) => setCudaBatchCheckpointEnabled(e.target.checked)} />
                  持久化 GPU 批次检查点
                </label>
                <label className="flex items-center gap-2 rounded border border-slate-200 px-3 py-2 text-sm">
                  <input type="checkbox" checked={cudaMultilingual} onChange={(e) => setCudaMultilingual(e.target.checked)} />
                  多语言逐片段检测（自动语言时）
                </label>
                <label className="flex items-center gap-2 rounded border border-slate-200 px-3 py-2 text-sm">
                  <input type="checkbox" checked={cudaEncoderRetryEnabled} onChange={(e) => setCudaEncoderRetryEnabled(e.target.checked)} />
                  Encoder 复用重试（实验，GPU 独占）
                </label>
                <label className="block text-sm">
                  GPU 空闲卸载秒数（0 为关闭，15–300 秒）
                  <input type="number" min={0} max={300} step={15} className="mt-1 w-full rounded border px-3 py-2" value={cudaIdleUnloadSeconds} onChange={(e) => setCudaIdleUnloadSeconds(e.target.value)} />
                </label>
                <label className="block text-sm">
                  重复惩罚（1 为关闭）
                  <input type="number" min={1} max={1.5} step={0.05} className="mt-1 w-full rounded border px-3 py-2" value={cudaRepetitionPenalty} onChange={(e) => setCudaRepetitionPenalty(e.target.value)} />
                </label>
                <label className="block text-sm">
                  禁止重复 N-gram（0 为关闭）
                  <input type="number" min={0} max={10} step={1} className="mt-1 w-full rounded border px-3 py-2" value={cudaNoRepeatNgramSize} onChange={(e) => setCudaNoRepeatNgramSize(e.target.value)} />
                </label>
                <label className="block lg:col-span-2">
                  Hotwords（逗号分隔，最多 500 字符）
                  <input className="mt-1 w-full rounded border px-3 py-2" maxLength={500} value={cudaHotwords} onChange={(e) => setCudaHotwords(e.target.value)} placeholder="人物名,游戏名,专业术语" />
                </label>
                <label className="block lg:col-span-2">
                  Initial Prompt（最多 1000 字符）
                  <textarea className="mt-1 w-full rounded border px-3 py-2" rows={3} maxLength={1000} value={cudaInitialPrompt} onChange={(e) => setCudaInitialPrompt(e.target.value)} placeholder="简要描述视频主题、人物和专有名词，避免粘贴整段摘要" />
                </label>
              </div>
              <div className="mt-2 text-xs text-slate-500">Hotwords 用于术语提示；Initial Prompt 用于短上下文提示。语言置信度会随每个窗口写入诊断日志。</div>
            </div>
          ) : null}

          <label className="block lg:col-span-2">
            <div className="mb-1 text-xs text-slate-600">模型下载代理</div>
            <div className="flex items-center gap-2">
              <input
                className="w-full flex-1 rounded border px-3 py-2 text-sm"
                value={modelDownloadProxy}
                onChange={(e) => setModelDownloadProxy(e.target.value)}
                placeholder="http://127.0.0.1:7890 / socks5://127.0.0.1:1080"
              />
              <button
                type="button"
                disabled={proxyTestBusy}
                className="rounded border px-3 py-2 text-sm hover:bg-slate-50 disabled:opacity-50"
                onClick={async () => {
                  setProxyTestBusy(true);
                  setProxyTestResult(null);
                  setError(null);
                  try {
                    const res = await fetchJson<ModelProxyTestResponse>(`${ORCHESTRATOR_URL}/subtitle/models/proxy/test`, {
                      method: "POST",
                      headers: { "Content-Type": "application/json" },
                      body: JSON.stringify({
                        proxy: modelDownloadProxy.trim() ? modelDownloadProxy.trim() : null,
                        url: "https://huggingface.co/robots.txt",
                      }),
                    });
                    setProxyTestResult(res);
                  } catch (e: unknown) {
                    setError(e instanceof Error ? e.message : String(e));
                  } finally {
                    setProxyTestBusy(false);
                  }
                }}
              >
                {proxyTestBusy ? "检测中…" : "检测"}
              </button>
            </div>
            <div className="mt-1 text-xs text-slate-500">
              用于 ASR 设置 的模型下载/任务自动下载模型。留空=不使用代理。
            </div>
            {proxyTestResult ? (
              <div className="mt-2 rounded border p-3 text-sm">
                <div className="flex flex-wrap items-center gap-2">
                  <div className={proxyTestResult.ok ? "text-emerald-700" : "text-rose-700"}>{proxyTestResult.ok ? "OK" : "FAILED"}</div>
                  <div className="text-slate-600">status={proxyTestResult.status_code ?? "-"}</div>
                  <div className="text-slate-600">elapsed={proxyTestResult.elapsed_ms}ms</div>
                </div>
                <div className="mt-2 text-xs text-slate-600 break-all">url: {proxyTestResult.url}</div>
                <div className="mt-1 text-xs text-slate-600 break-all">proxy: {proxyTestResult.used_proxy ?? "(none)"}</div>
                {proxyTestResult.error ? <div className="mt-2 text-xs text-rose-700 break-all">{proxyTestResult.error}</div> : null}
              </div>
            ) : null}
          </label>
        </div>

      </div>

      <div className="vr-section">
        <div className="text-sm font-semibold">本地模型（后端目录）</div>
        {!models ? <div className="mt-2 text-sm text-slate-500">加载中…</div> : null}
        {models && models.length === 0 ? <div className="mt-2 text-sm text-slate-500">暂无</div> : null}
        {models && models.length > 0 ? (
          <div className="mt-2 overflow-auto">
            <table className="min-w-full text-left text-sm">
              <thead className="text-xs text-slate-500">
                <tr>
                  <th className="py-2 pr-3">Name</th>
                  <th className="py-2 pr-3">Size</th>
                  <th className="py-2 pr-3">Path</th>
                  <th className="py-2 pr-3">Actions</th>
                </tr>
              </thead>
              <tbody>
                {models.map((m) => (
                  <tr key={m.name} className="border-t">
                    <td className="py-2 pr-3 font-mono text-xs">{m.name}</td>
                    <td className="py-2 pr-3 text-xs">{formatBytes(m.size_bytes)}</td>
                    <td className="py-2 pr-3 font-mono text-xs">{m.path}</td>
                    <td className="py-2 pr-3">
                      <button
                        disabled={busy}
                        className="rounded border border-rose-300 px-2 py-1 text-xs text-rose-700 hover:bg-rose-50 disabled:opacity-50"
                        onClick={async () => {
                          const ok = await confirm({
                            title: "删除模型",
                            message: `确定删除模型：${m.name} ?`,
                            confirmLabel: "删除",
                            tone: "danger",
                          });
                          if (!ok) return;
                          setBusy(true);
                          setError(null);
                          try {
                            await fetchJson(`${ORCHESTRATOR_URL}/subtitle/models/${encodeURIComponent(m.name)}`, { method: "DELETE" });
                            await refresh();
                          } catch (e: unknown) {
                            setError(e instanceof Error ? e.message : String(e));
                          } finally {
                            setBusy(false);
                          }
                        }}
                      >
                        Delete
                      </button>
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
          </div>
        ) : null}
      </div>

      <div className="vr-section">
        <div className="text-sm font-semibold">下载模型（从 Hugging Face）</div>
        <div className="mt-2 text-xs text-slate-500">CUDA Whisper 使用 CTranslate2 模型；OpenVINO 使用 OpenVINO IR 模型。模型下载到 ASR 模型根目录，不会自动替换当前生产模型。</div>
        <div className="mt-3 grid gap-3 lg:grid-cols-2">
          <label className="block">
            <div className="mb-1 text-xs text-slate-600">engine</div>
            <select className="w-full rounded border px-3 py-2 text-sm" value={downloadEngine} onChange={(e) => { const next = e.target.value; setDownloadEngine(next); if (next === "openvino" && !openvinoSizes.includes(downloadModel)) setDownloadModel("large-v3"); }}>

              <option value="openvino">openvino（OpenVINO GenAI）</option>
              <option value="cuda-whisper">cuda-whisper（CTranslate2 / NVIDIA CUDA）</option>
            </select>
          </label>
          <label className="block">
            <div className="mb-1 text-xs text-slate-600">model</div>
            <input className="w-full rounded border px-3 py-2 text-sm" value={downloadModel} onChange={(e) => setDownloadModel(e.target.value)} />
            <div className="mt-2 flex flex-wrap gap-2">
              {(downloadEngine === "openvino" ? openvinoSizes : knownSizes).map((s) => (
                <button
                  key={s}
                  type="button"
                  className="rounded border px-2 py-1 text-xs hover:bg-slate-50"
                  onClick={() => setDownloadModel(s)}
                >
                  {s}
                </button>
              ))}
            </div>
          </label>
          <label className="block">
            <div className="mb-1 text-xs text-slate-600">name（本地目录名，可选）</div>
            <input
              className="w-full rounded border px-3 py-2 text-sm"
              placeholder={downloadEngine === "cuda-whisper" ? "large-v3 / large-v3-turbo" : "本地目录名"}
              value={downloadName}
              onChange={(e) => setDownloadName(e.target.value)}
            />
          </label>
          <label className="block">
            <div className="mb-1 text-xs text-slate-600">revision（可选）</div>
            <input className="w-full rounded border px-3 py-2 text-sm" placeholder="main / commit sha" value={downloadRevision} onChange={(e) => setDownloadRevision(e.target.value)} />
          </label>
          <label className="flex items-center gap-2 text-sm">
            <input type="checkbox" checked={downloadForce} onChange={(e) => setDownloadForce(e.target.checked)} />
            force（覆盖同名目录）
          </label>
        </div>
        <div className="mt-3">
          <button
            disabled={busy}
            className="rounded bg-slate-900 px-3 py-2 text-sm text-white hover:bg-slate-800 disabled:opacity-50"
            onClick={async () => {
              setBusy(true);
              setError(null);
              try {
                await fetchJson(`${ORCHESTRATOR_URL}/subtitle/models/download`, {
                  method: "POST",
                  headers: { "Content-Type": "application/json" },
                  body: JSON.stringify({
                    engine: downloadEngine,
                    model: downloadModel.trim(),
                    name: downloadName.trim() ? downloadName.trim() : null,
                    revision: downloadRevision.trim() ? downloadRevision.trim() : null,
                    force: downloadForce,
                  }),
                });
                setDownloadName("");
                setDownloadRevision("");
                await refresh();
              } catch (e: unknown) {
                setError(e instanceof Error ? e.message : String(e));
              } finally {
                setBusy(false);
              }
            }}
          >
            {busy ? "下载中…" : "开始下载"}
          </button>
        </div>
      </div>

      <div className="vr-section">
        <div className="text-sm font-semibold">上传模型（zip）</div>
        <div className="mt-2 text-xs text-slate-500">
          上传一个 zip 包。解压后应为已导出的 OpenVINO Whisper 模型目录。目录名仅允许字母数字与 `._-`。
        </div>
        <div className="mt-3 grid gap-3 lg:grid-cols-2">
          <label className="block">
            <div className="mb-1 text-xs text-slate-600">name</div>
            <input className="w-full rounded border px-3 py-2 text-sm" value={uploadName} onChange={(e) => setUploadName(e.target.value)} />
          </label>
          <label className="block">
            <div className="mb-1 text-xs text-slate-600">file.zip</div>
            <input type="file" accept=".zip" onChange={(e) => setUploadFile(e.target.files?.[0] ?? null)} />
          </label>
        </div>
        <div className="mt-3">
          <button
            disabled={busy || !uploadFile || !uploadName.trim()}
            className="rounded bg-slate-900 px-3 py-2 text-sm text-white hover:bg-slate-800 disabled:opacity-50"
            onClick={async () => {
              setBusy(true);
              setError(null);
              try {
                const fd = new FormData();
                if (!uploadFile) throw new Error("no file selected");
                fd.append("file", uploadFile, uploadFile.name);
                await fetchJson(`${ORCHESTRATOR_URL}/subtitle/models/upload?name=${encodeURIComponent(uploadName.trim())}`, {
                  method: "POST",
                  body: fd,
                });
                setUploadFile(null);
                setUploadName("");
                await refresh();
              } catch (e: unknown) {
                setError(e instanceof Error ? e.message : String(e));
              } finally {
                setBusy(false);
              }
            }}
          >
            {busy ? "上传中…" : "上传"}
          </button>
        </div>
      </div>

      <div className="rounded-lg border border-slate-200 bg-slate-50 p-4 text-xs text-slate-600">
        <div className="font-semibold text-slate-700">如何在任务里使用本地模型？</div>
        <div className="mt-2">
          任务详情可显式选择 openvino 或 cuda-whisper，或使用系统默认引擎。auto-local 保留现有 CUDA 自动调度策略。
        </div>
      </div>
      <SettingsSaveBar
        dirty={isDefaultsDirty}
        busy={busy}
        onSave={saveDefaults}
        onDiscard={discardDefaults}
        saveLabel="保存默认 ASR"
        dirtyLabel="有未保存的 ASR 默认配置"
      />
    </div>
  );
}
