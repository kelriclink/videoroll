function presentation(label, shortLabel, tone, { inProgress = true, terminal = false, needsAttention = false } = {}) {
  return Object.freeze({ label, shortLabel, tone, inProgress, terminal, needsAttention });
}

const finished = { inProgress: false, terminal: true };
const fallback = presentation("状态未知", "未知", "neutral", { inProgress: false });
const presentations = {
  CREATED: presentation("准备中", "准备", "neutral"),
  INGESTED: presentation("等待处理", "等待", "info"),
  DOWNLOADED: presentation("视频已下载", "已下载", "info"),
  AUDIO_EXTRACTED: presentation("准备字幕", "准备字幕", "info"),
  ASR_DONE: presentation("正在制作字幕", "字幕处理中", "info"),
  TRANSLATED: presentation("正在整理字幕", "字幕处理中", "info"),
  SUBTITLE_READY: presentation("字幕已完成", "字幕完成", "info"),
  RENDERED: presentation("视频已生成", "已生成", "success"),
  READY_FOR_REVIEW: presentation("等待审核", "待审核", "warning", { inProgress: false }),
  APPROVED: presentation("等待发布", "待发布", "warning"),
  PUBLISHING: presentation("正在发布", "发布中", "info"),
  PUBLISHED: presentation("已发布", "已发布", "success", finished),
  FAILED: presentation("需要处理", "失败", "danger", { ...finished, needsAttention: true }),
  CANCELED: presentation("已停止", "已停止", "neutral", finished),
};

export function taskPresentation(status) {
  return Object.hasOwn(presentations, status) ? presentations[status] : fallback;
}

export const taskDisplayLabel = (status) => taskPresentation(status).label;
export const taskIsInProgress = (task) => taskPresentation(task.status).inProgress;
export const taskNeedsAttention = (task) => taskPresentation(task.status).needsAttention;

export function presentTaskError(error, code) {
  const normalized = `${code ?? ""} ${error ?? ""}`.trim().toLowerCase();
  if (!normalized) return null;
  const includesAny = (...parts) => parts.some((part) => normalized.includes(part));
  if (includesAny("model_not_found", "no available channel") || (normalized.includes("503") && normalized.includes("model"))) {
    return {
      title: "翻译模型当前不可用",
      detail: "上游模型或线路暂时没有可用通道，已完成的处理进度通常可以保留。",
      actionHint: "线路恢复后重新执行即可。",
    };
  }
  if (normalized.includes("number_mismatch")) {
    return {
      title: "翻译数字校验未通过",
      detail: "这是旧版本数字校验造成的历史失败记录；新版仅提示数字差异，不再因此中断翻译。",
      actionHint: "可从断点继续运行；历史失败任务不会自动恢复。",
    };
  }
  if (includesAny("timeout", "timed out", "deadline exceeded")) {
    return {
      title: "上游服务响应超时",
      detail: "请求在规定时间内没有完成，通常属于临时网络或服务拥塞。",
      actionHint: "稍后重试通常可以恢复。",
    };
  }
  if (includesAny("input_missing", "source media", "missing input", "找不到输入", "源文件")) {
    return {
      title: "继续处理所需的源文件已缺失",
      detail: "当前任务没有可用于恢复的原始媒体或中间输入，不能安全地从断点继续。",
      actionHint: "需要重新下载或重新创建源媒体后再执行。",
    };
  }
  if (includesAny("503", "service unavailable")) {
    return {
      title: "上游服务暂时不可用",
      detail: "依赖的外部服务当前返回不可用状态。",
      actionHint: "稍后重试。",
    };
  }
  return {
    title: code ? `任务执行失败（${code}）` : "任务执行失败",
    detail: "系统没有识别出可简化的失败原因，请展开技术详情查看原始错误。",
  };
}
