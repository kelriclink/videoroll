import { describe, expect, it } from "vitest";
import type { TranslateSettings } from "../../api/translate";
import { formToUpdatePayload, initialTranslateForm, settingsToForm } from "./form";

function serverSettings(overrides: Partial<TranslateSettings> = {}): TranslateSettings {
  return {
    default_provider: "openai",
    default_target_lang: "zh",
    default_style: "口语自然",
    default_batch_size: 50,
    default_parallelism: 4,
    summary_model_provider_id: "",
    summary_model_id: "",
    default_max_retries: 0,
    default_enable_summary: false,
    index_temperature: 0,
    index_timeout_seconds: 120,
    index_max_tokens: 4096,
    index_batch_size: 12,
    index_context_chars: 48000,
    index_domain: "视频字幕",
    index_glossary: "",
    index_instruction: "",
    openai_api_key_set: true,
    openai_base_url: "https://api.openai.com/v1",
    openai_model: "gpt-4o-mini",
    openai_temperature: 0,
    openai_timeout_seconds: 0,
    openai_max_retries: 0,
    openai_api_type: "cerebras",
    openai_enable_thinking: false,
    cerebras_reasoning_effort: "low",
    cerebras_reasoning_format: "raw",
    rag_enabled: false,
    rag_top_k: 0,
    rag_min_score: 0,
    rag_embedding_provider: "local",
    rag_embedding_model: "",
    rag_embedding_dimensions: 0,
    rag_embedding_model_dir: "",
    rag_embedding_device: "cpu",
    rag_embedding_api_key_set: false,
    rag_embedding_base_url: "",
    rag_embedding_timeout_seconds: 0,
    rag_auto_discover_terms: false,
    rag_auto_learn_terms: false,
    rag_dictionary_enabled: false,
    rag_dictionary_top_k: 0,
    rag_dictionary_min_quality: 0,
    rag_dictionary_auto_promote: false,
    rag_wiki_enabled: false,
    rag_search_enabled: false,
    rag_search_url: "",
    rag_search_categories: "",
    rag_search_engines: "",
    rag_search_fallback_engines: "",
    rag_search_language: "",
    rag_search_safesearch: 0,
    rag_search_time_range: "",
    rag_search_pageno: 0,
    rag_domain: "",
    rag_agent_parallelism: 0,
    rag_agent_timeout_seconds: 0,
    rag_agent_skills_enabled: false,
    rag_agent_builtin_skills_enabled: false,
    rag_agent_user_skills_enabled: false,
    ...overrides,
  };
}

describe("settingsToForm", () => {
  it("preserves meaningful zero, false, and empty values", () => {
    const form = settingsToForm(serverSettings());
    expect(form.translation.maxRetries).toBe(0);
    expect(form.translation.enableSummary).toBe(false);
    expect(form.rag.topK).toBe(0);
    expect(form.rag.dictionary.minQuality).toBe(0);
    expect(form.rag.search.safesearch).toBe(0);
    expect(form.rag.search.pageno).toBe(0);
    expect(form.rag.agent.parallelism).toBe(0);
    expect(form.embedding.model).toBe("");
  });

  it("uses documented defaults only for missing nullable fields", () => {
    const form = settingsToForm(serverSettings({
      default_max_retries: undefined as unknown as number,
      rag_dictionary_enabled: undefined as unknown as boolean,
      rag_search_categories: undefined as unknown as string,
      rag_agent_timeout_seconds: undefined as unknown as number,
    }));
    expect(form.translation.maxRetries).toBe(0);
    expect(form.rag.dictionary.enabled).toBe(true);
    expect(form.rag.search.categories).toBe("general");
    expect(form.rag.agent.timeoutSeconds).toBe(120);
  });
});

describe("formToUpdatePayload", () => {
  it("round-trips every translation optimization toggle, including false", () => {
    const flags = {
      default_auto_shrink: false,
      default_auto_recover: false,
      default_merge_short_scenes: false,
      default_share_memory: false,
      default_resume_checkpoints: false,
    };
    const payload = formToUpdatePayload(settingsToForm(serverSettings(flags)), { embeddingApiKey: "" });
    expect(payload).toMatchObject(flags);
    expect(formToUpdatePayload(initialTranslateForm, { embeddingApiKey: "" })).toMatchObject(
      Object.fromEntries(Object.keys(flags).map(key => [key, true]))
    );
  });
  it("omits blank secrets and includes newly entered secrets", () => {
    const blank = formToUpdatePayload(initialTranslateForm, { embeddingApiKey: "" });
    expect(blank).not.toHaveProperty("openai_api_key");
    expect(blank).not.toHaveProperty("rag_embedding_api_key");

    const withSecrets = formToUpdatePayload(initialTranslateForm, { embeddingApiKey: "embed-test" });
    expect(withSecrets).not.toHaveProperty("openai_api_key");
    expect(withSecrets.rag_embedding_api_key).toBe("embed-test");
  });

  it("maps nested RAG, search, agent, and Cerebras fields without dropping values", () => {
    const form = settingsToForm(serverSettings());
    const payload = formToUpdatePayload(form, { embeddingApiKey: "" });
    expect(payload).not.toHaveProperty("openai_api_type");
    expect(payload).not.toHaveProperty("cerebras_reasoning_effort");
    expect(payload).not.toHaveProperty("cerebras_reasoning_format");
    expect(payload.rag_search_language).toBe("all");
    expect(payload.rag_search_safesearch).toBe(0);
    expect(payload.rag_agent_parallelism).toBe(0);
    expect(payload.rag_agent_user_skills_enabled).toBe(false);
  });
});
