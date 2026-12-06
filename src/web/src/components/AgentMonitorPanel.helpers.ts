import type { DashboardAgentRunState } from "../pages/dashboardPage.helpers";

export type AgentVideoGroup = {
  task_id: string | null;
  title: string;
  source_url: string | null;
  total: number | null;
  running: number | null;
  succeeded: number | null;
  issues: number | null;
  updated_at: string;
};
export type AgentVideoPage = {total:number;videos:AgentVideoGroup[]};

export function videoGroupKey(taskId?:string|null):string {
  return taskId || "unassigned";
}
export function videoRunsPath(groupKey:string,offset:number,limit:number):string {
  const params=new URLSearchParams({limit:String(limit),offset:String(offset),summary:"true"});
  if(groupKey==="unassigned")params.set("unassigned","true");
  else params.set("task_id",groupKey);
  return "/subtitle/agents/runs?"+params;
}

export type AgentMonitorRun = DashboardAgentRunState & {
  task_id?: string | null;
  term?: string;
  query?: string;
  updated_at: string;
  steps?: Array<Record<string, unknown>>;
  result?: Record<string, unknown>;
  error?: string;
};

function runningInTree(
  run: AgentMonitorRun,
  childrenByParent: Map<string, AgentMonitorRun[]>,
  visited = new Set<string>(),
): boolean {
  if (visited.has(run.id)) return false;
  if (String(run.status || "").toLowerCase() === "running") return true;
  const nextVisited = new Set(visited);
  nextVisited.add(run.id);
  return (childrenByParent.get(run.id) ?? []).some((child) =>
    runningInTree(child, childrenByParent, nextVisited)
  );
}

export function buildAgentMonitorGroups(runs: AgentMonitorRun[]) {
  const childrenByParent = new Map<string, AgentMonitorRun[]>();
  for (const run of runs) {
    if (!run.parent_agent_run_id) continue;
    const children = childrenByParent.get(run.parent_agent_run_id) ?? [];
    children.push(run);
    childrenByParent.set(run.parent_agent_run_id, children);
  }
  for (const children of childrenByParent.values()) {
    children.sort((a, b) => Date.parse(a.started_at) - Date.parse(b.started_at));
  }

  const knownIds=new Set(runs.map(run=>run.id));
  const roots = runs
    .filter((run) => !run.parent_agent_run_id || !knownIds.has(run.parent_agent_run_id))
    .sort((a, b) => Date.parse(b.updated_at) - Date.parse(a.updated_at));
  const running = roots.filter((run) => runningInTree(run, childrenByParent));
  const runningIds = new Set(running.map((run) => run.id));
  const finished=roots.filter(run=>!runningIds.has(run.id));
  const recent = finished.slice(0, 6);
  const failed=finished.filter(run=>["failed","error","interrupted","canceled"].includes(String(run.status).toLowerCase())).slice(0,6);
  const completed=finished.filter(run=>!["failed","error","interrupted","canceled"].includes(String(run.status).toLowerCase())).slice(0,6);
  return { childrenByParent, running, recent, failed, completed };
}


// Merge the recent and active windows without duplicating concurrent records.
export function mergeAgentRuns(recent:AgentMonitorRun[],active:AgentMonitorRun[]):AgentMonitorRun[] {
  const map=new Map<string,AgentMonitorRun>();
  for(const run of [...recent,...active]){
    const existing=map.get(run.id);
    if(!existing||Date.parse(run.updated_at)>=Date.parse(existing.updated_at))map.set(run.id,run);
  }
  // An orphaned historical child may not have its parent in either bounded
  // window. A terminal associated subtitle job is still authoritative.
  return [...map.values()].map(run=>{
    const jobStatus=String(run.subtitle_job_status??"").toLowerCase();
    if(run.status==="running"&&(run.finished_at||(run.subtitle_job_id&&["succeeded","failed","canceled","cancelled","paused","interrupted"].includes(jobStatus)))){
      return {...run,status:"interrupted",display_status_reason:run.finished_at?"finished_at":"subtitle_job:"+jobStatus};
    }
    return run;
  });
}

export function filterAgentRuns(runs:AgentMonitorRun[],query:string,filter:string):AgentMonitorRun[] {
  const needle=query.trim().toLowerCase();
  return runs.filter(run=>{
    const status=String(run.status).toLowerCase();
    if(filter==="issues"&&!["failed","error","interrupted","canceled","skipped","partial"].includes(status))return false;
    if(filter!=="all"&&filter!=="issues"&&status!==filter)return false;
    const models=(run.steps??[]).map(step=>typeof step.model==="string"?step.model:"");
    return !needle||[run.id,run.task_id,run.term,run.query,run.agent_type,...models].some(value=>String(value??"").toLowerCase().includes(needle));
  }).sort((a,b)=>Number(b.status==="running")-Number(a.status==="running")||Date.parse(b.updated_at)-Date.parse(a.updated_at)||a.id.localeCompare(b.id));
}

type TimelineItem =
  | {kind:"event";key:string;step:Record<string,unknown>}
  | {kind:"output"|"reasoning";key:string;content:string;chunks:number};

// Preserve tool/model event order, coalesce only adjacent deltas of the same
// kind. Never synthesize reasoning or infer it from regular response content.
export function buildAgentTimeline(run:AgentMonitorRun):TimelineItem[] {
  const rows:TimelineItem[]=[];
  let remaining=32000;
  for(const [index,step] of (run.steps??[]).entries()){
    const action=step.action;
    const kind=action==="agent_output.delta"?"output":action==="translation_thinking.delta"?"reasoning":null;
    if(!kind){rows.push({kind:"event",key:"event-"+index,step});continue;}
    const output=step.output;
    if(typeof output!=="object"||output===null)continue;
    const value=(output as Record<string,unknown>)[kind==="output"?"output_delta":"thinking_delta"];
    if(typeof value!=="string"||!value||remaining<=0)continue;
    const content=value.slice(0,remaining);remaining-=content.length;
    const previous=rows[rows.length-1];
    if(previous?.kind===kind){previous.content+=content;previous.chunks++;}
    else rows.push({kind,key:"stream-"+index,content,chunks:1});
  }
  return rows;
}

// Provider reasoning is data, not markup. Bound client-side accumulation
// even if an older backend returns unusually large trace records.
export function agentOutputText(run: AgentMonitorRun): string {
  let value = "";
  for (const step of run.steps ?? []) {
    if (step.action !== "agent_output.delta" || typeof step.output !== "object" || step.output === null) continue;
    const delta = (step.output as Record<string,unknown>).output_delta;
    if (typeof delta === "string") value += delta.slice(0,32_000-value.length);
    if (value.length >= 32_000) break;
  }
  return value;
}
export function thinkingText(run: AgentMonitorRun): string {
  if (run.agent_type !== "subtitle_translation_thinking") return "";
  let value = "";
  for (const step of run.steps ?? []) {
    if (step.action !== "translation_thinking.delta") continue;
    const output = step.output;
    if (typeof output !== "object" || output === null) continue;
    const delta = (output as Record<string, unknown>).thinking_delta;
    if (typeof delta === "string") value += delta.slice(0, 32_000 - value.length);
    if (value.length >= 32_000) break;
  }
  return value;
}
