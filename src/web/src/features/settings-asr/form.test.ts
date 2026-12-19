import { describe, expect, it } from "vitest";

import { asrFormReducer, initialASRForm, type ASRDefaults } from "./form";

const defaults: ASRDefaults = {
  default_engine: "cuda-whisper",
  default_language: "en",
  default_model: "/DATA/videoroll/data/models/whisper/large-v3",
  cuda_compute_type: "float16",
  cuda_num_beams: 1,
  cuda_batch_size: 4,
  cuda_auto_batch: true,
  cuda_vad_enabled: true,
  cuda_vad_threshold: 0.55,
  cuda_vad_min_silence_ms: 500,
  cuda_vad_speech_pad_ms: 300,
  cuda_vad_min_speech_ms: 120,
  cuda_language_detection_threshold: 0.65,
  cuda_language_detection_segments: 3,
  cuda_hotwords: "术语,人名",
  cuda_initial_prompt: "本视频关于电子设备",
  cuda_retry_low_confidence: true,
  cuda_retry_beam_size: 3,
  cuda_hallucination_silence_threshold: 1.7,
  cuda_batch_checkpoint_enabled: false,
  cuda_multilingual: true,
  cuda_encoder_retry_enabled: true,
  cuda_idle_unload_seconds: 30,
  cuda_repetition_penalty: 1.1,
  cuda_no_repeat_ngram_size: 4,
  openvino_device: "GPU.0",
  openvino_num_beams: 3,
  openvino_max_new_tokens: 512,
  openvino_vad_enabled: false,
  openvino_vad_threshold: 0.42,
  model_download_proxy: "http://proxy.example",
  external_whisper_base_url: "https://whisper.example/v1",
  external_whisper_model: "whisper-1",
  external_whisper_api_key_set: true,
  external_whisper_batch_size: 1,
  external_whisper_max_concurrency: 2,
  external_whisper_vad_enabled: true,
  external_whisper_vad_threshold: 0.5,
  external_whisper_min_silence_ms: 2000,
  external_whisper_speech_pad_ms: 400,
  external_whisper_condition_on_previous_text: true,
  external_whisper_max_segment_seconds: 12,
  external_whisper_max_segment_chars: 120,
  groq_whisper_model: "whisper-large-v3-turbo",
  groq_whisper_api_key_set: true,
  cloudflare_workers_ai_account_id: "acct",
  cloudflare_workers_ai_model: "@cf/openai/whisper-large-v3-turbo",
  cloudflare_workers_ai_api_key_set: true,
};

describe("ASR settings form", () => {
  it("maps persisted ASR defaults into editable form fields", () => {
    const next = asrFormReducer(initialASRForm, { type: "defaults", defaults });
    expect(next.defaultEngine).toBe("cuda-whisper");
    expect(next.defaultLanguage).toBe("en");
    expect(next.openvinoDevice).toBe("GPU.0");
    expect(next.openvinoNumBeams).toBe("3");
    expect(next.openvinoMaxNewTokens).toBe("512");
    expect(next.openvinoVadEnabled).toBe(false);
    expect(next.openvinoVadThreshold).toBe("0.42");
    expect(next.cudaBatchSize).toBe("4");
    expect(next.cudaAutoBatch).toBe(true);
    expect(next.cudaVadThreshold).toBe("0.55");
    expect(next.cudaVadMinSilenceMs).toBe("500");
    expect(next.cudaLanguageDetectionThreshold).toBe("0.65");
    expect(next.cudaLanguageDetectionSegments).toBe("3");
    expect(next.cudaHotwords).toBe("术语,人名");
    expect(next.cudaInitialPrompt).toBe("本视频关于电子设备");
    expect(next.cudaRetryLowConfidence).toBe(true);
    expect(next.cudaRetryBeamSize).toBe("3");
    expect(next.cudaHallucinationSilenceThreshold).toBe("1.7");
    expect(next.cudaBatchCheckpointEnabled).toBe(false);
    expect(next.cudaMultilingual).toBe(true);
    expect(next.cudaEncoderRetryEnabled).toBe(true);
    expect(next.cudaIdleUnloadSeconds).toBe("30");
    expect(next.cudaRepetitionPenalty).toBe("1.1");
    expect(next.cudaNoRepeatNgramSize).toBe("4");
    expect(next.externalWhisperBatchSize).toBe("1");
    expect(next.externalWhisperMaxConcurrency).toBe("2");
    expect(next.externalWhisperVadEnabled).toBe(true);
    expect(next.externalWhisperMaxSegmentSeconds).toBe("12");
    expect(next.externalWhisperMaxSegmentChars).toBe("120");
    expect(next.cloudflareAccountId).toBe("acct");
  });

  it("patches one field without losing the rest of the form", () => {
    const next = asrFormReducer(initialASRForm, { type: "field", field: "defaultModel", value: "large-v3" });
    expect(next.defaultModel).toBe("large-v3");
    expect(next.defaultEngine).toBe(initialASRForm.defaultEngine);
  });
});
