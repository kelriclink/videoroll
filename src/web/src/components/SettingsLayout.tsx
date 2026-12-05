import { NavLink, Outlet, useLocation } from "react-router-dom";

const groups = [
  {label:"生产流水线",description:"任务来源、编排与媒体处理",items:[
    ["/settings/auto","自动处理","业务阶段、渲染与并发策略","01"],
    ["/settings/youtube","YouTube","下载、代理与自动发现","02"],
    ["/settings/asr","语音识别","ASR 模型、设备与时间轴","03"],
    ["/settings/translate","翻译与 AI","模型服务、推理与字幕风格","04"],
    ["/settings/dubbing","中文配音","TTS、参考音频与显存策略","05"],
  ]},
  {label:"内容与投稿",description:"发布平台与内容审核",items:[
    ["/settings/publish","发布","账号、分区与投稿参数","06"],
    ["/settings/review","审核","内容质量与发布条件","07"],
  ]},
  {label:"系统管理",description:"存储资源与外部访问",items:[
    ["/settings/storage","存储","目录、资源清理与容量","08"],
    ["/settings/api","接口","API 访问与集成","09"],
  ]},
] as const;

export default function SettingsLayout() {
  const {pathname}=useLocation();
  const active=groups.flatMap(g=>[...g.items]).find(([path])=>pathname===path||pathname.startsWith(path+"/"));
  return (
    <div className="space-y-4">
      <div className="rounded-2xl border border-slate-200 bg-white p-5 dark:border-slate-800 dark:bg-slate-900/60">
        <div className="text-xs font-medium uppercase tracking-widest text-slate-400">VideoRoll / Configuration</div>
        <h1 className="mt-2 text-2xl font-semibold tracking-tight">设置中心</h1>
        <p className="mt-2 text-sm text-slate-500">管理生产策略、模型、账号与系统资源。部分配置仅影响后续任务；具体页面的应用范围为准。</p>
      </div>
      <div className="grid min-w-0 gap-4 xl:grid-cols-[220px_minmax(0,1fr)]">
        <nav aria-label="设置导航" className="self-start rounded-xl border border-slate-200 bg-white p-3 dark:border-slate-800 dark:bg-slate-900/50 xl:sticky xl:top-4">
          {groups.map(group=><div key={group.label} className="mb-4 last:mb-0">
            <div className="px-2 text-xs font-semibold text-slate-500">{group.label}</div>
            <div className="mb-2 px-2 text-[11px] text-slate-400">{group.description}</div>
            <div className="grid gap-1 sm:grid-cols-2 xl:grid-cols-1">
              {group.items.map(([to,label,description,num])=><NavLink key={to} to={to} className={({isActive})=>"flex items-start gap-3 rounded-lg border px-3 py-2.5 transition-colors "+(isActive?"border-sky-200 bg-sky-50 text-sky-800 dark:border-sky-900 dark:bg-sky-950/50 dark:text-sky-200":"border-transparent hover:bg-slate-50 dark:hover:bg-slate-800/70")}>
                <span className="mt-0.5 font-mono text-[10px] text-slate-400">{num}</span><span className="min-w-0"><span className="block text-sm font-medium">{label}</span><span className="mt-0.5 block text-[11px] leading-relaxed text-slate-500">{description}</span></span>
              </NavLink>)}
            </div>
          </div>)}
        </nav>
        <div className="vr-settings-content min-w-0 space-y-4">
          {active?<div className="flex flex-wrap items-center gap-2 text-xs text-slate-500"><span>设置中心</span><span>/</span><span className="font-medium text-slate-800 dark:text-slate-200">{active[1]}</span><span className="ml-auto">{active[2]}</span></div>:null}
          <Outlet />
        </div>
      </div>
    </div>
  );
}
