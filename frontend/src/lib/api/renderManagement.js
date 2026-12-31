import { get, patch, post, put, remove, segment } from "./request.js";

export const systemOverview = (options) => get("/system/overview", { timeoutMs: 10_000, ...options });
export const systemResources = (options) => get("/system/resources", { timeoutMs: 10_000, ...options });

const root = "/render-management";
const worker = (id) => `${root}/workers/${segment(id)}`;
const execution = (id) => `${root}/executions/${segment(id)}`;

export const renderManagementApi = {
  localDeviceProfiles: (options) => get(`${root}/local-device-profiles`, options),
  saveLocalDeviceProfiles: (expectedVersion, profiles, options) =>
    put(`${root}/local-device-profiles`, { expected_version: expectedVersion, profiles }, options),
  connection: (options) => get(`${root}/connection`, options),
  updateConnection: (serverUrl, options) => put(`${root}/connection`, { server_url: serverUrl }, options),
  enrollments: (options) => get(`${root}/enrollments`, options),
  createEnrollment: (payload, options) => post(`${root}/enrollments`, payload, options),
  revokeEnrollment: (id, options) => remove(`${root}/enrollments/${segment(id)}`, options),
  workers: (options) => get(`${root}/workers`, options),
  executions({ limit, workerId, taskId, state, ...options } = {}) {
    const params = new URLSearchParams({ limit: limit ?? 100 });
    if (workerId) params.set("worker_id", workerId);
    if (taskId) params.set("task_id", taskId);
    if (state) params.set("state", state);
    return get(`${root}/executions?${params}`, options);
  },
  controlWorker: (id, payload, options) => patch(worker(id), payload, options),
  controlDevice: (workerId, deviceId, enabled, options) =>
    patch(`${worker(workerId)}/devices/${segment(deviceId)}`, { enabled }, options),
  revokeWorkerCredential: (id, options) => post(`${worker(id)}/revoke-credential`, undefined, options),
  cancelExecution: (id, reason = "管理员取消", options) => post(`${execution(id)}/cancel`, { reason }, options),
  requeueExecution: (id, reason = "管理员重新排队", options) => post(`${execution(id)}/requeue`, { reason }, options),
};
