import type { DashboardAgentRunState } from "../pages/dashboardPage.helpers";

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
