export function subtitleProgress(job) {
  const p = job.subtitle_progress;
  if (job.stage !== "subtitle" || job.state !== "running" || !Number.isFinite(p)) return null;
  if (p < 5) return "正在检查输入";
  if (p < 20) return "正在提取音频";
  if (p < 55) return "正在识别语音";
  if (p < 60) return "正在准备翻译与摘要";
  if (p >= 98) return "正在登记字幕文件";
  if (p >= 94) return "正在排版并生成字幕";
  const stage = p < 88 ? "正在翻译字幕" : "正在检查字幕质量";
  if (!job.translation_progress) return stage;
  const { completed, batches, translated, rows, reused, parallelism } = job.translation_progress;
  if (![completed, batches, translated, rows, reused, parallelism].every(Number.isSafeInteger)) return stage;
  return `${stage} · 已完成 ${completed}/${batches} 批 · 已翻译 ${translated}/${rows} 句 · 并行上限 ${parallelism} · 断点复用 ${reused} 批`;
}
