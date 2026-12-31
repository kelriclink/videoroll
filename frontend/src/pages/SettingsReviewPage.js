import { request, translateApi } from "../api.js";
import { Button, Field, InlineNotice, Link, PageHeader, Section, Textarea, el, pageStyles } from "../components/ui.js";
import { createRequestState, loadSlices } from "../lib/requestState.js";
import { mountSaveBar } from "./settings-system/form.js";

const path = "/settings/review";
const words = text => text.split(/\r?\n/).map(line => line.trim()).filter(Boolean);

function reviewSettings(data) {
  if (typeof data?.enabled !== "boolean" || !Array.isArray(data.blocked_words) ||
      !data.blocked_words.every(word => typeof word === "string") || typeof data.ai_rules !== "string") {
    throw new Error("审核配置格式无效，请刷新核实。");
  }
  return { enabled: data.enabled, blocked_words: words(data.blocked_words.join("\n")), ai_rules: data.ai_rules.replace(/\r\n?/g, "\n") };
}

export default function SettingsReviewPage({ root, signal, feedback }) {
  pageStyles(new URL("./SettingsReviewPage.css", import.meta.url), { signal });
  root.classList.add("settings-review");
  const state = createRequestState(null, { signal });
  let snapshot;
  let keySet;
  let readingRules = false;
  let busy = false;
  const refresh = Button({ children: "刷新", onClick: reload });
  const error = el("p", { className: "vr-error", role: "alert" });
  const status = el("p", { className: "vr-muted", role: "status" }, "加载中…");
  const enabled = el("input", { name: "enabled", type: "checkbox", onChange: update });
  const blocked = Textarea({ name: "blocked_words", onInput: update, placeholder: "政治敏感词\n诈骗引流\n成人内容" });
  const rules = Textarea({ name: "ai_rules", onInput: update,
    placeholder: "例如：包含血腥处刑、吸毒教程、灰产引流、未成年人擦边、赌博/私彩导流的视频，一律不通过。" });
  const missing = InlineNotice({ tone: "danger", children: ["AI 审核已启用，但 OpenAI API Key 还没有配置。请先到 ",
    Link({ to: "/settings/translate", children: "翻译 / RAG 设置" }), " 保存，否则投稿前会被拦截。"] });
  const unknown = InlineNotice({ tone: "warning", children: "暂时无法核实 OpenAI API Key 状态。仍可编辑和保存审核规则。" });
  const form = el("div", { className: "vr-stack", hidden: true },
    el("label", { className: "vr-actions" }, enabled, "启用投稿前 AI 审核"),
    Field({ label: "违禁词（每行一个）", children: blocked, hint: "命中这些词会直接判定不通过，不再继续投稿。" }),
    Field({ label: "补充审核规则（告诉 AI 什么视频不能过）", children: rules, hint: "这里写的是额外业务规则，AI 会和标题/总结/字幕一起综合判断。" }),
    missing, unknown);
  root.append(PageHeader({ title: "投稿前审核", description: "投稿前先根据视频标题、AI 总结和字幕内容执行 AI 审核。", actions: refresh }),
    error, Section({ children: [status, form] }));
  const saveBar = mountSaveBar({ root, signal, feedback, message: "离开当前页面会丢失尚未保存的审核规则。",
    dirtyLabel: "有未保存的审核规则", onSave: save, onDiscard: discard });

  function draft() {
    return { enabled: enabled.checked, blocked_words: words(blocked.value), ai_rules: rules.value };
  }

  function dirty() {
    return Boolean(snapshot) && JSON.stringify(draft()) !== JSON.stringify(snapshot);
  }

  function update() {
    refresh.disabled = busy || state.state.loading;
    status.hidden = Boolean(snapshot);
    form.hidden = !snapshot;
    missing.hidden = !enabled.checked || keySet !== false;
    unknown.hidden = !enabled.checked || keySet !== null;
    if (snapshot) saveBar(dirty(), busy);
  }

  function discard() {
    enabled.checked = snapshot.enabled;
    blocked.value = snapshot.blocked_words.join("\n");
    rules.value = snapshot.ai_rules;
    error.textContent = "";
    update();
  }

  // A later edit to one field must not suppress normalization of the others.
  function apply(next, previous) {
    snapshot = next;
    if (enabled.checked === previous.enabled) enabled.checked = next.enabled;
    if (blocked.value === previous.blocked) blocked.value = next.blocked_words.join("\n");
    if (rules.value === previous.rules) rules.value = next.ai_rules;
    update();
  }

  function values() {
    return { enabled: enabled.checked, blocked: blocked.value, rules: rules.value };
  }

  async function reload() {
    if (refresh.disabled) return;
    if (dirty()) {
      const ok = await feedback.confirm({ title: "刷新并放弃未保存修改", message: "刷新会重新载入审核配置，并覆盖当前尚未保存的规则。",
        confirmLabel: "刷新并放弃", cancelLabel: "继续编辑", tone: "warning", signal });
      if (!ok || signal.aborted) return;
    }
    const previous = values();
    error.textContent = "";
    status.textContent = "加载中…";
    readingRules = true;
    const pending = state.run(signal => loadSlices(async () => {
      const next = reviewSettings(await request(path, { signal }));
      // The optional model service can be slow. Make the core form usable first.
      if (!signal.aborted) {
        readingRules = false;
        apply(next, previous);
      }
    }, { key: async () => (await translateApi.settings({ signal, timeoutMs: 5000 }))?.openai_api_key_set }));
    update();
    const result = await pending;
    if (!result || signal.aborted) return;
    readingRules = false;
    const { core, optional } = result.data;
    if (!core.ok) {
      error.textContent = `读取审核配置失败：${core.error.message}`;
      status.textContent = "暂无可用配置，请刷新重试。";
    }
    keySet = typeof optional.key.value === "boolean" ? optional.key.value : null;
    update();
  }

  async function save() {
    if (busy || !dirty() || signal.aborted) return;
    const previous = values();
    busy = true;
    if (readingRules) {
      state.cancel();
      readingRules = false;
      keySet ??= null;
    }
    error.textContent = "";
    update();
    try {
      const saved = await request(path, { method: "PUT", json: draft(), signal });
      if (signal.aborted) return;
      apply(reviewSettings(saved), previous);
      feedback.toast({ kind: "success", title: "审核规则已保存" });
    } catch (reason) {
      if (!signal.aborted) error.textContent = `保存审核配置失败：${reason.message}`;
    } finally {
      busy = false;
      if (!signal.aborted) update();
    }
  }

  void reload();
}
