import { useCallback, useEffect, useRef, useState } from "react";
import { fetchJson } from "../lib/http";
import { orchestratorUrl } from "../lib/urls";

type TtsProvider = "voxcpm2" | "moss-tts";
type NativeStatus = {
  engine: string; model?: string; tts_provider: TtsProvider;
  installed: boolean; moss_installed?: boolean;
  enabled: boolean; accepting_jobs: boolean;
  active_jobs: number; busy: boolean; mode: string; resident: boolean;
  gpu_loaded: boolean | null; resident_provider?: TtsProvider | null; message: string;
  tts_auto_batch?: boolean; tts_batch_size?: number;
  moss_auto_batch?: boolean; moss_batch_size?: number; moss_idle_seconds?: number;
  resident_idle_released?: boolean;
  parallel_phases?: boolean;
};
type Summary = { native: NativeStatus; worker: { state: string } };
const workerLabels: Record<string, string> = {
  unconfigured: "未配置", not_started: "未启动", running: "运行中，等待首次轮询",
  idle: "空闲", busy: "忙碌", paused: "已暂停", fault: "故障", heartbeat_timeout: "心跳超时",
};

export default function SettingsDubbingPage() {
  const [state, setState] = useState<Summary | null>(null);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [message, setMessage] = useState<string | null>(null);
  const [statusError, setStatusError] = useState<string | null>(null);
  const refreshing = useRef(false);
  const [batchDraft, setBatchDraft] = useState<{enabled:boolean;size:number;idleSeconds?:number} | null>(null);

  const refresh = useCallback(async () => {
    if (refreshing.current) return;
    refreshing.current = true;
    try {
      const value = await fetchJson<Summary>(orchestratorUrl("/settings/dubbing"));
      if (!["youdub:voxcpm2", "youdub:moss-tts"].includes(value.native.engine)) {
        setState(null);
        setStatusError("当前后端不是 YouDub，已禁用控制。请检查服务配置。");
        return;
      }
      setState(value);
      setStatusError(null);
    } catch (reason) { setStatusError(String(reason)); }
    finally { refreshing.current = false; }
  }, []);
  useEffect(() => {
    void refresh();
    const timer = window.setInterval(() => void refresh(), 5000);
    return () => window.clearInterval(timer);
  }, [refresh]);

  async function switchProvider(provider: TtsProvider) {
    if (!native || provider === native.tts_provider) return;
    if (native.active_jobs > 0) {
      setError("仍有配音任务排队或执行，完成后才能切换模型。");
      return;
    }
    setBusy(true); setError(null); setMessage(null);
    try {
      const value = await fetchJson<NativeStatus>(orchestratorUrl("/settings/dubbing/provider"), {
        method: "PUT", headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ provider }),
      });
      setState(prev => prev ? { ...prev, native: value } : prev);
      setBatchDraft(null);
      setMessage(provider === "moss-tts"
        ? "已切换到 MOSS 8B。后续新任务使用 MOSS；历史任务仍按原模型快照恢复。"
        : "已切换到 VoxCPM2。后续新任务使用 VoxCPM2；历史任务仍按原模型快照恢复。");
      await refresh();
    } catch (reason) { setError(String(reason)); }
    finally { setBusy(false); }
  }

  async function controlYouDub(enabled: boolean, resident?: boolean) {
    setBusy(true); setError(null); setMessage(null);
    try {
      await fetchJson(orchestratorUrl("/settings/dubbing/native"), {
        method: "PUT", headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ enabled, resident }),
      });
      setMessage(enabled ? "已更新 YouDub 控制设置。" : "已停用配音。");
      await refresh();
    } catch (reason) { setError(String(reason)); }
    finally { setBusy(false); }
  }

  async function saveBatch() {
    if (!batchDraft || !native) return;
    setBusy(true); setError(null); setMessage(null);
    const moss = native.tts_provider === "moss-tts";
    const endpoint = moss ? "/settings/dubbing/moss-batch" : "/settings/dubbing/batch";
    const body = moss
      ? { moss_auto_batch: batchDraft.enabled, moss_batch_size: batchDraft.size, moss_idle_seconds: batchDraft.idleSeconds ?? native.moss_idle_seconds ?? 60 }
      : { tts_auto_batch: batchDraft.enabled, tts_batch_size: batchDraft.size };
    try {
      const value = await fetchJson<NativeStatus>(orchestratorUrl(endpoint), {
        method:"PUT", headers:{"Content-Type":"application/json"},
        body:JSON.stringify(body),
      });
      setState(prev => prev ? { ...prev, native: value } : prev);
      setBatchDraft(null);
      setMessage((moss ? "MOSS 8B" : "VoxCPM2") + " 批量参数已保存，下次 TTS 阶段生效。");
      await refresh();
    } catch (reason) { setError(String(reason)); }
    finally { setBusy(false); }
  }

  const native = state?.native;
  const moss = native?.tts_provider === "moss-tts";
  const modelReady = moss ? native?.moss_installed === true : native?.installed === true;
  const residentMismatch = native?.resident === true
    && native.gpu_loaded !== true
    && native.resident_provider != null
    && native.resident_provider !== native.tts_provider;
  const batch = batchDraft ?? (moss
    ? { enabled: native?.moss_auto_batch ?? true, size: native?.moss_batch_size ?? 16, idleSeconds: native?.moss_idle_seconds ?? 60 }
    : { enabled: native?.tts_auto_batch ?? true, size: native?.tts_batch_size ?? 32 });
  const controlsUnavailable = busy || !native || statusError !== null;
  return <section className="space-y-5">
    <h1 className="text-xl font-semibold">中文配音 · YouDub / VoxCPM2 / MOSS 8B</h1>
    <div className="vr-section space-y-4">
      <h2 className="font-semibold">配音模型选择</h2>
      {statusError ? <p role="alert" className="text-sm text-amber-700">状态暂不可用，保留上次数据；{statusError}</p> : !native ? <p role="status" className="text-sm text-slate-500">正在获取 YouDub 状态…</p> : null}
      <label className="block space-y-1 text-sm">
        当前 TTS Provider
        <select
          className="vr-input block w-full max-w-md"
          value={native?.tts_provider ?? "voxcpm2"}
          disabled={controlsUnavailable || (native?.active_jobs ?? 0) > 0}
          onChange={e => void switchProvider(e.target.value as TtsProvider)}
        >
          <option value="voxcpm2">VoxCPM2（现有默认模型）</option>
          <option value="moss-tts" disabled={native?.moss_installed !== true}>MOSS-TTS-v1.5 · 8B（新增）</option>
        </select>
      </label>
      <div className="grid gap-3 rounded-xl border border-slate-200 bg-slate-50/80 p-4 text-sm dark:border-slate-800 dark:bg-slate-950/50 md:grid-cols-2 2xl:grid-cols-3">
        <span>模型：{!native ? "未知" : modelReady ? (native.model ?? (moss ? "MOSS 8B" : "VoxCPM2")) + " 已安装" : "尚未就绪"}</span>
        <span>控制：{!native ? "未知" : native.enabled ? "已启用" : "已停用"}</span>
        <span>任务：{native?.active_jobs ?? "未知"} 项</span>
        <span>配音 Worker：{state ? workerLabels[state.worker.state] ?? "未知" : "未知"}</span>
        <span>显存：{!native ? "未知" : native.gpu_loaded === true ? "模型已驻留" : native.resident_idle_released ? "空闲显存已释放" : residentMismatch ? `正在从${native.resident_provider === "moss-tts" ? "MOSS 8B" : "VoxCPM2"}切换到${moss ? "MOSS 8B" : "VoxCPM2"}` : native.resident ? "正在预热 / 执行中" : native.busy ? "任务使用中" : "按需加载"}</span>
        <span>合成后交由原有对齐与混音流程</span>
      </div>
      <p className="text-sm text-slate-600">{native?.message}</p>
      <p className="text-xs text-slate-500">切换仅影响新建任务。已有任务的 Provider 写入源指纹，恢复和重试不会因全局设置变化而偷偷换模型。切换前必须清空配音队列。</p>
      <div className="flex flex-wrap gap-3">
        <button type="button" disabled={controlsUnavailable || !modelReady || native?.enabled} onClick={() => void controlYouDub(true)} className="rounded bg-sky-800 px-4 py-2 text-sm text-white disabled:opacity-50">启用配音</button>
        <button type="button" disabled={controlsUnavailable || !native?.enabled || (native?.active_jobs ?? 0) > 0} onClick={() => void controlYouDub(false)} className="rounded border px-4 py-2 text-sm disabled:opacity-50">停用配音</button>
        <button type="button" disabled={busy} onClick={() => void refresh()} className="rounded border px-4 py-2 text-sm">刷新</button>
      </div>
      <div className="rounded border border-slate-200 p-3 space-y-2">
        <label className="flex items-center gap-2 text-sm">
          <input type="checkbox" checked={Boolean(native?.resident)} disabled={controlsUnavailable || !native?.enabled || (native?.active_jobs ?? 0) > 0} onChange={e => void controlYouDub(true,e.target.checked)}/>
          任务结束后保留 {moss ? "MOSS 8B" : "VoxCPM2"} 显存驻留
        </label>
        <p className="text-xs text-slate-500">
          {moss
            ? "MOSS 常驻至少需要约 24 GiB 可用显存启动；共享 GPU 时建议先使用按需加载。批量推理期间仍由 Rust GPU 阶段调度控制。"
            : "默认按需加载。排队或执行期间禁止切换驻留；驻留需要足够的可用显存。"}
        </p>
      </div>
      <details className="rounded-xl border border-slate-200 p-4 dark:border-slate-800" open>
        <summary className="cursor-pointer text-sm font-semibold">{moss ? "MOSS 8B 批量语音生成" : "VoxCPM2 批量语音生成"} · 高级性能设置</summary>
        <div className="mt-4 space-y-3">
        {moss && <label className="block text-sm">驻留空闲释放（15–600 秒）
          <input type="number" min={15} max={600} step={1} value={batch.idleSeconds ?? 60} disabled={controlsUnavailable}
            className="ml-2 vr-input w-24" onChange={e=>setBatchDraft({...batch,idleSeconds:Math.max(15,Math.min(600,Math.trunc(Number(e.target.value)||60)))})}/>
          <span className="block text-xs text-slate-500">仅释放 GPU 权重，保留 CPU 参考缓存，下次任务自动恢复。</span>
        </label>}
        <label className="flex items-center gap-2 text-sm">
          <input type="checkbox" checked={batch.enabled} disabled={controlsUnavailable}
            onChange={e=>setBatchDraft({...batch,enabled:e.target.checked})}/>
          启用自动批量推理
        </label>
        <label className="block text-sm">
          最大批量大小（1–32）
          <input type="number" min={1} max={32} step={1} value={batch.size} disabled={controlsUnavailable}
            className="ml-2 vr-input w-24" onChange={e=>setBatchDraft({...batch,size:Math.max(1,Math.min(32,Math.trunc(Number(e.target.value)||1)))})}/>
        </label>
        <p className="text-xs text-slate-500">
          {moss
            ? "MOSS 默认 Batch 16；Batch 32 仅建议独占 V100 时使用（实测峰值 27.14 GiB）。参考音频按 SHA256 编码缓存，按语音长度分桶，OOM 自动二分缩批、单条独立重试和保存。"
            : "按预计语音长度分桶；不同参考音频独立处理。显存不足时自动缩批，异常片段单独重试。修改仅影响下一次 TTS 阶段。"}
        </p>
        <button type="button" disabled={controlsUnavailable||!batchDraft} onClick={()=>void saveBatch()} className="rounded-lg bg-sky-800 px-4 py-2 text-sm text-white disabled:opacity-50">保存批量设置</button>
        </div>
      </details>
      {error && <p role="alert" className="break-all text-sm text-red-700">{error}</p>}
      {message && <p className="text-sm text-emerald-700">{message}</p>}
    </div>
  </section>;
}
