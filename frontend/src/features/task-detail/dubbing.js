import { tasksApi } from "../../api.js";
import { Link, Select, TechnicalDetails, el } from "../../components/ui.js";
import { createYouDubOperationKey } from "../../lib/dubbingOperationKey.js";
import { jobStatusLabel } from "../../lib/executionPresentation.js";
import { action, actions, blocked, button, caption, card, download, failure, field, grid, option, progress, rows, section, stack } from "./ui.js";

const engines = new Set(["youdub:voxcpm2", "youdub:moss-tts"]);
const active = new Set(["queued", "preparing", "synthesizing", "aligning", "mixing", "pause_requested", "cancel_requested"]);
const stages = { download: "读取视频", separate: "分离声音", asr: "检查字幕", asr_fix: "校正原文", translate: "加载中文翻译",
  split_audio: "切分参考声音", tts: "合成语音", merge_audio: "对齐与混音", merge_video: "合成视频" };

export function dubbing(c, panel) {
  const { data: d, id, signal } = c;
  const status = caption(), raw = caption(), reason = caption(), latest = stack(), older = stack();
  const history = TechnicalDetails({ summary: "历史配音记录", children: older });
  const subtitle = Select({ children: [], onChange: () => { chosen = subtitle.value; sync(); } });
  let chosen;
  function why() {
    if (!c.available("engine") || !engines.has(d.engine?.native?.engine)) return "YouDub 引擎状态不可用。";
    if (d.engine.native.accepting_jobs !== true || d.engine.worker?.available !== true) return "配音服务暂未就绪，请检查引擎和 Worker。";
    if (!c.available("dub") || !c.available("subtitles") || !c.available("assets")) return "等待配音记录、字幕与资产。";
    if (d.task?.status === "CANCELED") return "请先恢复任务。";
    if (d.dub.some(job => active.has(job.status))) return "已有配音任务正在执行。";
    if (!subtitle.value) return "请先完成并选择中文字幕作业。";
    const videos = c.assets("video_raw");
    if (videos.length !== 1 || !videos[0].storage_key) return "需要且仅能有一个原视频，不能使用已烧录字幕的 P1。";
    return "";
  }
  function sync() {
    reason.textContent = why();
    blocked(c, start, why());
    subtitle.disabled = d.dub.some(job => active.has(job.status));
  }
  const start = action(c, "开始完整视频配音", () => c.write("配音任务已提交", async () => {
    if (why()) throw new Error(why());
    const result = await tasksApi.startDubbing(id, { subtitle_job_id: subtitle.value, subtitle_video_key: c.assets("video_raw")[0].storage_key,
      model_path: d.engine.native.engine, operation_key: createYouDubOperationKey(), voice: "reference", preview_only: false }, { signal });
    await c.refresh(["dub", "engine"]);
    return result.job_id;
  }), { tone: "primary" });
  panel.append(section("YouDub · 中文配音", [status, grid(field("中文稿", subtitle), raw), reason,
    actions(start, button("刷新状态", () => c.refresh(["assets", "dub", "engine"]))), latest, history], Link({ to: "/settings/dubbing", children: "引擎管理" }),
  "使用 P1 中文译稿、Demucs 人声分离与当前 TTS 模型，生成完整视频。"));
  c.watch("subtitles", () => {
    const done = d.subtitles.filter(item => item.status === "succeeded" && item.task_id === id);
    subtitle.replaceChildren(...done.map(job => option(job.id, `${job.id.slice(0, 8)} · 已完成`)));
    if (chosen && done.some(item => item.id === chosen)) subtitle.value = chosen;
  });
  c.watch("task engine dub assets subtitles errors", () => {
    const engine = d.engine?.native;
    status.textContent = engine ? `模型 ${engine.model || engine.engine} · ${engine.installed ? "已安装" : "未安装"} · ${engine.enabled ? "已启用" : "未启用"} · Worker ${d.engine.worker?.available ? "运行中" : "不可用"}` : "正在读取引擎状态…";
    const videos = c.assets("video_raw");
    raw.textContent = `原视频：${videos.length === 1 ? videos[0].storage_key : `${videos.length} 个`}`;
    sync();
  });
  function control(job, command) {
    const retry = command === "retry";
    return c.write(retry ? "已提交配音重试" : command === "pause" ? "已请求安全暂停" : "已请求取消配音", async () => {
      if (!d.dub.some(item => item.id === job.id && item.status === job.status && item.task_id === id)) throw new Error("配音作业状态已改变");
      if (retry) await tasksApi.retryDubbing(id, job.id, { signal });
      else await tasksApi.controlDubbing(id, job.id, command, { signal });
      await c.refresh(["dub", "engine"]);
    }, command === "cancel" ? { title: "取消配音？", message: `仅取消配音作业 ${job.id}。`, confirmLabel: "取消配音", tone: "danger" } : null);
  }
  function draw(job) {
    const out = job.output ?? {}, model = job.request?.model_path, review = out.quality_review;
    const native = job.task_id === id && (engines.has(model) || out.engine === "youdub");
    const retry = native && (["failed", "paused"].includes(job.status) || review?.status === "needs_review");
    const running = native && active.has(job.status) && !job.status.endsWith("_requested");
    const find = key => key && d.assets.find(item => item.storage_key === key);
    return card(actions(el("strong", {}, native ? `YouDub · ${model === "youdub:moss-tts" ? "MOSS 8B" : "VoxCPM2"}` : "历史配音记录（只读）"), jobStatusLabel(job.status), caption(job.id)),
      progress(out.stage || out.youdub?.stage || "配音进度", job.progress),
      caption(`片段 ${out.segments_completed ?? "—"}/${out.segments_total ?? "—"} · 尝试 ${out.attempt ?? "—"}/${out.max_attempts ?? "—"} · 时长 ${out.duration ?? "—"} 秒`),
      actions(out.youdub?.stages?.map(stage => el("span", { className: "vr-chip" }, `${stages[stage.name] ?? stage.name}：${jobStatusLabel(stage.status)}`, stage.progress != null && ` ${stage.progress}%`))),
      review && caption(review.status === "passed" ? "字幕内容初筛通过" : `质量待复核，已阻止自动 P2 投稿（${review.reason ?? review.issue_count ?? "参考校验未通过"}）`), failure(job.error_message),
      actions(download(id, find(out.video_key), "下载配音 MP4"), download(id, find(out.audio_key), "下载中文 WAV"),
        retry && !active.has(job.status) && action(c, review?.status === "needs_review" ? "按字幕参考重新配音" : "断点继续", () => control(job, "retry")),
        running && action(c, "暂停", () => control(job, "pause")), running && action(c, "取消配音", () => control(job, "cancel"), { tone: "danger" })));
  }
  const showLatest = rows(latest, draw, "暂无配音作业"), showOlder = rows(older, draw, "暂无历史配音");
  c.watch("dub assets", () => {
    const keys = d.assets.map(asset => [asset.id, asset.storage_key]);
    showLatest(d.dub.slice(0, 1), keys);
    showOlder(d.dub.slice(1), keys);
    history.hidden = d.dub.length < 2;
  });
}
