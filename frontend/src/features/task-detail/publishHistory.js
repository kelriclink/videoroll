import { desktopApi, publishApi, tasksApi } from "../../api.js";
import { buildBilibiliMultipartParts, socialPublishBrowserUrl } from "../../lib/publish.js";
import { jobStatusLabel, publishPlatformLabel } from "../../lib/executionPresentation.js";
import { Select, el } from "../../components/ui.js";
import { action, actions, caption, card, date, details, external, failure, field, option, progress, rows, section, stack } from "./ui.js";

// The shared helper verifies consistency with P1. Bind *all* inputs to the
// current route first: an internally consistent pair can belong to another task.
function owned(id, jobs, assets) {
  const media = assets.filter(a => a?.task_id === id && typeof a.storage_key === "string" && a.storage_key.trim());
  const inputs = new Set(media.filter(a => ["video_raw", "video_final"].includes(a.kind)).map(a => a.storage_key));
  const outputs = new Set(media.filter(a => a.kind === "video_dubbed").map(a => a.storage_key));
  const valid = jobs.filter(job => job?.id && job.task_id === id && job.status === "succeeded"
    && outputs.has(job.output?.video_key) && !inputs.has(job.output?.video_key)
    && [job.request?.subtitle_video_key, job.output?.subtitle_video_key].every(key => !key || inputs.has(key)));
  return { media, valid };
}
export function partsForTask(id, jobs, assets, videoKey) {
  const { media, valid } = owned(id, jobs, assets);
  return buildBilibiliMultipartParts(valid, media, videoKey);
}
export function canAppend(id, job) {
  const p2 = job?.auto_dub_p2;
  return !!(job?.id && job.task_id === id && job.platform === "bilibili" && job.state === "published" && job.aid
    && (!p2 || (p2.state === "failed" && p2.retry_supported !== false)));
}

async function desktop(c, job) {
  const popup = window.open("about:blank", "_blank", "popup,width=1280,height=860,resizable=yes,scrollbars=yes");
  if (!popup) throw new Error("浏览器阻止了自动化窗口，请允许弹出窗口后重试");
  try {
    popup.opener = null;
    const grant = await desktopApi.createGrant({ desktop_type: "publish", resource_id: job.id }, { signal: c.signal });
    c.signal.throwIfAborted();
    if (grant.desktop_type !== "publish" || grant.resource_id !== job.id || !grant.token) throw new Error("授权与当前投稿任务不匹配");
    // Only the fixed same-origin publishing desktop and its socket receive this short-lived grant.
    const url = new URL(socialPublishBrowserUrl("douyin"), location.origin);
    const socket = new URL(url.searchParams.get("path"), location.origin);
    for (const endpoint of [url, socket]) {
      endpoint.searchParams.set("grant", grant.token);
      endpoint.searchParams.set("resource", job.id);
    }
    url.searchParams.set("path", socket.pathname + socket.search);
    popup.location.replace(url.href);
  } catch (error) { popup.close(); throw error; }
}

export function history(c, panel, retry) {
  const { data: d, id, signal } = c;
  const batches = stack(), records = stack(), choice = Select({ id: "append-dub-job", children: [] });
  const picker = field("单独追加 P2：选择已完成的中文配音", choice, "仅追加到下方已有稿件，不会重新投稿 P1。");
  const queued = new Set();
  function append(job) {
    const dubId = choice.value;
    const key = d.dub.find(item => item.id === dubId)?.output?.video_key;
    return c.write("P2 追加已排队", async () => {
      const [jobs, dub, assets] = await Promise.all([tasksApi.publishJobs(id, { signal }), tasksApi.dubbingJobs(id, { signal }), tasksApi.assets(id, { signal })]);
      signal.throwIfAborted();
      const current = jobs.find(item => item.id === job.id);
      const match = owned(id, dub, assets).valid.find(item => item.id === dubId);
      if (!canAppend(id, current) || current.aid !== job.aid || queued.has(job.id) || !canAppend(id, d.jobs.find(item => item.id === job.id))) {
        throw new Error("稿件或 P2 状态已变化，不能重复追加");
      }
      if (!match || match.output.video_key !== key) throw new Error("配音成品不属于此任务或已变化，请刷新后重选");
      const result = await publishApi.appendP2(id, job.id, dubId, { signal });
      queued.add(job.id);
      await c.load("jobs", true);
      render();
      return `稿件 ${result.aid}：已提交单独追加任务，P1 不会重投。`;
    }, { title: "向现有 B 站稿件追加 P2", message: `仅向稿件 ${job.bvid || job.aid} 追加 ${key}。不会重新投稿 P1，请先核对作者稿件分 P。`, confirmLabel: "确认追加 P2" });
  }
  const showBatches = rows(batches, batch => card(actions(el("strong", {}, jobStatusLabel(batch.state)), `目标 ${batch.expected_targets?.length ?? 0} 个`,
    `清理：${batch.cleanup_enqueued_at ? `已投递 ${date(batch.cleanup_enqueued_at)}` : batch.state === "succeeded" ? "待补偿投递" : "未满足条件"}`),
    caption((batch.expected_targets ?? []).map(target => target.key || `${target.platform}:${target.account_id || "默认"}`).join("、")),
    Object.entries(batch.outcomes ?? {}).map(([key, outcome]) => caption(key, " · ", jobStatusLabel(outcome.state), " ", outcome.detail)), details(batch, "批次技术信息")), "暂无投稿批次");
  const showJobs = rows(records, job => {
    const p2 = job.auto_dub_p2, activity = job.activity;
    const tags = job.submitted_tags ?? job.tag_analysis?.tags ?? [];
    return card(actions(el("strong", {}, job.platform ? publishPlatformLabel(job.platform) : "未知平台"), el("span", { className: "vr-chip" }, jobStatusLabel(job.state)),
      job.bvid ?? job.external_id ?? job.aid, caption(date(job.updated_at))),
      caption(`账号 ${job.account_id ?? "—"} · 分区 ${job.tid ?? "—"} · ${job.typeid_mode ?? "—"} → ${job.typeid_selected_by ?? "—"}`),
      job.typeid_ai_reason && caption(job.typeid_ai_reason), job.upload_active && progress("上传进度", job.upload_progress),
      tags.length > 0 && actions(caption(`标签来源：${job.tag_analysis?.source ?? "未记录"}`), tags.map(tag => el("span", { className: "vr-chip" }, tag))),
      job.tag_analysis?.summary && caption(job.tag_analysis.summary), activity && caption(activity.submitted_mission_id ? "正式活动" : activity.submitted_topic_id ? "普通话题" : "未加入活动", " · ", activity.name, " ", activity.reason),
      p2 && caption("配音 P2：", jobStatusLabel(p2.state), " ", p2.error), failure(job.error_message),
      actions(external(job.external_url, "查看平台作品"), ["failed", "unknown"].includes(job.state) && action(c, "重试投稿", () => retry(job), { tone: "warning" }),
        canAppend(id, job) && action(c, queued.has(job.id) ? "追加已提交" : "单独追加 P2", () => append(job), { disabled: !choice.value || queued.has(job.id) || !c.available("jobs") }),
        job.platform === "douyin" && job.task_id === id && job.state === "submitting" && action(c, "打开自动化窗口", () => c.write("已打开自动化窗口", () => desktop(c, job)))),
      details(job, "发布技术信息"));
  }, "暂无发布记录");
  function render() {
    if (signal.aborted) return;
    picker.hidden = !d.jobs.some(job => canAppend(id, job));
    showJobs(d.jobs, [!!choice.value, c.available("jobs"), [...queued]]);
  }
  c.watch("batches", () => showBatches(d.batches));
  c.watch("dub assets", () => {
    const selected = choice.value;
    const { valid } = owned(id, d.dub, d.assets);
    choice.replaceChildren(...(valid.length ? valid.map(job => option(job.id, `${job.id.slice(0, 8)} · ${job.output.video_key}`)) : [option("", "暂无可用的同任务配音成品")]));
    if (selected && valid.some(item => item.id === selected)) choice.value = selected;
    render();
  });
  c.watch("jobs errors", render);
  panel.append(section("投稿批次", batches), section("发布记录", [picker, records]));
}
