import { get, post, put, segment } from "./request.js";

const task = (id) => `/tasks/${segment(id)}`;

export const publishApi = {
  getDraft: (id, options) => get(`${task(id)}/publish_meta/draft`, options),
  generateDraft: (id, payload, options) => post(`${task(id)}/publish_meta/draft`, payload, options),
  saveMeta: (id, meta, options) => put(`${task(id)}/publish_meta`, meta, options),
  bilibiliTypes: (options) => get("/bilibili/archive/types", options),
  recommendBilibiliType: (taskId, options) =>
    post("/bilibili/archive/type/recommend", { task_id: taskId }, options),
  review: (id, meta, options) => post(`${task(id)}/actions/publish_review`, { meta }, options),
  submit: (id, payload, options) => post(`${task(id)}/actions/publish`, payload, options),
  appendP2: (id, publishJobId, dubbingJobId, options) =>
    post(`${task(id)}/publish_jobs/${segment(publishJobId)}/append_p2`, { dubbing_job_id: dubbingJobId }, options),
  accounts: (options) => get("/settings/publish/social/accounts", options),
  platformSettings: (options) => get("/settings/publish/platforms", options),
};
