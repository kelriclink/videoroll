import { publishApi, tasksApi } from "../../api.js";
import { InlineNotice, Input, Link, Select, Textarea, el } from "../../components/ui.js";
import { activeAccountsForPlatform, buildPublishActionPayload, enabledPublishPlatforms } from "../../lib/publish.js";
import { publishPlatformLabel } from "../../lib/executionPresentation.js";
import { history, partsForTask } from "./publishHistory.js";
import { action, actions, blocked, button, caption, check, date, details, field, grid, option, pretty, section, select, stack } from "./ui.js";

function flatten(nodes, path = []) {
  return (nodes ?? []).flatMap(node => {
    const names = [...path, node.name].filter(Boolean);
    if (node.children?.length) return flatten(node.children, names);
    return Number(node.id) > 0 ? [option(node.id, names.join(" / ") || node.id)] : [];
  });
}
function parse(text) {
  let value;
  try { value = JSON.parse(text); } catch { throw new Error("投稿信息不是有效的 JSON，请检查后重试"); }
  if (!value || typeof value !== "object" || Array.isArray(value)) throw new Error("投稿信息必须是 JSON 对象");
  return value;
}

export function publish(c, panel) {
  const { data: d, watch, id, signal } = c;
  const platform = Select({ children: [] }), account = Select({ children: [] });
  const video = Select({ children: [] }), cover = Select({ children: [] });
  const schedule = Input({ type: "datetime-local" });
  const multipart = Input({ type: "checkbox" }), reprint = Input({ type: "checkbox" });
  const mode = select([["ai_summary", "AI（根据字幕总结）"], ["bilibili_predict", "B站预测（标题/文件）"], ["meta", "手动（使用 meta.typeid）"]]);
  const type = Select({ children: option("", "请加载分区") });
  const editor = Textarea({ rows: 13, spellcheck: "false", value: "{}", className: "td-editor" });
  const message = caption(), hint = caption(), review = stack(), recommendation = caption(), notice = stack();
  const social = grid(field("已校验账号", account), field("定时发布（本地时间，可选）", schedule));
  const bili = stack(grid(field("分区策略", mode), field("手动分区", type)), actions(
    action(c, "加载分区", () => c.write("已加载分区", async () => {
      const result = await publishApi.bilibiliTypes({ signal });
      signal.throwIfAborted();
      type.replaceChildren(option("", "请选择分区"), ...flatten(result.typelist));
      syncMeta();
    })), action(c, "推荐分区", () => c.write("分区建议已返回", async () => {
      const rev = revision;
      const result = await publishApi.recommendBilibiliType(id, { signal });
      signal.throwIfAborted();
      recommendation.textContent = [result.path, result.reason].filter(Boolean).join(" · ");
      if (result.ok && Number(result.typeid) > 0 && revision === rev) applyType(result.typeid);
    })), check("转载（自动填写来源）", reprint)), recommendation,
    check("新稿双分 P：P1 中文字幕版 + P2 中文配音版", multipart),
    caption("新稿只使用同任务最终视频和成功配音成品。已发布稿件请到发布记录单独追加 P2。"));
  let revision = 0, baseline = "{}", coverChoice, modeTouched = false, initialized = false;
  const channels = new Map();
  const validAccounts = key => activeAccountsForPlatform(d.accounts, key).filter(item => item.check_state === "valid" && item.id);
  const enabled = () => enabledPublishPlatforms(d.platforms?.platforms ?? {});
  const published = jobs => jobs.some(job => job.platform === "bilibili" && (job.task_id == null || job.task_id === id) && job.state === "published");
  const rejected = () => d.review?.enabled && d.review.checked && d.review.ok === false;
  const dirty = () => editor.value !== baseline;
  function syncMeta() {
    try {
      const meta = parse(editor.value);
      reprint.checked = Number(meta.copyright) === 2;
      const tid = Number(meta.typeid ?? meta.tid);
      if (tid > 0 && ![...type.options].some(item => item.value === String(tid))) type.append(option(tid, `分区 ${tid}`));
      type.value = tid > 0 ? String(tid) : "";
    } catch { /* Partial JSON is expected while typing. */ }
    c.mark("publish", dirty());
    message.textContent = dirty() ? "有未保存修改，最近审核结果可能已过期。" : "";
    discard.hidden = !dirty();
  }
  function edit(meta) {
    revision++;
    editor.value = pretty(meta);
    syncMeta();
  }
  function applyType(value) {
    const meta = parse(editor.value);
    mode.value = "meta";
    modeTouched = true;
    type.disabled = false;
    edit({ ...meta, typeid: Number(value) });
  }
  function change(update) {
    try { update(); } catch (error) { syncMeta(); c.feedback.toast({ kind: "error", title: "无法修改投稿信息", message: error.message }); }
  }
  async function save(meta) {
    const rev = revision;
    const result = await publishApi.saveMeta(id, meta, { signal });
    signal.throwIfAborted();
    if (result?.stored === false) throw new Error("服务器未保存投稿信息");
    const saved = result?.meta ?? meta;
    baseline = pretty(saved);
    if (rev === revision) editor.value = baseline;
    c.set("draft", { meta: saved });
    syncMeta();
    if (revision !== rev) throw new Error("已保存先前版本，检测到新编辑，未继续审核或投稿");
  }
  c.draftRevision = () => revision;
  async function generate(source, rev, manual) {
    if (revision !== rev || (!manual && (dirty() || !initialized))) return;
    const meta = source ? parse(editor.value) : null;
    if (manual && source) await tasksApi.youtubeMeta(id, { signal });
    signal.throwIfAborted();
    if (revision !== rev) return false;
    const response = await publishApi.generateDraft(id, { mode: source ? "source" : "default", meta }, { signal });
    signal.throwIfAborted();
    if (revision !== rev) return false;
    edit(response.meta ?? {});
  }
  c.generateSource = rev => generate(true, rev, false);
  const fill = source => c.write("已生成投稿草稿", () => generate(source, revision, true), dirty() ? {
    title: "替换正在编辑的投稿草稿？", message: "当前未保存的内容将被生成结果替换。", confirmLabel: "生成草稿",
  } : null);
  const discard = button("放弃修改", async () => {
    if (await c.feedback.confirm({ title: "放弃投稿修改？", message: "恢复最近一次读取或保存的稿件。", signal }) && !signal.aborted) edit(parse(baseline));
  });
  const source = action(c, "从 YouTube 填充", () => fill(true));
  const saveButton = action(c, "保存投稿信息", () => c.write("投稿信息已保存", () => save(parse(editor.value))));
  const checkButton = action(c, "执行审核", () => c.write("审核已执行", async () => {
    const meta = parse(editor.value);
    await save(meta);
    const result = await publishApi.review(id, meta, { signal });
    if (!signal.aborted) c.set("review", result);
    return result.reason;
  }));
  const submit = action(c, "提交投稿", () => send(), { tone: "primary" });
  const bypass = action(c, "忽略审核并投稿", () => send(null, true), { tone: "danger" });
  editor.addEventListener("input", () => { revision++; syncMeta(); });
  reprint.addEventListener("change", () => change(() => {
    const meta = parse(editor.value);
    edit({ ...meta, copyright: reprint.checked ? 2 : 1, source: reprint.checked ? String(meta.source ?? "").trim() || d.task.source_url?.trim() || "" : "" });
  }));
  type.addEventListener("change", () => change(() => type.value ? applyType(type.value) : syncMeta()));
  mode.addEventListener("change", () => { modeTouched = true; type.disabled = mode.value !== "meta"; });
  watch("profile", () => {
    const value = d.profile?.publish_typeid_mode?.toLowerCase();
    if (!modeTouched && ["meta", "ai_summary", "bilibili_predict"].includes(value)) mode.value = value;
    type.disabled = mode.value !== "meta";
  });
  watch("draft", () => {
    if (!d.draft) return;
    const pristine = !dirty();
    baseline = pretty(d.draft.meta ?? {});
    if (pristine) editor.value = baseline;
    initialized = true;
    syncMeta();
  });
  function candidates() {
    const selection = video.value;
    const items = d.assets.filter(item => ["video_raw", "video_final"].includes(item.kind));
    video.replaceChildren(option("", "自动选择最新最终视频"), ...items.map(a => option(a.storage_key, `${a.kind === "video_raw" ? "原视频" : "最终视频"} · ${a.storage_key}`)));
    if (selection && !items.some(a => a.storage_key === selection)) video.append(option(selection, `已失效 · ${selection}`));
    video.value = selection;
    const covers = c.assets("cover_image");
    if (coverChoice == null && c.youtube() && covers.length) coverChoice = covers[0].storage_key;
    cover.replaceChildren(option("", "不使用封面"), ...covers.map(a => option(a.storage_key)));
    if (coverChoice && !covers.some(a => a.storage_key === coverChoice)) cover.append(option(coverChoice, `待确认 · ${coverChoice}`));
    cover.value = coverChoice ?? "";
  }
  c.pickCover = (asset, force) => {
    if (asset.task_id != null && asset.task_id !== id) return;
    if (force || coverChoice == null) { coverChoice = asset.storage_key; candidates(); }
  };
  cover.addEventListener("change", () => { coverChoice = cover.value; });
  watch("assets task", candidates);
  function syncTargets() {
    const key = platform.value;
    const target = channels.get(key);
    const choices = validAccounts(key);
    account.replaceChildren(option("", "请选择已校验账号"), ...choices.map(a => option(a.id, a.name)));
    account.value = target?.account ?? choices[0]?.id ?? "";
    schedule.value = target?.schedule ?? "";
    social.hidden = key === "bilibili" || !key;
    bili.hidden = key !== "bilibili";
    validate();
  }
  watch("accounts platforms", () => {
    const key = platform.value;
    const keys = enabled();
    platform.replaceChildren(...(keys.length ? keys.map(k => option(k, publishPlatformLabel(k))) : [option("", "尚无可用平台")]));
    if (keys.includes(key)) platform.value = key;
    syncTargets();
  });
  platform.addEventListener("change", syncTargets);
  for (const node of [account, schedule]) node.addEventListener("change", () => {
    channels.set(platform.value, { account: account.value, schedule: schedule.value });
    validate();
  });
  function reason(key, accountId, retryId) {
    if (!initialized || !c.available("draft")) return "请先读取投稿草稿";
    if (!c.available("platforms") || !enabled().includes(key)) return "请先在设置中启用投稿平台";
    if (!c.available("assets") || !c.available("jobs")) return "请先刷新媒体和投稿记录";
    if (key === "bilibili" && published(d.jobs)) return "当前任务已有已发布的 B 站稿件，请在发布记录里单独追加 P2。";
    if (key !== "bilibili" && (!c.available("accounts") || !validAccounts(key).some(a => a.id === accountId))) return "请选择此平台已启用且校验有效的账号";
    const sameTarget = d.jobs.filter(job => job.platform === key && (key === "bilibili" || job.account_id === accountId));
    if (sameTarget.some(job => job.state === "submitting" || job.upload_active)) return "该渠道正在投稿，请勿重复提交";
    if (sameTarget.some(job => job.state === "unknown" && job.id !== retryId)) return "该渠道有未确认的回执，请先核实平台作品，再从发布记录确认重试。";
    return "";
  }
  function validate() {
    const why = reason(platform.value, account.value);
    hint.textContent = why;
    blocked(c, submit, why);
    blocked(c, bypass, why || !rejected());
    bypass.hidden = !rejected();
    blocked(c, source, !c.youtube() || !initialized);
    blocked(c, saveButton, !initialized || !c.available("draft"));
    blocked(c, checkButton, !initialized || !c.available("draft"));
  }
  watch("task draft assets jobs review errors", validate);
  watch("review", () => {
    const r = d.review;
    if (!r) { review.textContent = "暂无审核结果"; return; }
    const state = !r.enabled ? "未启用" : !r.checked ? "未执行" : r.ok === true ? "通过" : r.ok === false ? "不通过" : "未知";
    review.replaceChildren(InlineNotice({ title: `审核状态：${state}`, tone: rejected() ? "danger" : "info", children: [r.reason,
      caption(`最近审核 ${date(r.checked_at)} · 字幕 ${r.subtitle_chars ?? "—"} 字`),
      !!r.matched_blocked_words?.length && caption("命中违禁词：", r.matched_blocked_words.join("、")), !!r.risk_tags?.length && caption("风险标签：", r.risk_tags.join("、")), details(r)] }));
  });
  watch("dub", () => {
    const auto = d.dub.find(job => job.request?.auto_p2_source === "video_pipeline");
    notice.hidden = !auto;
    if (auto) notice.replaceChildren(InlineNotice({ title: "自动中文配音 P2", children: `${auto.status} · ${auto.progress ?? "—"}% · ${auto.output?.stage ?? auto.output?.youdub?.stage ?? "等待中"} ${auto.error_message ?? ""}` }));
  });

  function send(job = null, skip = false) {
    return c.write("投稿任务已提交", async () => {
      const key = job ? job.platform : platform.value;
      const accountId = job ? job.account_id : key === "bilibili" ? null : account.value;
      const isBili = key === "bilibili";
      const two = isBili && multipart.checked;
      const rev = revision;
      const why = reason(key, accountId, job?.id);
      if (why) throw new Error(why);
      if (job && (job.task_id !== id || job.platform !== platform.value || (!isBili && job.account_id !== account.value))) {
        throw new Error("请先选择失败记录对应的平台和原账号，再核对投稿参数");
      }
      const payload = buildPublishActionPayload({ platform: key, accountId, videoKey: video.value, coverKey: cover.value,
        meta: parse(editor.value), typeidMode: mode.value, schedule: schedule.value.replace("T", " "), skipReview: skip, forceRetry: !!job });
      if (job || skip) {
        const warning = skip ? "将跳过未通过的审核。" : job.state === "unknown" ? "请先核实平台创作者后台没有对应作品，继续可能造成重复投稿。" : "只重试此失败渠道。";
        const confirmed = await c.feedback.confirm({ tone: "danger", title: skip ? "忽略审核并投稿？" : "确认后重试投稿", signal,
          message: `${warning}使用当前表单：${publishPlatformLabel(key)} · ${accountId || "默认账号"} · ${payload.meta.title || "无标题"} · ${payload.video_key || "最新成品"} · ${two ? "双分 P" : "单视频"} · ${payload.cover_key || "无封面"} · ${isBili ? mode.value : schedule.value || "立即发布"}`,
          confirmLabel: skip ? "忽略审核并投稿" : job.state === "unknown" ? "已核实，确认重试" : "确认重试" });
        if (!confirmed || signal.aborted) return false;
      }
      function verify() {
        signal.throwIfAborted();
        const current = job && d.jobs.find(item => item.id === job.id);
        const targetChanged = platform.value !== key || (!isBili && (account.value !== accountId || schedule.value.replace("T", " ") !== (payload.platform_options[key].schedule ?? "")));
        const recordChanged = job && (!current || current.state !== job.state || current.account_id !== accountId || current.platform !== key);
        if (targetChanged || recordChanged || rev !== revision || !c.ready() || reason(key, accountId, job?.id) || (skip && !rejected())) throw new Error("稿件或投稿状态已改变，请重新核对");
        if (payload.video_key && !two && !d.assets.some(a => ["video_final", "video_raw"].includes(a.kind) && a.storage_key === payload.video_key)) throw new Error("所选视频已失效");
        if (payload.cover_key && !c.assets("cover_image").some(a => a.storage_key === payload.cover_key)) throw new Error("所选封面已失效");
      }
      verify();
      if (two) {
        const [jobs, assets, records] = await Promise.all([tasksApi.dubbingJobs(id, { signal }), tasksApi.assets(id, { signal }), tasksApi.publishJobs(id, { signal })]);
        verify();
        if (published(records) || records.some(item => item.platform === "bilibili" && (item.upload_active || item.state === "submitting"))) throw new Error("该任务已发布或正在投稿，不能重投 P1");
        Object.assign(payload, partsForTask(id, jobs, assets, payload.video_key));
      }
      if (isBili) await save(payload.meta);
      verify();
      const result = await publishApi.submit(id, payload, { signal });
      await c.refresh();
      return `${publishPlatformLabel(key)} · ${result.state}，请在发布记录中核实结果。`;
    });
  }
  panel.append(notice, section("投稿设置", [grid(field("投稿平台", platform), field("投稿视频", video), field("封面", cover)), social, bili, hint], Link({ to: "/settings/publish", children: "投稿设置 →" })),
    section("投稿信息", [field("meta.json", editor), message, actions(action(c, "加载默认", () => fill(false)), source,
      button("格式化", () => change(() => edit(parse(editor.value)))), discard, saveButton)]),
    section("AI 审核", review, checkButton), actions(submit, bypass), caption("提交不等于发布成功。回执未知时请先到平台核对，以免重复投稿。"));
  history(c, panel, send);
}
