import { ButtonLink, InlineNotice, Link, Metric, el } from "../../components/ui.js";
import { jobStatusLabel, renderStageLabel } from "../../lib/executionPresentation.js";
import { consumers, currentWork, stateLabel } from "./work.js";
import { telemetry, activeStates, duration, fps, speed, renderMetrics } from "../../pages/render-tools/telemetry.js";
import { action, actions, button, caption, card, date, details, external, grid, pct, progress, section, stack } from "./ui.js";

const queueLink = () => ButtonLink({ to: "/queue/render", size: "xs", children: "查看处理队列" });

function scheduling({ s, conflict, waiting, diagnosis, blocked, execution }, task) {
  const overdue = waiting && !conflict && s.wait_seconds >= 600;
  return InlineNotice({ tone: blocked || overdue || conflict ? "warning" : "info", title: "调度诊断", children: [
    actions(`工作流阶段：${diagnosis}`, (waiting || blocked || conflict) && queueLink()),
    conflict && el("strong", {}, "阶段与作业记录不一致，无法关联到同一次执行。请刷新核对。"),
    conflict && caption(`任务更新 ${date(task.updated_at)} · 调度快照未提供采样时间`),
    conflict && execution && caption(`渲染执行 ${execution.id} · 心跳 ${date(execution.heartbeat_at)}`),
    s.blocking_reason ? `阻塞原因：${s.blocking_reason}` : overdue && "阶段等待已满 10 分钟，请检查消费者运行模式与队列积压。",
    s.consumer && caption(`预期消费者：${consumers.get(s.consumer) ?? s.consumer} · 可用 ${s.available_consumers ?? "未监测"} · ${s.consumer === "youdub" ? "按近 15 秒推理心跳" : "按本机角色进程"}统计，不代表已通过准入`),
    details(s, "调度详情（阶段代码与原始秒数）"),
  ] });
}

export function overview(c, panel) {
  const { data: d, watch } = c;
  const next = stack(), workflow = el("div", { className: "td-steps" }), info = stack(), render = stack();
  const schedule = stack(), summary = actions();
  panel.append(section("制作流程", [workflow, schedule]), next, section("当前摘要", summary),
    section("渲染状态", render, Link({ to: "/render", children: "渲染节点" })), section("任务信息", info));
  watch("task assets jobs subtitles render errors", () => {
    if (!d.task) return;
    const work = currentWork(d);
    const { s, active, running, queued } = work;
    const open = schedule.querySelector("details")?.open;
    schedule.hidden = !s && !active.length;
    schedule.replaceChildren(...(s ? [scheduling(work, d.task)] : []),
      ...active.map(job => caption("字幕作业 ", el("code", {}, job.id), ` · ${stateLabel(job.status)} · 更新 ${date(job.updated_at)}`)));
    if (s && open) schedule.querySelector("details").open = true;
    const failures = d.subtitles.filter(item => item.status === "failed").length;
    const submitting = d.jobs.filter(item => item.state === "submitting").length;
    const errors = d.jobs.filter(item => ["unknown", "failed"].includes(item.state)).length;
    summary.replaceChildren(button(`资产 ${d.assets.length}`, () => c.switchTab("media")),
      button(c.available("subtitles") ? `字幕排队 ${queued} · 运行 ${running} · 失败 ${failures}` : "字幕记录待确认", () => c.switchTab("subtitle")),
      button(`最终视频 ${c.assets("video_final").length}`, () => c.switchTab("media")),
      button(`投稿运行 / 失败 ${submitting} / ${errors}`, () => c.switchTab("publish")));
  });
  watch("task", () => {
    const t = d.task;
    if (!t) return;
    info.replaceChildren(grid(Metric({ label: "创建时间", value: date(t.created_at), detail: t.created_by }), Metric({ label: "更新时间", value: date(t.updated_at) }),
      Metric({ label: "优先级 / 重试次数", value: `${t.priority ?? "—"} / ${t.retry_count ?? "—"}`, detail: external(t.source_proof_url, "授权证明") })),
      details(t, "任务原始信息"));
  });
  watch("render task", () => {
    const work = d.task && currentWork(d);
    const active = !work || work.terminal ? [] : d.task.status === "PUBLISHED" ? [work.execution].filter(Boolean) : d.render.filter(item => activeStates.has(item.state));
    const items = active.length ? active : d.render.slice(0, 1);
    render.replaceChildren(...(items.length ? items.map(item => {
      const t = telemetry(item);
      const m = item.metrics ?? {};
      return card(actions(el("strong", {}, active.length ? "当前执行" : "最近执行"), item.worker_name || item.worker_id, renderStageLabel(t.stage), t.device, t.pipeline),
        progress("总体进度", t.progress), progress("FFmpeg", t.render), caption(`${fps(t.fps)} · ${speed(t.speed)} · 剩余 ${duration(t.eta)}`),
        caption(`已输出 ${duration(m.out_time_seconds)} / ${duration(m.duration_seconds)} · 已运行 ${duration(m.elapsed_seconds)}`),
        renderMetrics(item.metrics), details(item.metrics ?? {}, "编码指标"));
    }) : [caption("暂无渲染执行记录")]), ...renderMetrics(d.task?.render_metrics));
  });
  watch("task assets jobs subtitles render profile dub review errors download", () => {
    const t = d.task;
    if (!t) return;
    const raw = c.assets("video_raw").length, final = c.assets("video_final").length;
    const sub = d.assets.filter(a => ["subtitle_ass", "subtitle_srt"].includes(a.kind)).length;
    const { s, stage, waiting, running, queued, counts, execution, subtitle, conflict, blocked, heading, terminal, postPublished } = currentWork(d);
    const dub = d.dub.find(job => job.request?.auto_p2_source === "video_pipeline");
    const dubFailed = ["failed", "paused", "canceled"].includes(dub?.status);
    const reviewed = ["APPROVED", "PUBLISHING", "PUBLISHED"].includes(t.status);
    const rendered = final || reviewed || ["RENDERED", "READY_FOR_REVIEW"].includes(t.status);
    const subtitled = sub || rendered || t.status === "SUBTITLE_READY";
    const published = t.status === "PUBLISHED", failed = t.status === "FAILED";
    const submitting = d.jobs.filter(item => item.state === "submitting").length;
    const errors = d.jobs.filter(item => ["failed", "unknown"].includes(item.state)).length;
    const rejected = d.review?.enabled && d.review.checked && d.review.ok === false;
    function step(label, done, active, error, text, key) {
      const current = key && key === stage;
      let state = "等待";
      if (current && (conflict || blocked)) state = "需处理";
      else if (key === "subtitle" && queued && running) state = "并行";
      else if ((current && waiting) || (key === "subtitle" && queued) || (key === "dubbing" && dub?.status === "queued")) state = "排队中";
      else if (current && s.state === "running") state = "进行中";
      else if (current && s.state === "awaiting") state = "等待外部结果";
      else if (done) state = "完成";
      else if (error) state = "需处理";
      else if (!terminal && active) state = "进行中";
      if (current && (waiting || blocked || conflict || s.state === "awaiting")) text = key === "subtitle" ? subtitle : stateLabel(s.state);
      if (current && s.state === "running" && !active) text = stateLabel(s.state);
      const detail = key === "subtitle" && counts && !conflict && !blocked ? counts : `${state} · ${text}`;
      return el("div", { "data-state": state }, el("strong", {}, label), caption(detail));
    }
    const steps = [step("入库", true, false, false, date(t.created_at)),
      step("获取视频", raw, d.download?.status === "running", failed && !raw, raw ? `${raw} 个原视频` : c.youtube() ? "等待下载" : "等待上传", "download"),
      step("字幕", subtitled && !counts, running, failed && raw, subtitle || (sub ? `${sub} 个产物` : subtitled ? "已生成" : "等待生成"), "subtitle"),
      step("渲染", rendered && (published || !execution), !published && execution, failed && subtitled, execution && !published ? pct(execution.progress) : final ? `${final} 个成品` : rendered ? "已生成" : "等待压制", "render")];
    if (execution && !published && !conflict) {
      const metrics = telemetry(execution);
      steps.at(-1).append(caption(`${fps(metrics.fps)} · ${speed(metrics.speed)}`));
    }
    if (stage === "dubbing" || dub || (d.profile?.auto_dub_p2 && t.created_by?.includes("auto_youtube"))) steps.push(step(published ? "中文配音（P2）" : "中文配音", dub?.status === "succeeded", dub, dubFailed,
      dub ? `${jobStatusLabel(dub.status)} ${pct(dub.progress)} · ${dub.output?.stage ?? dub.output?.youdub?.stage ?? ""}` : "等待自动配音", "dubbing"));
    if (postPublished && execution) {
      const metrics = telemetry(execution);
      steps.at(-1).append(caption(`P2 封装 ${pct(execution.progress)} · ${fps(metrics.fps)} · ${speed(metrics.speed)}`));
    }
    steps.push(step("审核", reviewed, rendered, rejected, rejected ? "未通过" : reviewed ? "已进入投稿" : "核对稿件"),
      step("投稿", published, submitting, errors, published ? "已发布" : errors ? `${errors} 个异常` : submitting ? `${submitting} 个提交中` : "等待提交", "publish"));
    if (stage === "cleanup") steps.push(step("清理", false, true, false, stateLabel(s.state), "cleanup"));
    workflow.replaceChildren(...steps);
    const go = (key, label, primary = false) => button(label, () => c.switchTab(key), { tone: primary ? "primary" : "secondary" });
    const show = (title, text, primary, secondary = go("logs", "查看日志")) => next.replaceChildren(section(title, caption(text), [primary, secondary]));
    if (t.status === "CANCELED") show("任务已停止", "恢复后将从停止前的阶段继续处理。", action(c, "恢复任务", () => c.control(true)));
    else if (postPublished) show(`主视频已发布 · ${heading}`, stage === "dubbing"
      ? "P1 已发布，P2 配音仍待完成。请核对调度诊断和配音进度，无需重新投稿主视频。"
      : "主视频已发布，后续清理尚未完成。请核对调度诊断和日志。",
      go(stage === "dubbing" ? "subtitle" : "logs", stage === "dubbing" ? "查看配音详情" : "查看日志", true), go("publish", "投稿记录"));
    else if (published) show("流程已完成", "可下载成品或核对平台回执。", go("media", "查看成品", true), go("publish", "投稿记录"));
    else if (conflict || blocked || waiting || queued) show(conflict ? "刷新核对状态" : blocked ? "检查调度阻塞" : "查看领取进度",
      conflict ? "请先刷新状态，不要重复提交。" : blocked ? "请核对调度诊断和处理队列。" : "可在处理队列查看积压与领取情况，无需重复提交。",
      waiting || blocked || conflict ? go("logs", "查看日志") : queueLink(), button("刷新状态", () => c.reload()));
    else if (!failed && dub && dub.status !== "succeeded") show(dubFailed ? "自动配音需要处理" : `配音 · ${jobStatusLabel(dub.status)}`, dub.error_message || "P2 就绪后将与 P1 一起投稿。", go("subtitle", "查看配音详情", true));
    else if (!failed && (running || submitting || execution || s?.state === "running" || s?.state === "awaiting")) show(heading || "等待处理结果", submitting ? "正在提交稿件，请勿重复投稿。" : "可查看日志了解进度，无需重复提交。", go("logs", "查看日志", true), button("刷新状态", () => c.refresh()));
    else if (errors && failed) show("投稿需要处理", "请先核对平台回执。", go("publish", "投稿记录", true));
    else if (!c.available("assets")) show("等待媒体资产", "资产未就绪，暂时无法判断下一步。", button("刷新资产", () => c.load("assets", true)));
    else if (!raw && !final) show("获取源视频", "尚无原始视频。", go("media", c.youtube() ? "去下载视频" : "去上传视频", true));
    else if (failed && d.subtitles.some(job => job.status === "failed")) show("字幕任务失败", "可从已有产物继续处理。", action(c, "从失败处继续", () => c.submitSubtitle(true)));
    else if (failed) show("任务失败", "请先查看日志定位失败阶段。", go("logs", "查看日志", true), go("media", "媒体与资产"));
    else if (!final && !c.available("subtitles")) show("字幕记录待确认", "读取作业状态后再决定是否提交。", button("刷新状态", () => c.refresh()));
    else if (!final) show("生成字幕和最终视频", "配置语音识别、翻译和渲染参数。", go("subtitle", "去生成字幕", true), go("media", "查看资产"));
    else show(rejected ? "审核未通过" : "配置并提交投稿", rejected ? d.review.reason : "请确认封面、标题、分区和审核结果。", go("publish", "去投稿", true), go("media", "下载成品"));
  });
}
