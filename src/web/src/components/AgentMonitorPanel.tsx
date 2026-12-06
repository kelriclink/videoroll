import { useEffect, useMemo, useRef, useState } from "react";
import { Link, useSearchParams } from "react-router-dom";
import { fetchJson } from "../lib/http";
import { useRealtimeSubscription } from "../lib/realtime";
import { orchestratorUrl } from "../lib/urls";
import { reconcileAgentRunStatuses } from "../pages/dashboardPage.helpers";
import { buildAgentMonitorGroups, buildAgentTimeline, filterAgentRuns, mergeAgentRuns, videoGroupKey, videoRunsPath, type AgentVideoGroup, type AgentVideoPage, type AgentMonitorRun } from "./AgentMonitorPanel.helpers";

const labels: Record<string, string> = {
  subtitle_translation_session: "字幕翻译会话", subtitle_translation_batch: "字幕翻译批次",
  subtitle_translation_thinking: "模型流式记录", rag_master: "知识检索 Agent", rag_term_research: "术语研究 Agent",
};
const statusLabels: Record<string,string> = {running:"运行中", succeeded:"已完成", failed:"失败", interrupted:"中断", canceled:"取消", skipped:"跳过", pending:"等待"};
const statusStyle = (status:string) => status==="running"?"text-sky-600 dark:text-sky-300":status==="succeeded"?"text-emerald-600 dark:text-emerald-300":["failed","error"].includes(status)?"text-rose-600 dark:text-rose-300":"text-slate-500";
const time = (value?: string | null) => value && Number.isFinite(Date.parse(value)) ? new Date(value).toLocaleString() : "—";
const text = (v:unknown) => typeof v==="string"?v:"";
const title = (run:AgentMonitorRun) => run.term?.trim() || labels[run.agent_type] || run.agent_type || "Agent";
function modelName(run:AgentMonitorRun) {
  return (run.steps??[]).map(step=>text(step.model)).find(Boolean) || (run.agent_type==="subtitle_translation_thinking"?run.query:"") || "";
}
function jsonText(value:unknown) {
  if(value===undefined || value===null)return "";
  return (typeof value==="string"?value:JSON.stringify(value,null,2)).slice(0,32000);
}
function Activity({run}:{run:AgentMonitorRun}) {
  const timeline=buildAgentTimeline(run);
  return <div className="space-y-4">
    {timeline.length===0?<div className="rounded-xl border border-dashed border-slate-300 p-8 text-center text-sm text-slate-500 dark:border-slate-700">尚无可展示的活动事件。模型未返回流式内容时，此处不会生成虚构的思考记录。</div>:null}
    {timeline.map((item,index)=>item.kind==="event"?<div key={item.key} className="relative border-l border-slate-200 pl-5 dark:border-slate-800">
      <span className="absolute -left-[5px] top-3 h-2 w-2 rounded-full bg-slate-400"/>
      <details className="rounded-xl border border-slate-200 bg-white p-3 dark:border-slate-800 dark:bg-slate-900/50">
        <summary className="cursor-pointer text-sm"><span className="font-mono text-xs text-slate-400">{String(index+1).padStart(2,"0")} </span><span className="font-medium break-all">{text(item.step.action)||text(item.step.tool_name)||text(item.step.kind)||"事件"}</span><span className={"ml-3 text-xs "+statusStyle(text(item.step.status))}>{statusLabels[text(item.step.status)]||text(item.step.status)}</span></summary>
        <div className="mt-3 space-y-2 text-xs text-slate-500">
          {text(item.step.model)?<div>模型：{text(item.step.model)}</div>:null}
          {text(item.step.created_at)||text(item.step.timestamp)?<div>{time(text(item.step.created_at)||text(item.step.timestamp))}</div>:null}
          {(["input","output","error","metadata"] as const).map(key=>jsonText(item.step[key])?<div key={key}><div className="mb-1 font-medium">{({input:"输入",output:"返回",error:"错误",metadata:"元数据"})[key]}</div><pre className="max-h-80 overflow-auto whitespace-pre-wrap break-all rounded-lg bg-slate-100 p-3 font-mono text-xs text-slate-700 dark:bg-slate-950 dark:text-slate-300">{jsonText(item.step[key])}</pre></div>:null)}
        </div>
      </details>
    </div>:<div key={item.key} className="relative border-l border-slate-200 pl-5 dark:border-slate-800">
      <span className={"absolute -left-[5px] top-3 h-2 w-2 rounded-full "+(item.kind==="output"?"bg-sky-500":"bg-violet-500")}/>
      <div className="rounded-xl border border-slate-200 bg-white p-4 dark:border-slate-800 dark:bg-slate-900/60">
        <div className="mb-3 flex items-center gap-2 text-xs font-medium text-slate-500"><span>{item.kind==="output"?"模型输出":"上游返回的推理内容"}</span><span className="ml-auto text-slate-400">{item.chunks} 个片段</span></div>
        <pre className="whitespace-pre-wrap break-words font-sans text-sm leading-7 text-slate-800 dark:text-slate-200">{item.content}</pre>
      </div>
    </div>)}
    {run.error?<div role="alert" className="rounded-xl border border-rose-200 bg-rose-50 p-4 text-sm whitespace-pre-wrap break-words text-rose-700 dark:border-rose-900 dark:bg-rose-950/30 dark:text-rose-200">{run.error}</div>:null}
    {run.result&&Object.keys(run.result).length>0?<details className="rounded-xl border border-slate-200 p-4 dark:border-slate-800"><summary className="cursor-pointer text-sm font-medium">最终结果</summary><pre className="mt-3 max-h-96 overflow-auto whitespace-pre-wrap break-all rounded bg-slate-100 p-3 text-xs dark:bg-slate-900">{jsonText(run.result)}</pre></details>:null}
  </div>;
}

export default function AgentMonitorPanel() {
  const [videos,setVideos]=useState<AgentVideoPage|null>(null);
  const [videoOffset,setVideoOffset]=useState(0);
  const [search,setSearch]=useState("");
  const [videoQuery,setVideoQuery]=useState("");
  const [expanded,setExpanded]=useState<AgentVideoGroup|null>(null);
  const [runs,setRuns]=useState<AgentMonitorRun[]|null>(null);
  const [runOffset,setRunOffset]=useState(0);
  const [error,setError]=useState("");
  const [listError,setListError]=useState("");
  const [query,setQuery]=useState("");
  const [filter,setFilter]=useState("all");
  const [searchParams,setSearchParams]=useSearchParams();
  const selectedId=searchParams.get("run")||"";
  const [detail,setDetail]=useState<AgentMonitorRun|null>(null);
  const [detailError,setDetailError]=useState("");
  const [follow,setFollow]=useState(true);
  const [updated,setUpdated]=useState("");
  const [refresh,setRefresh]=useState(0);
  const scrollRef=useRef<HTMLDivElement|null>(null);
  const initialVideoChosen=useRef(false);
  const detailWake=useRef<(()=>void)|null>(null);
  const groupKey=expanded?videoGroupKey(expanded.task_id):"";
  const current=detail?.id===selectedId?detail:null;
  const pageSize=30;
  const runPageSize=50;
  useEffect(()=>{
    let disposed=false;let busy=false;
    // The directory contains all historical tasks, not just the recent 100 runs.
    const load=async()=>{
      if(busy)return;
      busy=true;
      try{
        const params=new URLSearchParams({limit:String(pageSize),offset:String(videoOffset)});
        if(videoQuery)params.set("search",videoQuery);
        const data=await fetchJson<AgentVideoPage>(orchestratorUrl("/subtitle/agents/videos?"+params),{signal:AbortSignal.timeout(12000)});
        if(!disposed){setVideos(data);setUpdated(new Date().toISOString());setError("");}
      }catch(e){if(!disposed)setError(e instanceof Error?e.message:String(e));}
      finally{busy=false;}
    };
    // Each request is scoped to its current search/page.
    void load();const timer=window.setInterval(()=>void load(),30000);
    return()=>{disposed=true;window.clearInterval(timer);};
  },[videoOffset,videoQuery,refresh]);
  useEffect(()=>{
    if(!videos||expanded||selectedId||initialVideoChosen.current)return;
    if(videos.videos[0]){initialVideoChosen.current=true;setExpanded(videos.videos[0]);}
  },[videos,expanded,selectedId]);
  useEffect(()=>{
    if(!groupKey){setRuns(null);return;}
    let disposed=false;let busy=false;
    const load=async()=>{
      if(busy)return;busy=true;
      try{
        const data=await fetchJson<AgentMonitorRun[]>(orchestratorUrl(videoRunsPath(groupKey,runOffset,runPageSize)),{signal:AbortSignal.timeout(12000)});
        if(!disposed){setRuns(reconcileAgentRunStatuses(mergeAgentRuns(data,[])));setListError("");}
      }catch(e){if(!disposed)setListError(e instanceof Error?e.message:String(e));}
      finally{busy=false;}
    };
    setRuns(null);setListError("");void load();
    const timer=window.setInterval(()=>void load(),8000);
    return()=>{disposed=true;window.clearInterval(timer);};
  },[groupKey,runOffset,refresh]);
  useEffect(()=>{
    if(!selectedId){setDetail(null);setDetailError("");return;}
    if(!/^[0-9a-f-]{36}$/i.test(selectedId)){setDetailError("无效的会话 ID");return;}
    let disposed=false;let busy=false;let terminal=false;let lastLoad=0;
    const load=async()=>{
      if(busy||disposed||Date.now()-lastLoad<800)return;busy=true;lastLoad=Date.now();
      try{
        const row=await fetchJson<AgentMonitorRun>(orchestratorUrl("/subtitle/agents/runs/"+encodeURIComponent(selectedId)),{signal:AbortSignal.timeout(12000)});
        if(!disposed){const reconciled=reconcileAgentRunStatuses(mergeAgentRuns([row],[]))[0];setDetail(reconciled);setDetailError("");terminal=!["running","pending","queued"].includes(reconciled.status);}
      }catch(e){if(!disposed)setDetailError(e instanceof Error?e.message:String(e));}
      finally{busy=false;}
    };
    setDetail(null);setDetailError("");void load();
    detailWake.current=()=>void load();
    const timer=window.setInterval(()=>{if(!terminal)void load();},3000);
    return()=>{disposed=true;detailWake.current=null;window.clearInterval(timer);};
  },[selectedId,refresh]);
  const connection=useRealtimeSubscription(["agents"],event=>{
    if(event.name.startsWith("agent_run.")&&(event.data.run_id===selectedId||event.entity_id===selectedId))detailWake.current?.();
  },()=>detailWake.current?.());
  useEffect(()=>{
    if(!current||expanded||initialVideoChosen.current)return;
    initialVideoChosen.current=true;
    const key=videoGroupKey(current.task_id);
    const video=videos?.videos.find(v=>videoGroupKey(v.task_id)===key);
    setExpanded(video??{task_id:current.task_id??null,title:current.task_id?"任务 "+current.task_id.slice(0,8):"独立调用",source_url:null,total:null,running:null,succeeded:null,issues:null,updated_at:current.updated_at});
  },[current,expanded,videos]);
  const rows=useMemo(()=>filterAgentRuns(runs??[],query,filter),[runs,query,filter]);
  const groups=useMemo(()=>buildAgentMonitorGroups(runs??[]),[runs]);
  const select=(id:string)=>{setSearchParams({run:id});setFollow(true);};
  useEffect(()=>{if(!selectedId&&rows[0])setSearchParams({run:rows[0].id},{replace:true});},[selectedId,rows,setSearchParams]);
  const openVideo=(video:AgentVideoGroup)=>{
    initialVideoChosen.current=true;
    if(groupKey===videoGroupKey(video.task_id)){setExpanded(null);setRuns(null);return;}
    setExpanded(video);setRunOffset(0);setRuns(null);setQuery("");setFilter("all");setSearchParams({});setFollow(true);
  };
  useEffect(()=>{if(follow&&current?.status==="running"&&scrollRef.current)scrollRef.current.scrollTop=scrollRef.current.scrollHeight;},[current?.updated_at,current?.id,current?.status,follow]);
  const childRuns=current?groups.childrenByParent.get(current.id)??[]:[];
  const counts={all:runs?.length??0,running:runs?.filter(r=>r.status==="running").length??0,succeeded:runs?.filter(r=>r.status==="succeeded").length??0,issues:runs?.filter(r=>["failed","error","interrupted","canceled","skipped","partial"].includes(r.status)).length??0};
  const directory=videos?.videos??[];
  const selectedVideo=directory.find(v=>videoGroupKey(v.task_id)===groupKey)??expanded;
  const displayed=selectedVideo&&!directory.some(v=>videoGroupKey(v.task_id)===groupKey)?[selectedVideo,...directory]:directory;
  return <div className="min-w-0 space-y-4">
    <header className="flex flex-wrap items-center justify-between gap-3">
      <div><div className="text-xs font-medium tracking-widest text-slate-500">VIDEOROLL / AGENT WORKSPACE</div><h1 className="mt-1 text-2xl font-semibold tracking-tight">Agent 工作区</h1><p className="mt-1 text-sm text-slate-500">会话、模型输出、工具调用及执行时间线</p></div>
      <div className="flex items-center gap-3 text-xs text-slate-500"><span className="flex items-center gap-2"><span className={"h-2 w-2 rounded-full "+(error?"bg-amber-500":"bg-emerald-500")}/>{error?"同步异常":connection==="connected"?"实时连接":"轮询同步"}</span><button type="button" onClick={()=>setRefresh(n=>n+1)} className="rounded-lg border border-slate-300 px-3 py-2 text-sm dark:border-slate-700">刷新</button></div>
    </header>
    {error?<div role="alert" className="rounded-lg border border-amber-300 bg-amber-50 p-3 text-sm text-amber-900 dark:border-amber-900 dark:bg-amber-950/30 dark:text-amber-200">会话读取失败：{error}。{videos?"保留上次数据。":"暂无快照。"}</div>:null}
    <div className="grid min-w-0 gap-4 lg:grid-cols-[minmax(260px,320px)_minmax(0,1fr)]">
      <section aria-label="视频会话目录" className="min-w-0 rounded-xl border border-slate-200 bg-white dark:border-slate-800 dark:bg-slate-900/40">
        <div className="space-y-3 border-b border-slate-200 p-3 dark:border-slate-800">
          <div className="flex items-center justify-between"><h2 className="font-semibold">视频会话目录</h2><span className="text-xs text-slate-500">{videos?.total??"—"} 个分组</span></div>
          <form onSubmit={e=>{e.preventDefault();setVideoOffset(0);setVideoQuery(search.trim());setVideos(null);setRefresh(n=>n+1);}} className="flex gap-1">
            <input aria-label="搜索视频" value={search} onChange={e=>setSearch(e.target.value)} placeholder="标题、来源链接、任务 ID" className="min-w-0 flex-1 rounded-lg border border-slate-300 bg-transparent px-2 py-2 text-xs dark:border-slate-700"/>
            <button type="submit" className="rounded-lg border px-2 text-xs dark:border-slate-700">搜索</button>
          </form>
          <div className="flex items-center justify-between text-xs text-slate-500">
            <button type="button" disabled={!videoOffset} onClick={()=>{setVideoOffset(n=>Math.max(0,n-pageSize));setVideos(null);}} className="rounded border px-2 py-1 disabled:opacity-30 dark:border-slate-700">上一页</button>
            <span>{Math.floor(videoOffset/pageSize)+1} / {Math.max(1,Math.ceil((videos?.total??0)/pageSize))}</span>
            <button type="button" disabled={!videos||videoOffset+pageSize>=videos.total} onClick={()=>{setVideoOffset(n=>n+pageSize);setVideos(null);}} className="rounded border px-2 py-1 disabled:opacity-30 dark:border-slate-700">下一页</button>
          </div>
        </div>
        <div className="max-h-[72vh] overflow-y-auto p-2">
          {!videos?<p className="p-4 text-xs text-slate-500">正在读取视频目录…</p>:displayed.length===0?<p className="p-4 text-xs text-slate-500">没有匹配的视频。</p>:null}
          {displayed.map(video=>{
            const key=videoGroupKey(video.task_id);
            const opened=key===groupKey;
            return <div key={key} className={"mb-2 rounded-lg border "+(opened?"border-sky-500/50 dark:border-sky-800":"border-slate-200 dark:border-slate-800")}>
              <button type="button" aria-expanded={opened} onClick={()=>openVideo(video)} className="block w-full rounded-lg p-3 text-left hover:bg-slate-100 dark:hover:bg-slate-800/60">
                <div className="flex items-start gap-2"><span className="text-xs text-slate-400">{opened?"▾":"▸"}</span><span className="min-w-0 flex-1 break-words text-sm font-semibold" title={video.title}>{video.title}</span></div>
                <div className="mt-1 pl-4 text-xs text-slate-500">{video.task_id?"任务 "+video.task_id.slice(0,8):"未关联视频"} · {video.total??"—"} 条对话{opened&&!directory.some(v=>videoGroupKey(v.task_id)===key)?" · 当前打开":""}</div>
                <div className="mt-2 flex flex-wrap gap-x-2 gap-y-1 pl-4 text-[11px]"><span className="text-sky-600 dark:text-sky-300">运行标记 {video.running??"—"}</span><span className="text-emerald-600 dark:text-emerald-300">完成 {video.succeeded??"—"}</span><span className="text-rose-600 dark:text-rose-300">异常 {video.issues??"—"}</span></div>
                <div className="mt-1 pl-4 text-[11px] text-slate-500">{time(video.updated_at)}</div>
              </button>
              {opened?<div className="border-t border-slate-200 p-2 dark:border-slate-800">
                <div className="flex items-center justify-between gap-2 pb-2 text-xs text-slate-500"><span>独立对话 / 模型调用</span>{video.task_id?<Link to={"/tasks/"+video.task_id} className="text-sky-600 dark:text-sky-300">视频任务 →</Link>:null}</div>
                <input aria-label="搜索本页对话" value={query} onChange={e=>setQuery(e.target.value)} placeholder="筛选本页模型或会话" className="w-full rounded border border-slate-300 bg-transparent px-2 py-1.5 text-xs dark:border-slate-700"/>
                <div className="my-2 grid grid-cols-2 gap-1">{([["all","本页全部"],["running","运行中"],["succeeded","完成"],["issues","异常"]] as const).map(([key,label])=><button key={key} type="button" aria-pressed={filter===key} onClick={()=>setFilter(key)} className={"rounded px-2 py-1 text-left text-[11px] "+(filter===key?"bg-sky-100 text-sky-800 dark:bg-sky-950 dark:text-sky-200":"text-slate-500")}>{label} · {runs?counts[key]:"—"}</button>)}</div>
                {listError?<div className="p-2 text-xs text-rose-500">对话读取失败：{listError}</div>:null}
                {!runs?<p className="p-3 text-xs text-slate-500">加载对话…</p>:rows.length===0?<p className="p-3 text-xs text-slate-500">本页无匹配对话。</p>:null}
                {rows.map(run=><button key={run.id} type="button" aria-current={selectedId===run.id?"true":undefined} onClick={()=>select(run.id)} className={"mb-1 block w-full rounded-lg border p-2 text-left "+(selectedId===run.id?"border-sky-400 bg-sky-50 dark:border-sky-800 dark:bg-sky-950/50":"border-transparent hover:bg-slate-100 dark:hover:bg-slate-800/60")}>
                  <div className="flex items-center gap-2"><span className={"h-2 w-2 shrink-0 rounded-full "+(run.status==="running"?"animate-pulse bg-sky-500":run.status==="succeeded"?"bg-emerald-500":run.status==="failed"?"bg-rose-500":"bg-slate-400")}/><span className="min-w-0 flex-1 truncate text-xs font-medium">{title(run)}</span><span className={"shrink-0 text-[11px] "+statusStyle(run.status)}>{statusLabels[run.status]||run.status}</span></div>
                  <div className="mt-1 pl-4 truncate text-[11px] text-slate-500">{modelName(run)||labels[run.agent_type]||run.agent_type} · {run.id.slice(0,8)}</div>
                  <div className="mt-1 pl-4 text-[11px] text-slate-500">{time(run.updated_at)}</div>
                </button>)}
                <div className="mt-2 flex items-center justify-between text-[11px] text-slate-500">
                  <button disabled={runOffset===0} onClick={()=>{setRunOffset(n=>Math.max(0,n-runPageSize));setRuns(null);}} className="rounded border px-2 py-1 disabled:opacity-30 dark:border-slate-700">上一页</button>
                  <span>对话第 {Math.floor(runOffset/runPageSize)+1} 页</span>
                  <button disabled={!runs||runs.length<runPageSize||(video.total!==null&&runOffset+runPageSize>=video.total)} onClick={()=>{setRunOffset(n=>n+runPageSize);setRuns(null);}} className="rounded border px-2 py-1 disabled:opacity-30 dark:border-slate-700">下一页</button>
                </div>
              </div>:null}
            </div>;
          })}
        </div>
        <div className="border-t border-slate-200 p-3 text-[11px] text-slate-500 dark:border-slate-800">最近同步：{time(updated)} · 视频目录与对话分别分页</div>
      </section>
      <section aria-label="会话详情" className="min-w-0 rounded-xl border border-slate-200 bg-slate-50 dark:border-slate-800 dark:bg-slate-950/50">
        {current?<><div className="border-b border-slate-200 p-4 dark:border-slate-800">
          <div className="flex flex-wrap items-start justify-between gap-3"><div className="min-w-0"><div className="mb-1 text-xs text-slate-500">{selectedVideo&&videoGroupKey(selectedVideo.task_id)===videoGroupKey(current.task_id)?selectedVideo.title:current.task_id?"任务 "+current.task_id.slice(0,8):"独立调用"}</div><h2 className="break-words text-lg font-semibold">{title(current)}</h2><div className="mt-1 text-xs text-slate-500">{labels[current.agent_type]||current.agent_type} · {modelName(current)||"模型未记录"}</div></div><span className={"text-sm font-medium "+statusStyle(current.status)}>{statusLabels[current.status]||current.status}</span></div>
          <div className="mt-3 grid gap-2 text-xs text-slate-500 sm:grid-cols-2"><span>开始：{time(current.started_at)}</span><span>结束：{time(current.finished_at)}</span><span className="break-all">会话：{current.id}</span><span>事件：{current.steps?.length??0}</span></div>
          {current.display_status_reason?<div className="mt-2 text-xs text-amber-600 dark:text-amber-300">历史状态已校正：{current.display_status_reason}</div>:null}
          <div className="mt-3 flex flex-wrap gap-2 text-xs">{current.task_id?<Link to={"/tasks/"+current.task_id} className="rounded-lg border border-slate-300 px-3 py-1.5 text-sky-700 dark:border-slate-700 dark:text-sky-300">关联任务 →</Link>:null}{current.parent_agent_run_id?<button type="button" onClick={()=>select(current.parent_agent_run_id!)} className="rounded-lg border border-slate-300 px-3 py-1.5 dark:border-slate-700">父级会话</button>:null}<label className="ml-auto flex items-center gap-2"><input type="checkbox" checked={follow} onChange={e=>setFollow(e.target.checked)}/>跟随实时输出</label></div>
          {childRuns.length?<div className="mt-3 flex flex-wrap gap-1">{childRuns.map(child=><button key={child.id} onClick={()=>select(child.id)} className="rounded bg-slate-200 px-2 py-1 text-xs dark:bg-slate-800">{title(child)} · {child.id.slice(0,6)}</button>)}</div>:null}
        </div>
        <div ref={scrollRef} className="min-h-[340px] max-h-[70vh] overflow-y-auto p-4 lg:p-5"><Activity key={current.id} run={current}/>{current.status==="running"?<div className="mt-4 flex items-center gap-2 text-xs text-sky-600 dark:text-sky-300"><span className="h-2 w-2 animate-pulse rounded-full bg-sky-500"/>运行中 · 等待下一条活动</div>:null}</div></>:<div className="grid min-h-[400px] place-items-center p-8 text-center text-sm text-slate-500">{detailError|| (selectedId?"正在读取指定会话…":"展开一个视频并选择对话")}</div>}
      </section>
    </div>
    <div className="text-xs text-slate-500">此工作区为只读监控，展示服务端已保存的活动与上游实际返回内容；记录可能受后端长度限制，不代表完整模型内部思维。</div>
  </div>;
}
