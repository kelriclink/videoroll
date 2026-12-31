// Explicit PUT allowlist: legacy index_* values belong to this snapshot, not provider.options.
const defaults = {
  default_provider: "openai", default_target_lang: "zh", default_style: "口语自然", default_batch_size: 50,
  default_parallelism: 4, summary_model_provider_id: "", summary_model_id: "", default_max_retries: 0,
  default_auto_shrink: true, default_auto_recover: true, default_merge_short_scenes: true, default_share_memory: true,
  default_resume_checkpoints: true, default_enable_summary: true,
  index_temperature: 0, index_timeout_seconds: 120, index_max_tokens: 4096, index_batch_size: 12,
  index_context_chars: 6000, index_domain: "视频字幕", index_glossary: "", index_instruction: "",
  rag_enabled: false, rag_top_k: 8, rag_min_score: 0.68, rag_auto_discover_terms: false, rag_auto_learn_terms: false,
  rag_dictionary_enabled: true, rag_dictionary_top_k: 8, rag_dictionary_min_quality: 0, rag_dictionary_auto_promote: false,
  rag_wiki_enabled: false, rag_search_enabled: false, rag_search_url: "", rag_search_categories: "general", rag_search_engines: "",
  rag_search_fallback_engines: "bing,baidu", rag_search_language: "all", rag_search_safesearch: 0, rag_search_time_range: "",
  rag_search_pageno: 1, rag_domain: "", rag_agent_parallelism: 1, rag_agent_timeout_seconds: 120,
  rag_agent_skills_enabled: false, rag_agent_builtin_skills_enabled: true, rag_agent_user_skills_enabled: true,
  rag_embedding_provider: "openai", rag_embedding_model: "text-embedding-3-small", rag_embedding_dimensions: 1536,
  rag_embedding_model_dir: "/models/embeddings", rag_embedding_device: "openvino:CPU",
  rag_embedding_base_url: "https://api.openai.com/v1", rag_embedding_timeout_seconds: 60,
};
export function fromServer(data) {
  if (!data?.default_provider) throw new Error("未返回翻译方式");
  const draft = {};
  for (const [key, fallback] of Object.entries(defaults)) {
    const value = data[key] ?? fallback;
    if (typeof value !== typeof fallback) throw new Error(`翻译设置字段格式错误：${key}`);
    draft[key] = value;
  }
  for (const key of ["rag_search_categories", "rag_search_fallback_engines", "rag_search_language"]) draft[key] ||= defaults[key];
  if (!draft.rag_embedding_device.toLowerCase().startsWith("openvino")) draft.rag_embedding_device = defaults.rag_embedding_device;
  return draft;
}

export function mainPayload(draft, key) {
  const data = Object.fromEntries(Object.keys(defaults).map(k => [k, draft[k]]));
  if (key.trim()) data.rag_embedding_api_key = key.trim();
  return data;
}

export function csvItems(value) {
  const items = new Map();
  for (const part of value.split(",")) {
    const text = part.trim();
    if (text && !items.has(text.toLowerCase())) items.set(text.toLowerCase(), text);
  }
  return items;
}

export function safeModelName(raw) {
  return raw.trim().replace(/[\\/]/g, "--").replace(/[^A-Za-z0-9._-]/g, "-").slice(0, 96) || "embedding-model";
}
