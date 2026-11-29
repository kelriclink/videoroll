import { useCallback, useEffect, useRef, useState } from "react";
import { fetchJson } from "../lib/http";
import { orchestratorUrl } from "../lib/urls";

type NativeStatus = {
  engine: string; installed: boolean; enabled: boolean; accepting_jobs: boolean;
  active_jobs: number; busy: boolean; mode: string; resident: boolean;
  gpu_loaded: boolean | null; message: string;
  service_state?: string; model?: string; model_revision?: string; running_jobs?: number;
  gpu_reserved_bytes?: number | null; gpu_allocated_bytes?: number | null;
  gpu_peak_bytes?: number | null; translator_dtype?: string | null;
  cold_start_seconds?: number | null; last_request_seconds?: number | null;
  successful_requests?: number | null; failed_requests?: number | null;
};
type Summary = { native: NativeStatus; worker: { state: string } };

export default function SettingsDubbingPage() {
  const [state, setState] = useState<Summary | null>(null);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [message, setMessage] = useState<string | null>(null);
  const [statusError, setStatusError] = useState<string | null>(null);
  const refreshing = useRef(false);

  const refresh = useCallback(async () => {
    if (refreshing.current) return;
    refreshing.current = true;
    try {
      const value = await fetchJson<Summary>(orchestratorUrl("/settings/dubbing"));
      if (value.native.engine !== "index-echo:s2st") {
        setState(null);
        setStatusError("当前后端不是 Index-Echo，已禁用控制。请检查服务配置。");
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

  async function controlEcho(enabled: boolean, restart = false, model?: "2B" | "9B") {
    setBusy(true); setError(null); setMessage(null);
    try {
      await fetchJson(orchestratorUrl("/settings/dubbing/native"), {
        method: "PUT", headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ enabled, restart, model }),
      });
      setMessage(restart ? "已请求重启，正在等待模型就绪。" : enabled ? "已请求启动，正在等待模型就绪。" : "已请求停止；新配音任务将等待启动。");
      await refresh();
    } catch (reason) { setError(String(reason)); }
    finally { setBusy(false); }
  }

  const native = state?.native;
  const controlsUnavailable = busy || !native || statusError !== null;
  return <section className="space-y-5">
    <h1 className="text-xl font-semibold">中文配音 · Index-Echo S2ST</h1>
    <div className="rounded border bg-white p-4 space-y-3">
      <h2 className="font-semibold">官方 video-dub 独立推理服务</h2>
      {statusError ? <p role="alert" className="text-sm text-amber-700">状态暂不可用，保留上次数据；{statusError}</p> : !native ? <p role="status" className="text-sm text-slate-500">正在获取 Index-Echo 状态…</p> : null}
      <div className="grid gap-3 text-sm md:grid-cols-3">
        <span>环境：{!native ? "未知" : native.installed ? "已安装" : "尚未就绪"}</span>
        <span>模型：{native?.model ?? "未知"}</span>
        <span>模型显存预留：{native?.gpu_reserved_bytes == null ? "未知" : (native.gpu_reserved_bytes / 1024 ** 3).toFixed(2) + " GiB"}</span>
        <span>推理精度：{native?.translator_dtype ?? "未知"}</span>
        <span>模型冷启动：{native?.cold_start_seconds == null ? "未知" : native.cold_start_seconds.toFixed(1) + " 秒"}</span>
        <span>最近语音片段：{native?.last_request_seconds == null ? "暂无" : native.last_request_seconds.toFixed(2) + " 秒"}</span>
        <span>片段请求：{native?.successful_requests ?? "未知"} 成功 / {native?.failed_requests ?? "未知"} 失败</span>
        <span>服务：{!native ? "未知" : native.accepting_jobs ? "在线" : native.service_state === "failed" ? "异常" : native?.enabled ? "加载中 / 推理忙碌 / 状态暂不可用" : "已暂停"}</span>
        <span>显存：{native?.gpu_loaded === true ? "已驻留" : native?.gpu_loaded === false ? "已释放" : "未知"}</span>
        <span>任务：{native?.active_jobs ?? 0} 项</span>
        <span>Rust Worker：{!state ? "未知" : state.worker.state === "active" ? "运行中" : "未运行"}</span>
      </div>
      <p className="text-sm text-slate-600">{native?.message}</p>
      <label className="flex items-center gap-2 text-sm">
        推理模型
        <select className="rounded border px-3 py-2" value={native?.model === "2B" || native?.model === "9B" ? native.model : ""}
          disabled={controlsUnavailable || !native?.installed || (native?.running_jobs ?? 0) > 0}
          onChange={(e) => { const model = e.target.value; if (model === "2B" || model === "9B") void controlEcho(true, false, model); }}>
          <option value="" disabled>未知</option>
          <option value="2B">2B（标准）</option>
          <option value="9B">9B（高质量）</option>
        </select>
      </label>
      <p className="text-xs text-slate-500">停止会释放显存，暂停期间新配音任务排队；执行中的任务不允许停止或重启。历史配音作业保留。</p>
      <div className="flex flex-wrap gap-3">
        <button type="button" disabled={controlsUnavailable || !native?.installed || native?.accepting_jobs} onClick={() => void controlEcho(true)} className="rounded bg-sky-800 px-4 py-2 text-sm text-white disabled:opacity-50">启动配音</button>
        <button type="button" disabled={controlsUnavailable || !native?.enabled || (native?.running_jobs ?? 0) > 0} onClick={() => void controlEcho(false)} className="rounded border px-4 py-2 text-sm disabled:opacity-50">停止配音</button>
        <button type="button" disabled={controlsUnavailable || !native?.enabled || !native?.installed || (native?.running_jobs ?? 0) > 0} onClick={() => void controlEcho(true,true)} className="rounded border px-4 py-2 text-sm disabled:opacity-50">重启模型</button>
        <button type="button" disabled={busy} onClick={() => void refresh()} className="rounded border px-4 py-2 text-sm">刷新</button>
      </div>
      {error && <p role="alert" className="break-all text-sm text-red-700">{error}</p>}
      {message && <p className="text-sm text-emerald-700">{message}</p>}
    </div>
  </section>;
}
