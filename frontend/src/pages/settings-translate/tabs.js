import { Button, DataTable, EmptyState, Field, InlineNotice, Metric, Section, SectionHeader, Select, TechnicalDetails, el } from "../../components/ui.js";
import { TranslationStyleOptions } from "../../components/TranslationStyleOptions.js";
import { actions, caption, fields, option, stack } from "../settings-asr/fields.js";
import { csvItems, safeModelName } from "./form.js";

const grid = (...children) => el("div", { className: "tr-grid" }, children);
const panel = (title, ...children) => Section({ className: "vr-stack", children: [SectionHeader({ title }), ...children] });
const table = (headers, rows) => DataTable({ children: [el("thead", {}, el("tr", {}, headers.map(label => el("th", {}, label)))),
  el("tbody", {}, rows.map(row => el("tr", {}, row.map(cell => el("td", {}, cell)))))] });

export function translationTab(draft, changed) {
  const { text, check, number, select } = fields(draft, changed);
  const summary = Select({ name: "summary_model_id", onChange: e => {
    [draft.summary_model_provider_id, draft.summary_model_id] = JSON.parse(e.target.value);
    changed();
  } });
  function setProviders(rows) {
    const current = JSON.stringify([draft.summary_model_provider_id, draft.summary_model_id]);
    summary.replaceChildren(option('["",""]', "跟随当前翻译模型"), ...rows.filter(p => p.api_type !== "index_translate").flatMap(p =>
      p.models.map(m => option(JSON.stringify([p.id, m.id]), `${p.name} / ${m.id}`))));
    summary.value = current;
    if (summary.selectedIndex < 0) summary.append(option(current, `当前配置（目录未找到）：${draft.summary_model_provider_id} / ${draft.summary_model_id}`));
    summary.value = current;
  }
  const node = panel("通用翻译行为", caption("模型接口在上方单独保存。这里的翻译、研究与向量设置共用底部保存按钮。"),
    grid(text("default_target_lang", "默认目标语言", { placeholder: "zh" }), select("default_style", "默认翻译风格", TranslationStyleOptions())),
    TechnicalDetails({ summary: "高级翻译参数", children: stack(
      grid(number("default_batch_size", "每批字幕数", 1, 50), number("default_parallelism", "每个视频并行翻译请求数", 1, 8),
        Field({ label: "全视频预摘要模型", children: summary }), number("default_max_retries", "单批最大重试次数", 0, 10)),
      check("default_enable_summary", "启用摘要：并行模式先生成全视频摘要，串行模式保留滚动摘要"),
      check("default_auto_shrink", "自动缩小失败批次"), check("default_auto_recover", "连续成功后批次自动扩容"),
      check("default_merge_short_scenes", "合并短场景并保留场景边界"), check("default_share_memory", "波次间共享结构化记忆（人名和术语）"),
      check("default_resume_checkpoints", "复用翻译断点（关闭不删除已有检查点）"), caption("新启动的翻译使用保存的设置，单视频指定并发优先。Index-Translate 保留串行模式。")) }));
  return { node, setProviders };
}

const categories = ["general", "it", "science", "news", "videos", "images", "files", "social media"];
const searchEngines = ["bing", "baidu", "brave", "duckduckgo", "google", "startpage", "qwant", "mojeek", "wikipedia", "wikidata", "arxiv", "crossref", "pubmed", "semantic scholar", "github", "stackoverflow", "reddit", "youtube"];
export function ragTab(draft, changed, skills) {
  const { text, number, check, select } = fields(draft, changed);
  function csv(key, label, presets) {
    const { text, set } = fields(draft, () => { sync(); changed(); });
    const buttons = presets.map(item => Button({ size: "xs", children: item, onClick: () => {
      const list = csvItems(draft[key]);
      if (!list.delete(item)) list.set(item, item);
      set(key, [...list.values()].join(","));
    } }));
    function sync() {
      const list = csvItems(draft[key]);
      buttons.forEach((button, i) => button.setAttribute("aria-pressed", list.has(presets[i])));
    }
    sync();
    return stack(text(key, label), actions(buttons));
  }
  return stack(panel("RAG Agent · 基础与术语", grid(check("rag_enabled", "启用 RAG 翻译增强"), check("rag_auto_discover_terms", "LLM 自动发现术语"),
    check("rag_auto_learn_terms", "允许自动学习术语"), check("rag_dictionary_enabled", "启用导入词典查找"), check("rag_dictionary_auto_promote", "允许词典证据自动入库"),
    check("rag_wiki_enabled", "允许调用 Wikipedia Tool"), number("rag_top_k", "检索条数（rag_top_k）", 0, 30), number("rag_min_score", "最低相关度（rag_min_score）", 0, 1, 0.01),
    number("rag_dictionary_top_k", "词典检索条数", 0, 30), number("rag_dictionary_min_quality", "词典最低质量", 0, 1, 0.01))),
    panel("Agent Skills", grid(number("rag_agent_parallelism", "每批术语研究并行数", 1, 8), number("rag_agent_timeout_seconds", "Agent 等待预算（秒）", 10, 900, "any")),
      actions(check("rag_agent_skills_enabled", "启用 Agent Skills"), check("rag_agent_builtin_skills_enabled", "读取内置 Skills"), check("rag_agent_user_skills_enabled", "读取用户 Skills")), skills),
    panel("网络研究", check("rag_search_enabled", "允许调用搜索服务"), grid(text("rag_domain", "领域", { placeholder: "Minecraft / CS2 / Anime" }), text("rag_search_url", "SearXNG Base URL")),
      csv("rag_search_categories", "SearXNG categories", categories), csv("rag_search_engines", "SearXNG engines（留空使用实例默认）", searchEngines),
      csv("rag_search_fallback_engines", "SearXNG fallback_engines", searchEngines), grid(select("rag_search_language", "搜索语言", ["all", "zh-CN", "zh-TW", "en-US", "ja-JP", "ko-KR"]),
        select("rag_search_safesearch", "安全搜索", [0, 1, 2]), select("rag_search_time_range", "时间范围", [option("", "不限"), "day", "month", "year"]), number("rag_search_pageno", "页码", 1, 100))));
}

export function skillsView(rows) {
  if (!rows.length) return EmptyState({ children: "未发现技能。每个技能目录中需放置 skill.json 或 SKILL.md。" });
  return stack(caption(`共 ${rows.length} 个技能 · 内置目录 src/videoroll/apps/subtitle_service/skills · 用户目录 data/agent_skills`),
    table(["名称", "来源", "工具", "触发条件", "资源"], rows.map(s => [stack(s.name, caption(s.description)), s.source, s.allowed_tools?.join(", ") || "全部",
      [...(s.domain ?? []), ...(s.triggers ?? [])].slice(0, 6).join(", ") || "—", s.resource_count])));
}

export function runtimeView(runtime) {
  const r = runtime;
  return stack(grid(Metric({ label: "当前模型", value: r.model || "—", detail: `${r.configured_dimensions}d · ${r.device}` }),
    Metric({ label: "当前模型向量", value: r.active_embeddings, detail: `总向量 ${r.total_embeddings}` }),
    Metric({ label: "pgvector", value: r.pgvector_version || "未检测", detail: r.column_type }),
    Metric({ label: "HNSW", value: r.hnsw_usable_for_current_query ? "当前查询可用" : r.hnsw_index_present ? "索引存在，当前不可用" : "未启用", detail: r.search_mode === "exact_scan" ? "精确余弦扫描" : r.search_mode })),
    r.buckets?.length > 0 && table(["向量模型", "维度", "数量"], r.buckets.map(b => [b.embedding_model || "旧模型", b.dimensions, b.count])),
    r.detail && InlineNotice({ tone: "warning", children: r.detail }));
}

export function embeddingTab({ draft, changed, key, keySet, download, runtime, output, rebuild, runTest, runDownload, reloadModels }) {
  const localModel = "BAAI/bge-small-zh-v1.5", onlineModel = "text-embedding-3-small";
  const { text, number, select, set } = fields(draft, name => {
    if (name === "rag_embedding_provider") {
      const local = draft.rag_embedding_provider === "local";
      credentials.hidden = local;
      if (draft.rag_embedding_model === (local ? onlineModel : localModel)) {
        set("rag_embedding_model", local ? localModel : onlineModel);
        set("rag_embedding_dimensions", local ? 512 : 1536);
      }
    }
    changed();
  });
  const credentials = stack(fields(key, changed).text("value", "Embedding API Key（独立于翻译密钥）", { type: "password", autocomplete: "new-password", placeholder: keySet ? "已设置（留空不修改）" : "未设置" }), text("rag_embedding_base_url", "Embedding Base URL"));
  credentials.hidden = draft.rag_embedding_provider !== "openai";
  function use(name, source = name) {
    set("rag_embedding_model", name);
    set("rag_embedding_provider", "local");
    if (source.includes("bge-small")) set("rag_embedding_dimensions", 512);
  }
  const files = fields(download);
  const models = el("div");
  function showModels(rows) {
    models.replaceChildren(rows.length ? table(["名称", "路径", "大小", "操作"], rows.map(row => [row.name, row.path, row.size_bytes ? `${Math.round(row.size_bytes / 1048576)} MB` : "—",
      Button({ size: "xs", children: "使用", onClick: () => use(row.name) })])) : EmptyState({ children: "暂无本地 Embedding 模型。" }));
  }
  const node = stack(panel("向量运行状态", caption("仅查询数据库和 pgvector 元数据，不会生成新向量。"), runtime),
    panel("Embedding 配置", grid(select("rag_embedding_provider", "Provider", [option("openai", "OpenAI 兼容"), option("local", "本地")]),
      number("rag_embedding_dimensions", "向量维度", 1, 4096), text("rag_embedding_model", "向量模型"),
      select("rag_embedding_device", "运行设备", [option("openvino:CPU", "CPU（OpenVINO）"), option("openvino:GPU", "Intel GPU（OpenVINO）")]),
      number("rag_embedding_timeout_seconds", "请求超时（秒）", 1, undefined, "any"), text("rag_embedding_model_dir", "本地模型目录")), credentials,
      actions(Button({ children: "测试 Embedding", onClick: runTest }), Button({ tone: "primary", children: "重建知识库向量", onClick: rebuild })), output),
    panel("本地 Embedding 模型", grid(files.text("model", "HuggingFace repo / alias"), files.text("name", "保存名称（可空）")),
      actions(Button({ tone: "primary", children: "下载模型", onClick: runDownload }), Button({ children: "填入配置", onClick: () => use(safeModelName(download.name.trim() || download.model), download.model) }),
        Button({ children: "刷新目录", onClick: reloadModels })), models));
  return { node, showModels, models };
}

export function testTab(test, runTest, result) {
  const { text, select } = fields(test);
  return panel("翻译诊断", caption("使用“自动处理”已选择的翻译服务执行真实请求，不会保存当前表单。"),
    grid(text("target_lang", "目标语言"), select("style", "翻译风格", TranslationStyleOptions())), text("text", "测试文本", { rows: 5 }),
    actions(Button({ tone: "primary", children: "开始测试", onClick: runTest })), result);
}
