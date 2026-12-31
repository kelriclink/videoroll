/** Pick a registered P2 from a successful job on the same task, not the latest asset. */
export function buildBilibiliMultipartParts(jobs, assets, selectedP1Key = "") {
  const p1 = assets.find((asset) => asset.kind === "video_final"
    && (!selectedP1Key || asset.storage_key === selectedP1Key));
  const owned = assets.filter((asset) => p1?.task_id && asset.task_id === p1.task_id);
  const matched = jobs.find((job) => {
    if (!p1?.task_id || job.task_id !== p1.task_id || job.status !== "succeeded") return false;
    // YouDub may record the raw input rather than P1, or omit this legacy key.
    const { video_key: output, subtitle_video_key: input } = job.output ?? {};
    if (!output || output === p1.storage_key) return false;
    if (input && !owned.some((asset) => asset.storage_key === input
        && (asset.kind === "video_raw" || asset.kind === "video_final"))) return false;
    return owned.some((asset) => asset.kind === "video_dubbed" && asset.storage_key === output);
  });
  if (!matched) {
    throw new Error("找不到同一视频任务对应的 P1 和 P2 成品，请先完成中文配音并刷新资产");
  }
  return {
    video_key: p1.storage_key,
    video_parts: [
      { video: { type: "storage", key: p1.storage_key }, title: "P1 中文字幕版" },
      { video: { type: "storage", key: matched.output.video_key }, title: "P2 中文配音版" },
    ],
  };
}

export function storageStateGuidance(platform, accountName) {
  const name = accountName.trim() || "creator";
  return {
    command: `sau ${platform} login --account ${name}`,
    path: `cookies/${platform}_${name}.json`,
  };
}

export function activeAccountsForPlatform(accounts, platform) {
  return accounts.filter((account) => account.platform === platform && account.is_active);
}

export function enabledPublishPlatforms(settings) {
  return ["bilibili", "douyin", "xiaohongshu", "kuaishou"].filter((platform) => settings[platform] === true);
}

const loginLabels = {
  starting: "正在准备登录窗口",
  running: "登录窗口已打开，可扫码并完成安全校验",
  canceling: "正在关闭登录窗口",
  canceled: "登录已取消",
  succeeded: "登录成功，账号状态已加密保存",
  failed: "登录失败",
};

export function loginSessionLabel(session) {
  const base = Object.hasOwn(loginLabels, session.state) ? loginLabels[session.state] : "状态未知";
  return session.message ? `${base} · ${session.message}` : base;
}

export function socialPublishBrowserUrl(platform) {
  if (platform !== "douyin") return null;
  return "/social-publish/vnc.html?autoconnect=1&resize=scale&path=/social-publish/websockify";
}

export function buildPublishActionPayload(args) {
  const { platform, accountId, videoKey, coverKey, meta, typeidMode, schedule, skipReview, forceRetry } = args;
  const bili = platform === "bilibili";
  const platformOptions = bili ? { typeid_mode: typeidMode } : schedule ? { schedule } : {};
  return {
    platform,
    account_id: bili ? accountId || null : accountId,
    video_key: videoKey || null,
    cover_key: coverKey || null,
    ...(bili && { typeid_mode: typeidMode }),
    meta,
    platform_options: { [platform]: platformOptions },
    skip_review: skipReview,
    force_retry: Boolean(forceRetry),
  };
}
