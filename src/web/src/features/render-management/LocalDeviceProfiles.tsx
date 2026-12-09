import { useEffect, useState } from "react";
import { renderManagementApi, type LocalDevicePolicyView, type LocalDeviceProfile, type OverviewJob } from "../../api/renderManagement";

export function LocalDeviceProfiles({jobs}: {jobs?: OverviewJob[]}) {
  const [view, setView] = useState<LocalDevicePolicyView | null>(null);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");
  const load = async () => {
    setBusy(true); setError("");
    try { setView(await renderManagementApi.localDeviceProfiles()); }
    catch (e) { setError(String(e)); }
    finally { setBusy(false); }
  };
  useEffect(() => { void load(); }, []);
  const save = async () => {
    if (!view) return;
    setBusy(true); setError("");
    try { setView(await renderManagementApi.saveLocalDeviceProfiles(view.version, view.profiles)); }
    catch(e) { setError(String(e)); }
    finally { setBusy(false); }
  };
  const update = (key: "intel" | "nvidia", patch: Partial<LocalDeviceProfile>) =>
    setView(v => v && ({...v, profiles:{...v.profiles, [key]:{...v.profiles[key], ...patch}}}));
  const cls = "w-full rounded-lg border border-slate-300 bg-transparent px-2 py-1.5 text-sm dark:border-slate-700";
  return <section className="space-y-3 rounded-xl border border-slate-200 bg-white p-4 dark:border-slate-800 dark:bg-slate-900">
    <div className="flex flex-wrap items-center justify-between gap-2"><div><h3 className="text-sm font-semibold">独立 GPU 渲染参数</h3><p className="mt-1 text-xs text-slate-500">自动处理与渲染管理共用配置；单独保存，不受自动模式底部保存或恢复默认影响。</p></div><div className="flex gap-2"><button disabled={busy} onClick={() => void load()} className="rounded border px-3 py-1 text-xs">重新读取</button><button disabled={busy || !view} onClick={() => void save()} className="rounded bg-sky-600 px-3 py-1 text-xs text-white disabled:opacity-50">保存 GPU 配置</button></div></div>
    {error ? <p className="text-xs text-rose-500">{error}</p> : null}
    {!view ? <p className="text-xs text-slate-500">配置尚未读取。</p> : <>
      <p className="text-xs text-slate-500">{view.configured ? "设备策略已保存" : "尚未保存，当前仍使用原渲染策略"} · 节点并发上限 {view.node_capacity} · 禁用只影响新领取的任务；在途任务继续完成。</p>
      <div className="grid gap-3 lg:grid-cols-2">{(["intel","nvidia"] as const).map(key => {
        const p = view.profiles[key];
        const assigned = jobs?.filter(j => j.state === "running" && j.render_progress?.backend === (key === "intel" ? "vaapi" : "nvidia")).length;
        return <div key={key} className="space-y-3 rounded-lg border border-slate-200 p-3 dark:border-slate-700">
          <div className="flex items-center justify-between"><h4 className="text-sm font-medium">{key === "intel" ? "Intel Arc A380 · VAAPI" : "NVIDIA Tesla V100 · NVENC"}</h4><label className="text-xs"><input type="checkbox" checked={p.enabled} onChange={e=>update(key,{enabled:e.target.checked})}/> 接收任务</label></div>
          <p className="text-xs text-slate-500">{assigned == null ? `并发上限 ${p.slots} 路` : `已分配 ${assigned} / ${p.slots}`}</p>
          <div className="grid grid-cols-2 gap-2 text-xs">
            <label>并发槽<input className={cls} type="number" min={1} max={3} value={p.slots} onChange={e=>update(key,{slots:Number(e.target.value)})}/></label>
            <label>编码格式<select className={cls} value={p.codec} onChange={e=>update(key,{codec:e.target.value,...(key==="nvidia" && e.target.value==="h264" ? {bit_depth:8} : {})})}>{(key==="intel"?["task","av1","h264","hevc"]:["task","h264","hevc"]).map(c=><option key={c} value={c}>{c==="task"?"跟随任务":c.toUpperCase()}</option>)}</select></label>
            {key==="nvidia" ? <label>输出色深<select className={cls} value={p.bit_depth??""} onChange={e=>update(key,{bit_depth:e.target.value===""?null:Number(e.target.value)})}><option value="">跟随源视频</option><option value={8}>8 bit</option><option value={10} disabled={p.codec==="h264"}>10 bit（HEVC Main10）</option></select></label> : null}
            <label>{key==="nvidia"&&p.rate_control==="auto"?"自动失败回退 QP（默认23）":"质量值（留空自动）"}<input className={cls} type="number" min={0} max={key==="intel"?63:51} value={p.quality??""} onChange={e=>update(key,{quality:e.target.value===""?null:Number(e.target.value)})}/></label>
            <label>预设<select className={cls} value={p.preset??""} onChange={e=>update(key,{preset:e.target.value||null})}><option value="">自动</option>{(key==="intel"?["ultrafast","fast","medium","slow","0","4","8","13"]:["p1","p2","p3","p4","p5","p6","p7"]).map(x=><option key={x}>{x}</option>)}</select></label>
            <label>码率控制<select className={cls} value={p.rate_control} onChange={e=>update(key,{rate_control:e.target.value})}>{["auto","cqp","vbr","cbr"].map(x=><option key={x} value={x}>{x==="auto"?"自动（自适应）":x.toUpperCase()}</option>)}</select></label>
            <label>目标码率 kbps<input className={cls} type="number" min={100} max={120000} value={p.bitrate_kbps??""} onChange={e=>update(key,{bitrate_kbps:e.target.value===""?null:Number(e.target.value)})}/></label>
          </div>
        </div>;
      })}</div>
      <div className="grid gap-2 text-xs sm:grid-cols-2">
        <label><input type="checkbox" checked={view.profiles.allow_device_codec} onChange={e=>setView({...view,profiles:{...view.profiles,allow_device_codec:e.target.checked}})}/> 未锁定编码格式的任务允许采用设备首选编码</label>
        <label><input type="checkbox" checked={view.profiles.software_fallback} onChange={e=>setView({...view,profiles:{...view.profiles,software_fallback:e.target.checked}})}/> 允许 CPU 回退</label>
        <label>NVIDIA 设备 UUID（单卡可留空）<input className={cls} value={view.profiles.nvidia_uuid??""} onChange={e=>setView({...view,profiles:{...view.profiles,nvidia_uuid:e.target.value||null}})}/></label>
        <label>NVIDIA 准入最低空闲显存 MiB<input type="number" className={cls} min={1024} max={32768} value={view.profiles.nvidia_min_free_mib} onChange={e=>setView({...view,profiles:{...view.profiles,nvidia_min_free_mib:Number(e.target.value)}})}/></label>
      </div>
    </>}
  </section>;
}
