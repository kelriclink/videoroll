import { describe, expect, it } from "vitest";
import {
  buildAgentMonitorGroups,
  thinkingText,
  agentOutputText,
  buildAgentTimeline, filterAgentRuns, mergeAgentRuns, videoGroupKey, videoRunsPath,
  type AgentMonitorRun,
} from "./AgentMonitorPanel.helpers";

function run(overrides: Partial<AgentMonitorRun> = {}): AgentMonitorRun {
  return {
    id: "root",
    agent_type: "subtitle_translation_session",
    status: "running",
    subtitle_job_id: "job",
    subtitle_job_status: "running",
    parent_agent_run_id: null,
    started_at: "2026-10-30T00:00:00Z",
    created_at: "2026-10-30T00:00:00Z",
    updated_at: "2026-10-30T00:00:00Z",
    steps: [],
    result: {},
    ...overrides,
  };
}

describe("AgentMonitorPanel grouping", () => {
  it("shows every running root instead of limiting the monitor to three", () => {
    const rows = Array.from({ length: 6 }, (_, index) =>
      run({ id: "root-" + index, updated_at: "2026-10-30T00:00:0" + index + "Z" })
    );
    expect(buildAgentMonitorGroups(rows).running).toHaveLength(6);
  });

  it("preserves orphan activity and separates errors from completed work", () => {
    const groups=buildAgentMonitorGroups([
      run({id:"orphan",parent_agent_run_id:"outside-page",status:"running"}),
      run({id:"failed",status:"failed"}),
      run({id:"done",status:"succeeded"}),
    ]);
    expect(groups.running.map(r=>r.id)).toEqual(["orphan"]);
    expect(groups.failed.map(r=>r.id)).toEqual(["failed"]);
    expect(groups.completed.map(r=>r.id)).toEqual(["done"]);
  });
  it("keeps a root visible while a descendant is still running", () => {
    const root = run({ status: "succeeded" });
    const child = run({
      id: "child",
      agent_type: "subtitle_translation_batch",
      parent_agent_run_id: root.id,
      status: "running",
    });
    expect(buildAgentMonitorGroups([root, child]).running.map((item) => item.id)).toEqual(["root"]);
  });
});


describe("Agent workspace", () => {
  it("scopes paginated dialog requests to the selected video, including unassigned history",()=>{
    const a=new URL(videoRunsPath(videoGroupKey("video-A"),50,50),"http://localhost");
    expect(a.searchParams.get("task_id")).toBe("video-A");
    expect(a.searchParams.get("offset")).toBe("50");
    expect(a.searchParams.get("summary")).toBe("true");
    const b=new URL(videoRunsPath(videoGroupKey(null),0,50),"http://localhost");
    expect(b.searchParams.get("unassigned")).toBe("true");
    expect(b.searchParams.has("task_id")).toBe(false);
  });
  it("deduplicates overlapping recent and active windows, preferring the freshest record",()=>{
    const old=run({status:"running"});
    const fresh=run({status:"succeeded",updated_at:"2026-10-30T00:00:10Z"});
    expect(mergeAgentRuns([fresh],[old])).toEqual([fresh]);
    const rows=mergeAgentRuns([fresh],[run({id:"active"})]);
    expect(filterAgentRuns(rows,"","all").map(row=>row.id)).toEqual(["active","root"]);
    expect(filterAgentRuns(rows,"active","running").map(row=>row.id)).toEqual(["active"]);
    expect(filterAgentRuns(rows,"","issues")).toEqual([]);
  });
  it("does not count an orphaned historical child with a terminal subtitle job as live",()=>{
    const stale=run({id:"stale",parent_agent_run_id:"outside",subtitle_job_status:"succeeded"});
    expect(mergeAgentRuns([],[stale])[0]).toMatchObject({status:"interrupted",display_status_reason:"subtitle_job:succeeded"});
    expect(mergeAgentRuns([],[run({id:"live",subtitle_job_status:"running"})])[0].status).toBe("running");
  });
  it("preserves activity order, coalescing adjacent stream chunks only",()=>{
    const timeline=buildAgentTimeline(run({steps:[
      {action:"agent_output.delta",output:{output_delta:"A"}},
      {action:"agent_output.delta",output:{output_delta:"B"}},
      {action:"search_knowledge",status:"succeeded",output:{hits:1}},
      {action:"translation_thinking.delta",output:{thinking_delta:"R"}},
      {action:"agent_output.delta",output:{output_delta:"C"}},
    ]}));
    expect(timeline.map(item=>item.kind)).toEqual(["output","event","reasoning","output"]);
    expect(timeline[0]).toMatchObject({content:"AB",chunks:2});
    expect(timeline[3]).toMatchObject({content:"C",chunks:1});
    expect(buildAgentTimeline(run({steps:[{action:"agent_output.delta",output:{thinking_delta:"not output"}}]}))).toEqual([]);
  });
  it("bounds accumulated streamed text while preserving later event records",()=>{
    const timeline=buildAgentTimeline(run({steps:[{action:"agent_output.delta",output:{output_delta:"x".repeat(50000)}},{action:"finish"}]}));
    expect(timeline[0]).toMatchObject({content:"x".repeat(32000)});
    expect(timeline[1]).toMatchObject({kind:"event"});
  });
});

describe("agent visible output", () => {
  it("accumulates only visible output, never reasoning", () => {
    const trace=run({steps:[
      {action:"agent_output.delta",output:{output_delta:"hello "}},
      {action:"translation_thinking.delta",output:{thinking_delta:"ignored"}},
      {action:"agent_output.delta",output:{output_delta:"<world>"}},
    ]});
    expect(agentOutputText(trace)).toBe("hello <world>");
  });
});
describe("provider thinking trace", () => {
  it("renders only explicit reasoning deltas, in order, as bounded plain text", () => {
    const trace = run({ agent_type: "subtitle_translation_thinking", steps: [
      { action: "translation_thinking.delta", output: { thinking_delta: "分析" } },
      { action: "translation_thinking.finished", output: { thinking_delta: "ignore" } },
      { action: "translation_thinking.delta", output: { thinking_delta: "<tag>结果" } },
    ] });
    expect(thinkingText(trace)).toBe("分析<tag>结果");
    expect(thinkingText({ ...trace, agent_type: "rag_master" })).toBe("");
    expect(thinkingText({ ...trace, steps: [{ action: "translation_thinking.delta", output: { thinking_delta: "x".repeat(40_000) } }] }).length).toBe(32_000);
  });
});
