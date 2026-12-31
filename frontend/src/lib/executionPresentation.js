const queueStates = { queued: "等待处理", running: "处理中" };
const queueStages = {
  download: "下载素材", youtube_download: "下载素材", subtitle: "制作字幕", translate: "翻译字幕",
  render: "生成视频", publish: "发布", dubbing: "中文配音", waiting_dubbing: "等待配音",
};
const jobStates = {
  queued: "等待中", pending: "等待中", preparing: "准备中", running: "处理中",
  synthesizing: "生成语音", aligning: "对齐语音", mixing: "混音", uploading: "上传中",
  submitting: "提交中", submitted: "已提交", succeeded: "已完成", published: "已发布",
  failed: "失败", lost: "节点失联", canceled: "已取消", cancel_requested: "正在取消",
  pause_requested: "正在暂停", paused: "已暂停", preview_ready: "预览已就绪",
  needs_review: "需要确认", unknown: "需要确认",
};
const platforms = { bilibili: "哔哩哔哩", douyin: "抖音", xiaohongshu: "小红书", kuaishou: "快手" };

function lookup(labels, value, fallback) {
  const key = String(value ?? "").toLowerCase();
  return Object.hasOwn(labels, key) ? labels[key] : fallback;
}

export const queueStateLabel = (state) => lookup(queueStates, state, "状态未知");
export const queueStageLabel = (stage) => lookup(queueStages, stage, "处理中");
export const jobStatusLabel = (status) => lookup(jobStates, status, "状态未知");
export const publishPlatformLabel = (platform) => lookup(platforms, platform || "bilibili", platform);

export function renderStageLabel(stage) {
  const normalized = String(stage ?? "").toLowerCase();
  if (!normalized) return "";
  if (normalized.includes("upload")) return "回传成品";
  if (normalized.includes("render")) return "生成视频";
  if (normalized.includes("download") || normalized.includes("prepare")) return "准备素材";
  return "处理中";
}
