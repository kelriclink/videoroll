import { useCallback, useEffect, useState } from "react";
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

  const refresh = useCallback(async () => {
    try {
      const value = await fetchJson<Summary>(orchestratorUrl("/settings/dubbing"));
      setState(value);
    } catch (reason) { setError(String(reason)); }
  }, []);
  useEffect(() => {
    void refresh();
    const timer = window.setInterval(() => void refresh(), 5000);
    return () => window.clearInterval(timer);
  }, [refresh]);

  async function switchEngine(enabled: boolean) {
    setBusy(true); setError(null); setMessage(null);
    try {
      await fetchJson(orchestratorUrl("/settings/dubbing/native"), {
        method: "PUT", headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ enabled }),
      });
      setMessage(enabled ?
        "已启用 YouDub：任务开始时加载 VoxCPM2，完成后自动释放显存。" :
        "已停用 YouDub：不再接受新的配音任务。");
      await refresh();
    } catch (reason) { setError(String(reason)); }
    finally { setBusy(false); }
  }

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

  async function switchResidency(resident: boolean) {
    setBusy(true); setError(null); setMessage(null);
    try {
      await fetchJson(orchestratorUrl("/settings/dubbing/native"), {
        method: "PUT", headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ enabled: true, resident }),
      });
      setMessage(resident ?
        "已请求驻留：正在独立进程预热 VoxCPM2；加载完成后显示显存已驻留。" :
        "已关闭驻留，模型使用完后不保留在 GPU。 ");
      await refresh();
    } catch (reason) { setError(String(reason)); }
    finally { setBusy(false); }
  }

  const native = state?.native;
  const echo = native?.engine === "index-echo:s2st";
  if (echo) return <section className="space-y-5">
    <h1 className="text-xl font-semibold">中文配音 · Index-Echo S2ST</h1>
    <div className="rounded border bg-white p-4 space-y-3">
      <h2 className="font-semibold">官方 video-dub 独立推理服务</h2>
      <div className="grid gap-3 text-sm md:grid-cols-3">
        <span>环境：{native?.installed ? "已安装" : "尚未就绪"}</span>
        <span>模型：{native?.model ?? "未知"}</span>
        <span>模型显存预留：{native?.gpu_reserved_bytes == null ? "未知" : (native.gpu_reserved_bytes / 1024 ** 3).toFixed(2) + " GiB"}</span>
        <span>推理精度：{native?.translator_dtype ?? "未知"}</span>
        <span>模型冷启动：{native?.cold_start_seconds == null ? "未知" : native.cold_start_seconds.toFixed(1) + " 秒"}</span>
        <span>最近语音片段：{native?.last_request_seconds == null ? "暂无" : native.last_request_seconds.toFixed(2) + " 秒"}</span>
        <span>片段请求：{native?.successful_requests ?? "未知"} 成功 / {native?.failed_requests ?? "未知"} 失败</span>
        <span>服务：{native?.accepting_jobs ? "在线" : native?.service_state === "failed" ? "异常" : native?.enabled ? "加载中 / 未就绪" : "已暂停"}</span>
        <span>显存：{native?.gpu_loaded === true ? "已驻留" : native?.gpu_loaded === false ? "已释放" : "未知"}</span>
        <span>任务：{native?.active_jobs ?? 0} 项</span>
        <span>Rust Worker：{state?.worker.state === "active" ? "运行中" : "未运行"}</span>
      </div>
      <p className="text-sm text-slate-600">{native?.message}</p>
      <label className="flex items-center gap-2 text-sm">
        推理模型
        <select className="rounded border px-3 py-2" value={native?.model === "2B" || native?.model === "9B" ? native.model : ""}
          disabled={busy || !native?.installed || (native?.running_jobs ?? 0) > 0}
          onChange={(e) => { const model = e.target.value; if (model === "2B" || model === "9B") void controlEcho(true, false, model); }}>
          <option value="" disabled>未知</option>
          <option value="2B">2B（标准）</option>
          <option value="9B">9B（高质量）</option>
        </select>
      </label>
      <p className="text-xs text-slate-500">停止会释放显存，暂停期间新配音任务排队；执行中的任务不允许停止或重启。原 YouDub 历史作业保留。</p>
      <div className="flex flex-wrap gap-3">
        <button type="button" disabled={busy || !native?.installed || native?.accepting_jobs} onClick={() => void controlEcho(true)} className="rounded bg-sky-800 px-4 py-2 text-sm text-white disabled:opacity-50">启动配音</button>
        <button type="button" disabled={busy || !native?.enabled || (native?.running_jobs ?? 0) > 0} onClick={() => void controlEcho(false)} className="rounded border px-4 py-2 text-sm disabled:opacity-50">停止配音</button>
        <button type="button" disabled={busy || !native?.enabled || !native?.installed || (native?.running_jobs ?? 0) > 0} onClick={() => void controlEcho(true,true)} className="rounded border px-4 py-2 text-sm disabled:opacity-50">重启模型</button>
        <button type="button" disabled={busy} onClick={() => void refresh()} className="rounded border px-4 py-2 text-sm">刷新</button>
      </div>
      {error && <p role="alert" className="break-all text-sm text-red-700">{error}</p>}
      {message && <p className="text-sm text-emerald-700">{message}</p>}
    </div>
  </section>;
  return <section className="space-y-5">
    <div>
      <h1 className="text-xl font-semibold">中文配音 · YouDub 引擎管理</h1>
      <p className="mt-1 text-sm text-slate-600">
        仅使用 YouDub 原生 Demucs、VoxCPM2、语音对齐、背景音乐混音与 MP4 合成。
        已下线 Qwen/CosyVoice 旧配音管线。
      </p>
    </div>
    <div className="rounded border bg-white p-4 space-y-4">
      <h2 className="font-semibold">YouDub · VoxCPM2</h2>
      <div className="grid gap-3 text-sm md:grid-cols-3">
        <span>模型：{native?.installed ? "已安装" : "尚未就绪"}</span>
        <span>控制：{native?.enabled ? "已启用（按需加载）" : "已停用"}</span>
        <span>任务：{native?.active_jobs ?? 0} 项正在执行或排队</span>
        <span>Hatchet Worker：{state?.worker.state === "active" ? "运行中" : "未运行"}</span>
        <span>显存：{native?.gpu_loaded === true ? "已驻留" : native?.resident ? "正在预热 / 执行中" : native?.busy ? "任务使用中" : "按需释放"}</span>
        <span>引擎：YouDub 原生独立环境</span>
      </div>
      <p className="text-xs text-slate-600">{native?.message ?? "正在检查引擎运行状态…"}</p>
      <div className="flex flex-wrap gap-3">
        <button type="button" onClick={() => void switchEngine(true)}
          disabled={busy || !native?.installed || native?.enabled}
          className="rounded bg-sky-800 px-4 py-2 text-sm text-white disabled:opacity-50">启用 YouDub 配音</button>
        <button type="button" onClick={() => void switchEngine(false)}
          disabled={busy || !native?.enabled || (native?.active_jobs ?? 0) > 0}
          className="rounded border px-4 py-2 text-sm disabled:opacity-50">停用 YouDub 配音</button>
        <button type="button" disabled={busy} onClick={() => void refresh()}
          className="rounded border px-4 py-2 text-sm">刷新</button>
      </div>
      <div className="rounded border border-slate-200 p-3 space-y-2">
        <div className="text-sm font-medium">VoxCPM2 显存驻留</div>
        <label className="flex items-center gap-2 text-sm">
          <input type="checkbox" checked={Boolean(native?.resident)}
            disabled={busy || !native?.enabled || (native?.active_jobs ?? 0) > 0}
            onChange={(e) => void switchResidency(e.target.checked)}/>
          任务结束后继续保留模型在显存中（加速下一条配音）
        </label>
        <p className="text-xs text-slate-500">
          默认关闭。开启后以独立进程真正驻留并跨任务复用 VoxCPM2；
          为避免与 Qwen/其他推理冲突，需要至少约 12 GiB 可用显存，否则会拒绝开启。
          有排队或运行任务时禁止切换；驻留进程异常退出后，新任务会尝试恢复。
        </p>
      </div>
      <p className="text-xs text-slate-500">
        配音服务“启用”与“显存驻留”独立控制。未开启驻留时任务结束释放 GPU；
        为保护批量处理，排队或运行中不能切换驻留状态或停用引擎。
      </p>
      {error && <p role="alert" className="break-all text-sm text-red-700">{error}</p>}
      {message && <p className="text-sm text-emerald-700">{message}</p>}
    </div>
  </section>;
}
