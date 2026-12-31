import { InlineNotice, Link, Metric, el } from "../../components/ui.js";
import { jobStatusLabel, queueStageLabel, renderStageLabel } from "../../lib/executionPresentation.js";
import { telemetry, activeStates, duration, fps, speed, renderMetrics } from "../../pages/render-tools/telemetry.js";
import { action, actions, button, caption, card, date, details, external, grid, pct, progress, section, stack } from "./ui.js";

function scheduling(s) {
  const overdue = !s.blocking_reason && s.wait_seconds >= 600;
  const state = { pending: "等待调度", retry: "等待重试", expired: "租约已过期", missing: "缺少作业", awaiting: "等待外部结果" }[s.state] ?? jobStatusLabel(s.state);
  return InlineNotice({ tone: s.blocking_reason || overdue ? "warning" : "info", title: "调度诊断", children: [
    el("div", {}, `${queueStageLabel(s.current_stage)}（${s.current_stage}） · ${state} · 等待 ${s.wait_seconds ?? "—"} 秒`),
    s.blocking_reason ? `阻塞原因：${s.blocking_reason}` : overdue && "超过 10 分钟未领取，请检查消费者运行模式与队列积压。",
    s.consumer && caption(`预期消费者：${s.consumer} · 可用 ${s.available_consumers ?? "未监测"} · ${s.consumer === "youdub" ? "按近 15 秒推理心跳" : "按本机角色进程"}统计，不代表已通过准入`),
  ] });
}

export function overview(c, panel) {
  const { data: d, watch } = c;
  const next = stack(), workflow = el("div", { className: "td-steps" }), info = stack(), render = stack();
  const schedule = stack(), summary = actions();
  panel.append(section("制作流程", [workflow, schedule]), next, section("当前摘要", summary),
    section("渲染状态", render, Link({ to: "/render", children: "渲染节点" })), section("任务信息", info));
  watch("assets jobs subtitles", () => {
    const subtitles = d.subtitles.filter(item => ["running", "queued"].includes(item.status)).length;
    const failures = d.subtitles.filter(item => item.status === "failed").length;
    const submitting = d.jobs.filter(item => item.state === "submitting").length;
    const errors = d.jobs.filter(item => ["unknown", "failed"].includes(item.state)).length;
    summary.replaceChildren(button(`资产 ${d.assets.length}`, () => c.switchTab("media")),
      button(`字幕运行 / 失败 ${subtitles} / ${failures}`, () => c.switchTab("subtitle")),
      button(`最终视频 ${c.assets("video_final").length}`, () => c.switchTab("media")),
      button(`投稿运行 / 失败 ${submitting} / ${errors}`, () => c.switchTab("publish")));
  });
  watch("task", () => {
    const t = d.task;
    if (!t) return;
    schedule.hidden = !t.scheduling;
    if (t.scheduling) schedule.replaceChildren(scheduling(t.scheduling));
    info.replaceChildren(grid(Metric({ label: "创建时间", value: date(t.created_at), detail: t.created_by }), Metric({ label: "更新时间", value: date(t.updated_at) }),
      Metric({ label: "优先级 / 重试次数", value: `${t.priority ?? "—"} / ${t.retry_count ?? "—"}`, detail: external(t.source_proof_url, "授权证明") })),
      details(t, "任务原始信息"));
  });
  watch("render task", () => {
    const active = d.render.filter(item => activeStates.has(item.state));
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
  watch("task assets jobs subtitles render profile dub review", () => {
    const t = d.task;
    if (!t) return;
    const raw = c.assets("video_raw").length, final = c.assets("video_final").length;
    const sub = d.assets.filter(a => ["subtitle_ass", "subtitle_srt"].includes(a.kind)).length;
    const running = d.subtitles.filter(job => ["queued", "running"].includes(job.status)).length;
    const execution = d.render.find(item => activeStates.has(item.state));
    const dub = d.dub.find(job => job.request?.auto_p2_source === "video_pipeline");
    const dubFailed = ["failed", "paused", "canceled"].includes(dub?.status);
    const reviewed = ["APPROVED", "PUBLISHING", "PUBLISHED"].includes(t.status);
    const rendered = final || reviewed || ["RENDERED", "READY_FOR_REVIEW"].includes(t.status);
    const subtitled = sub || rendered || t.status === "SUBTITLE_READY";
    const published = t.status === "PUBLISHED", failed = t.status === "FAILED";
    const submitting = d.jobs.filter(item => item.state === "submitting").length;
    const errors = d.jobs.filter(item => ["failed", "unknown"].includes(item.state)).length;
    const rejected = d.review?.enabled && d.review.checked && d.review.ok === false;
    function step(label, done, active, error, text) {
      const state = done ? "完成" : error ? "需处理" : active ? "进行中" : "等待";
      return el("div", { "data-state": state }, el("strong", {}, label), caption(state, " · ", text));
    }
    const steps = [step("入库", true, false, false, date(t.created_at)),
      step("获取视频", raw, !raw, failed && !raw, raw ? `${raw} 个原视频` : c.youtube() ? "等待下载" : "等待上传"),
      step("字幕", subtitled, raw || running, failed && raw, sub ? `${sub} 个产物` : running ? `${running} 个作业运行中` : subtitled ? "已生成" : "等待生成"),
      step("渲染", rendered, execution || subtitled, failed && subtitled, final ? `${final} 个成品` : execution ? pct(execution.progress) : rendered ? "已生成" : "等待压制")];
    if (dub || (d.profile?.auto_dub_p2 && t.created_by?.includes("auto_youtube"))) steps.push(step("中文配音", dub?.status === "succeeded", dub, dubFailed,
      dub ? `${jobStatusLabel(dub.status)} ${pct(dub.progress)} · ${dub.output?.stage ?? dub.output?.youdub?.stage ?? ""}` : "等待自动配音"));
    steps.push(step("审核", reviewed, rendered, rejected, rejected ? "未通过" : reviewed ? "已进入投稿" : "核对稿件"),
      step("投稿", published, submitting || reviewed, errors, published ? "已发布" : errors ? `${errors} 个异常` : submitting ? `${submitting} 个提交中` : "等待提交"));
    workflow.replaceChildren(...steps);
    const go = (key, label, primary = false) => button(label, () => c.switchTab(key), { tone: primary ? "primary" : "secondary" });
    const show = (title, text, primary, secondary = go("logs", "查看日志")) => next.replaceChildren(section(title, caption(text), [primary, secondary]));
    if (t.status === "CANCELED") show("任务已停止", "恢复后将从停止前的阶段继续处理。", action(c, "恢复任务", () => c.control(true)));
    else if (published) show("流程已完成", "可下载成品或核对平台回执。", go("media", "查看成品", true), go("publish", "投稿记录"));
    else if (dub && dub.status !== "succeeded") show(dubFailed ? "自动配音需要处理" : `正在配音 · ${pct(dub.progress)}`, dub.error_message || "P2 就绪后将与 P1 一起投稿。", go("subtitle", "查看配音详情", true));
    else if (running || submitting || execution) show("正在处理", submitting ? "正在提交稿件，请勿重复投稿。" : "正在制作字幕或渲染视频。", go("logs", "查看日志", true), button("刷新状态", () => c.refresh()));
    else if (errors && failed) show("投稿需要处理", "请先核对平台回执。", go("publish", "投稿记录", true));
    else if (!c.available("assets")) show("等待媒体资产", "资产未就绪，暂时无法判断下一步。", button("刷新资产", () => c.load("assets", true)));
    else if (!raw && !final) show("获取源视频", "尚无原始视频。", go("media", c.youtube() ? "去下载视频" : "去上传视频", true));
    else if (failed && d.subtitles.some(job => job.status === "failed")) show("字幕任务失败", "可从已有产物继续处理。", action(c, "从失败处继续", () => c.submitSubtitle(true)));
    else if (failed) show("任务失败", "请先查看日志定位失败阶段。", go("logs", "查看日志", true), go("media", "媒体与资产"));
    else if (!final) show("生成字幕和最终视频", "配置语音识别、翻译和渲染参数。", go("subtitle", "去生成字幕", true), go("media", "查看资产"));
    else show(rejected ? "审核未通过" : "配置并提交投稿", rejected ? d.review.reason : "请确认封面、标题、分区和审核结果。", go("publish", "去投稿", true), go("media", "下载成品"));
  });
}
