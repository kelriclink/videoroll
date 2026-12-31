import { fetchText } from "../http.js";
import { orchestratorUrl } from "../urls.js";
import { get, post, put, remove, segment } from "./request.js";

const task = (id) => `/tasks/${segment(id)}`;
const asset = (id, assetId) => `${task(id)}/assets/${segment(assetId)}`;
const dubbing = (id, jobId) => `${task(id)}/dubbing_jobs/${segment(jobId)}`;
const speech = (id, jobId, index) => `${dubbing(id, jobId)}/segments/${segment(index)}`;

function upload(id, kind, file, options) {
  const body = new FormData();
  body.append("file", file, file.name);
  return post(`${task(id)}/upload/${kind}`, body, options);
}

export const tasksApi = {
  get: (id, options) => get(task(id), options),
  assets: (id, options) => get(`${task(id)}/assets`, options),
  playoutAssets: (id, options) => get(`${task(id)}/playout-assets`, options),
  addToPlayout: (id, assetId, options) => post(`${asset(id, assetId)}/playout`, undefined, options),
  subtitleJobs: (id, options) => get(`${task(id)}/subtitle_jobs`, options),
  dubbingJobs: (id, options) => get(`${task(id)}/dubbing_jobs`, options),
  startDubbing: (id, request, options) => post(`${task(id)}/actions/dubbing`, request, options),
  rerunDubbing: (id, jobId, request, forceRegenerate = false, options) =>
    post(`${dubbing(id, jobId)}/rerun?regenerate=${Boolean(forceRegenerate)}`, request, options),
  controlDubbing: (id, jobId, action, options) =>
    post(`${dubbing(id, jobId)}/control?action=${encodeURIComponent(action)}`, undefined, options),
  confirmDubbing: (id, jobId, options) => post(`${dubbing(id, jobId)}/confirm`, undefined, options),
  retryDubbing: (id, jobId, options) => post(`${dubbing(id, jobId)}/retry`, undefined, options),
  dubbingSegments: (id, jobId, offset = 0, limit = 30, options) =>
    get(`${dubbing(id, jobId)}/segments?${new URLSearchParams({ offset, limit })}`, options),
  updateDubbingSpeech: (id, jobId, index, speechText, options) =>
    put(speech(id, jobId, index), { speech_text: speechText }, options),
  suggestDubbingSpeech: (id, jobId, index, options) =>
    post(`${speech(id, jobId, index)}/suggest`, undefined, options),
  dubbingPreviewUrl: (id, jobId, index, original = false) =>
    orchestratorUrl(`${speech(id, jobId, index)}/audio${original ? "?original=true" : ""}`),
  publishJobs: (id, options) => get(`${task(id)}/publish_jobs`, options),
  publishBatches: (id, options) => get(`${task(id)}/publish_batches`, options),
  publishReview: (id, options) => get(`${task(id)}/publish_review`, options),
  stop: (id, options) => post(`${task(id)}/actions/stop`, undefined, options),
  resume: (id, options) => post(`${task(id)}/actions/resume`, undefined, options),
  youtubeDownload: (id, options) => post(`${task(id)}/actions/youtube_download`, undefined, options),
  youtubeMeta: (id, options) => post(`${task(id)}/actions/youtube_meta`, undefined, options),
  youtubeDownloadProgress: (id, options) => get(`${task(id)}/youtube_download_progress`, options),
  uploadVideo: (id, file, options) => upload(id, "video", file, options),
  uploadCover: (id, file, options) => upload(id, "cover", file, options),
  deleteAsset: (id, assetId, options) => remove(asset(id, assetId), options),
  assetDownloadUrl: (id, assetId) => orchestratorUrl(`${asset(id, assetId)}/download`),
  assetText(id, assetId, maxBytes, { signal, timeoutMs, retries } = {}) {
    return fetchText(orchestratorUrl(`${asset(id, assetId)}/stream`), {
      headers: { Range: `bytes=-${maxBytes}` }, signal, timeoutMs, retries,
    });
  },
};
