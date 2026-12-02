import { useCallback, useEffect, useRef, useState } from "react";
import { fetchJson } from "../lib/http";
import { orchestratorUrl } from "../lib/urls";

type NativeStatus = {
  engine: string; installed: boolean; enabled: boolean; accepting_jobs: boolean;
  active_jobs: number; busy: boolean; mode: string; resident: boolean;
  gpu_loaded: boolean | null; message: string;
  tts_auto_batch?: boolean; tts_batch_size?: number;
};
type Summary = { native: NativeStatus; worker: { state: string } };

export default function SettingsDubbingPage() {
  const [state, setState] = useState<Summary | null>(null);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [message, setMessage] = useState<string | null>(null);
  const [statusError, setStatusError] = useState<string | null>(null);
  const refreshing = useRef(false);
  const [batchDraft, setBatchDraft] = useState<{enabled:boolean;size:number} | null>(null);

  const refresh = useCallback(async () => {
    if (refreshing.current) return;
    refreshing.current = true;
    try {
      const value = await fetchJson<Summary>(orchestratorUrl("/settings/dubbing"));
      if (value.native.engine !== "youdub:voxcpm2") {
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

  async function controlYouDub(enabled: boolean, resident?: boolean) {
    setBusy(true); setError(null); setMessage(null);
    try {
      await fetchJson(orchestratorUrl("/settings/dubbing/native"), {
        method: "PUT", headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ enabled, resident }),
      });
      setMessage(enabled ? "已更新 YouDub 控制设置。" : "已停用 YouDub。");
      await refresh();
    } catch (reason) { setError(String(reason)); }
    finally { setBusy(false); }
  }

  async function saveBatch() {
    if (!batchDraft) return;
    setBusy(true); setError(null); setMessage(null);
    try {
      const value = await fetchJson<NativeStatus>(orchestratorUrl("/settings/dubbing/batch"), {
        method:"PUT", headers:{"Content-Type":"application/json"},
        body:JSON.stringify({tts_auto_batch:batchDraft.enabled,tts_batch_size:batchDraft.size}),
      });
      setState(prev=>prev?{...prev,native:value}:prev);
      setBatchDraft(null);
      setMessage("批量配音参数已保存，下次开始语音合成时生效。");
      await refresh();
    } catch (reason) { setError(String(reason)); }
    finally { setBusy(false); }
  }
  const native = state?.native;
  const batch = batchDraft ?? {enabled:native?.tts_auto_batch ?? true,size:native?.tts_batch_size ?? 32};
  const controlsUnavailable = busy || !native || statusError !== null;
  return <section className="space-y-5">
    <h1 className="text-xl font-semibold">中文配音 · YouDub / VoxCPM2</h1>
    <div className="rounded border bg-white p-4 space-y-4">
      <h2 className="font-semibold">原生配音引擎</h2>
      {statusError ? <p role="alert" className="text-sm text-amber-700">状态暂不可用，保留上次数据；{statusError}</p> : !native ? <p role="status" className="text-sm text-slate-500">正在获取 YouDub 状态…</p> : null}
      <div className="grid gap-3 text-sm md:grid-cols-3">
        <span>模型：{!native ? "未知" : native.installed ? "VoxCPM2 已安装" : "尚未就绪"}</span>
        <span>控制：{!native ? "未知" : native.enabled ? "已启用" : "已停用"}</span>
        <span>任务：{native?.active_jobs ?? "未知"} 项</span>
        <span>Rust Worker：{!state ? "未知" : state.worker.state === "active" ? "运行中" : "未运行"}</span>
        <span>显存：{!native ? "未知" : native.gpu_loaded === true ? "已驻留" : native.resident ? "正在预热 / 执行中" : native.busy ? "任务使用中" : "按需释放"}</span>
        <span>原生 48 kHz 语音合成</span>
      </div>
      <p className="text-sm text-slate-600">{native?.message}</p>
      <div className="flex flex-wrap gap-3">
        <button type="button" disabled={controlsUnavailable || !native?.installed || native?.enabled} onClick={() => void controlYouDub(true)} className="rounded bg-sky-800 px-4 py-2 text-sm text-white disabled:opacity-50">启用配音</button>
        <button type="button" disabled={controlsUnavailable || !native?.enabled || (native?.active_jobs ?? 0) > 0} onClick={() => void controlYouDub(false)} className="rounded border px-4 py-2 text-sm disabled:opacity-50">停用配音</button>
        <button type="button" disabled={busy} onClick={() => void refresh()} className="rounded border px-4 py-2 text-sm">刷新</button>
      </div>
      <div className="rounded border border-slate-200 p-3 space-y-2">
        <label className="flex items-center gap-2 text-sm">
          <input type="checkbox" checked={Boolean(native?.resident)} disabled={controlsUnavailable || !native?.enabled || (native?.active_jobs ?? 0) > 0} onChange={e => void controlYouDub(true,e.target.checked)}/>
          任务结束后保留 VoxCPM2 显存驻留
        </label>
        <p className="text-xs text-slate-500">默认按需加载。排队或执行期间禁止切换驻留；驻留需要足够的可用显存。</p>
      </div>
      <div className="rounded border border-slate-200 p-3 space-y-3">
        <h2 className="font-semibold">批量语音生成</h2>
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
        <p className="text-xs text-slate-500">按预计语音长度分桶；不同参考音频独立处理。显存不足时自动缩批，异常片段单独重试。关闭后使用原串行路径。修改仅影响下一次 TTS 阶段。</p>
        <button type="button" disabled={controlsUnavailable||!batchDraft} onClick={()=>void saveBatch()} className="rounded bg-sky-800 px-4 py-2 text-sm text-white disabled:opacity-50">保存批量设置</button>
      </div>
      {error && <p role="alert" className="break-all text-sm text-red-700">{error}</p>}
      {message && <p className="text-sm text-emerald-700">{message}</p>}
    </div>
  </section>;
}
