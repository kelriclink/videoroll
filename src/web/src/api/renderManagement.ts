import { fetchJson } from "../lib/http";
import { orchestratorUrl } from "../lib/urls";

export type LocalDeviceProfile = { enabled:boolean; slots:number; codec:string; quality:number|null; preset:string|null; rate_control:string; bitrate_kbps:number|null; bit_depth?:number|null };
export type LocalDevicePolicy = { intel:LocalDeviceProfile; nvidia:LocalDeviceProfile; allow_device_codec:boolean; software_fallback:boolean; nvidia_uuid:string|null; nvidia_min_free_mib:number };
export type LocalDevicePolicyView = { version:number; configured:boolean; profiles:LocalDevicePolicy; node_capacity:number };

export type RenderDevice = {
  id: string; name: string; backend: string; path?: string; index?: number | null;
  encoders?: string[]; max_concurrency?: number; active_jobs: number; available_slots?: number;
  status: string; execution_ids?: string[]; enabled?: boolean;
};

export type RenderWorker = {
  id: string; worker_key: string; name: string; platform: string; architecture?: string | null;
  version: string; protocol_version: number; render_spec_versions: number[];
  capabilities: Record<string, unknown>; resources: Record<string, unknown>; labels: Record<string, unknown>;
  status: string; enabled: boolean; draining: boolean; max_concurrency: number; active_jobs: number;
  device_count?: number; detected_capacity?: number; effective_capacity?: number; available_slots?: number;
  last_seen_at: string; stale: boolean; seconds_since_heartbeat: number; credential_active: boolean;
  runtime_engine?: string; device_control_supported?: boolean;
};

export type RenderConnection = { server_url: string; worker_api_path: string; protocol_version: number };
export type RenderEnrollment = { id: string; label: string; status: string; expires_at: string; consumed_at?: string | null; worker_id?: string | null; created_at: string };
export type CreatedEnrollment = { id: string; token: string; server_url: string; expires_at: string };

export type RenderExecution = {
  id: string; render_job_id: string; worker_id: string | null; attempt: number;
  state: string; transfer_mode: string; progress: number;
  runtime_engine?: string; control_supported?: boolean; cancel_supported?: boolean; requeue_supported?: boolean; lease_until?: string | null;
  render_spec: Record<string, unknown>; worker_name?: string | null; task_id?: string | null;
  job_status?: string | null; historical_recovery_status?: string | null; metrics: Record<string, unknown>; log_tail?: string | null;
  error_message?: string | null; heartbeat_at?: string | null; started_at: string; finished_at?: string | null;
};

const json = (body: unknown) => ({ headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) });

export type ResourceSnapshot = {
  sampled_at: string;
  cpu: { percent?: number | null; cores: number; load_average?: number[] | null };
  memory: { total_bytes: number; used_bytes: number; available_bytes: number; percent?: number | null };
  intel_gpu?: { available: boolean; model_name?: string | null; usage_percent?: number | null; render_device?: string; driver?: string; engines?: {name:string;percent:number}[]; detail?: string } | null;
  nvidia_gpu?: { devices: { index:number; name:string; total_mib:number|null; used_mib:number|null; free_mib:number|null; percent:number|null; temperature_c:number|null; power_w:number|null }[]; processes: {pid:number;used_mib:number;role:string}[] } | null;
  cuda_readiness?: {ready:boolean|null;reason:string;sampled_at_unix?:number} | null;
  disks?: ({path:string;total_bytes:number|null;used_bytes:number|null;available_bytes:number|null;percent:number|null}|null)[];
};
export type OverviewJob = {
  id:string;task_id:string;title:string;stage:string;original_stage:string;state:string;created_at:string;updated_at:string;started_at?:string|null;error?:string|null;
  external:boolean;subtitle_progress?:number|null;publish_progress?:number|null;download_progress?:{progress?:number|null;speed?:number|null;eta_seconds?:number|null}|null;
  translation_progress?: {completed:number;batches:number;translated:number;rows:number;reused:number;parallelism:number}|null;
  render_progress?: {progress?:number;fps?:number;speed?:number;eta_seconds?:number|null;operation?:string;observed_at?:string;device_id?:string;backend?:string;codec?:string;encoder?:string;frame?:number;encoded_seconds?:number;duration_seconds?:number}|null;
  dubbing_progress?: {progress?:number;stage?:string;message?:string}|null;
  asr_assignment?: {engine?:string;model?:string}|null;
};
export type LocalRenderNode = { online:boolean|null; accepting:boolean|null; capacity:number; admitted:number; encoding:number; waiting:number; queued?:number; hardware_waiting?:number; failures_1h:number; worker_slots:number };
export type SystemOverview = {
  sampled_at:string;counts:{active:number;attention:number;native_attention:number;stopped:number;published:number;completed:number;total:number;today_completed:number};
  stages:{stage:string;running:number;pending:number;awaiting:number}[];
  jobs:OverviewJob[];attention_tasks:import("../lib/types").Task[];
  local_render:LocalRenderNode;capacities:Record<string,number>;gpu_deferred:number;gpu_deferred_at?:string|null;paused:boolean;
};
export const systemOverview = () => fetchJson<SystemOverview>(orchestratorUrl("/system/overview"), {signal:AbortSignal.timeout(10000)});
export const systemResources = () => fetchJson<ResourceSnapshot>(orchestratorUrl("/system/resources"), {signal:AbortSignal.timeout(10000)});

export const renderManagementApi = {
  localDeviceProfiles: () => fetchJson<LocalDevicePolicyView>(orchestratorUrl("/render-management/local-device-profiles")),
  saveLocalDeviceProfiles: (expected_version:number, profiles:LocalDevicePolicy) => fetchJson<LocalDevicePolicyView>(orchestratorUrl("/render-management/local-device-profiles"), {method:"PUT", ...json({expected_version, profiles})}),
  connection: () => fetchJson<RenderConnection>(orchestratorUrl("/render-management/connection")),
  updateConnection: (server_url: string) => fetchJson<RenderConnection>(orchestratorUrl("/render-management/connection"), { method: "PUT", ...json({ server_url }) }),
  enrollments: () => fetchJson<RenderEnrollment[]>(orchestratorUrl("/render-management/enrollments")),
  createEnrollment: (payload: { label: string; ttl_minutes: number }) =>
    fetchJson<CreatedEnrollment>(orchestratorUrl("/render-management/enrollments"), { method: "POST", ...json(payload) }),
  revokeEnrollment: (id: string) =>
    fetchJson<RenderEnrollment>(orchestratorUrl(`/render-management/enrollments/${id}`), { method: "DELETE" }),
  workers: () => fetchJson<RenderWorker[]>(orchestratorUrl("/render-management/workers")),
  executions: (options: { limit?: number; workerId?: string; taskId?: string; state?: string } = {}) => {
    const params = new URLSearchParams();
    params.set("limit", String(options.limit ?? 100));
    if (options.workerId) params.set("worker_id", options.workerId);
    if (options.taskId) params.set("task_id", options.taskId);
    if (options.state) params.set("state", options.state);
    return fetchJson<RenderExecution[]>(orchestratorUrl(`/render-management/executions?${params.toString()}`));
  },
  controlWorker: (id: string, payload: { enabled?: boolean; draining?: boolean; max_concurrency?: number; worker_key?: string }) =>
    fetchJson<RenderWorker>(orchestratorUrl(`/render-management/workers/${id}`), { method: "PATCH", ...json(payload) }),
  controlDevice: (workerId: string, deviceId: string, enabled: boolean) =>
    fetchJson<RenderWorker>(orchestratorUrl(`/render-management/workers/${workerId}/devices/${encodeURIComponent(deviceId)}`), { method: "PATCH", ...json({ enabled }) }),
  revokeWorkerCredential: (id: string) =>
    fetchJson<RenderWorker>(orchestratorUrl(`/render-management/workers/${id}/revoke-credential`), { method: "POST" }),
  cancelExecution: (id: string, reason = "管理员取消") =>
    fetchJson<RenderExecution>(orchestratorUrl(`/render-management/executions/${id}/cancel`), { method: "POST", ...json({ reason }) }),
  requeueExecution: (id: string, reason = "管理员重新排队") =>
    fetchJson<RenderExecution>(orchestratorUrl(`/render-management/executions/${id}/requeue`), { method: "POST", ...json({ reason }) }),
};
