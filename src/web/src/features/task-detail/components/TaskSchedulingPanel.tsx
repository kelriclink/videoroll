import type { TaskScheduling } from "../../../lib/types";

const stages: Record<string, string> = {
  download: "下载", subtitle: "字幕", render: "渲染", dubbing: "配音", publish: "发布", cleanup: "清理",
};
const states: Record<string, string> = {
  pending: "等待调度", retry: "等待重试", running: "处理中", expired: "租约已过期", missing: "缺少作业",
  awaiting: "等待外部结果", unknown: "待人工确认", succeeded: "已完成", failed: "失败", canceled: "已取消",
};
const modes: Record<string, string> = {
  dubbing_skip: "dubbing-worker（跳过配音）", youdub: "dubbing-worker（YouDub 推理）",
  publish_skip: "publish-worker（跳过发布）", cleanup: "publish-worker（保留成片）",
  bilibili: "publish-worker（B 站直发）", auto_publish: "publish-worker（自动发布）",
};

export function TaskSchedulingPanel({ scheduling }: { scheduling?: TaskScheduling | null }) {
  if (!scheduling) return null;
  const { current_stage, state, consumer, available_consumers, wait_seconds, blocking_reason } = scheduling;
  const overdue = !blocking_reason && (wait_seconds ?? 0) >= 600;
  return (
    <section aria-label="调度诊断" className={`mt-3 rounded-md border p-3 text-sm ${blocking_reason || overdue
      ? "border-amber-300 bg-amber-50 text-amber-950 dark:border-amber-800 dark:bg-amber-950 dark:text-amber-100"
      : "border-slate-200 dark:border-slate-700"}`}>
      <div className="flex flex-wrap gap-x-5 gap-y-1">
        <span>当前阶段：{stages[current_stage] ?? current_stage}</span>
        <span>处理状态：{states[state] ?? state}</span>
        {wait_seconds != null && <span>已等待：{wait_seconds < 60 ? `${wait_seconds} 秒` : `${Math.floor(wait_seconds / 60)} 分钟`}</span>}
      </div>
      {blocking_reason && <p className="mt-2 font-semibold">阻塞原因：{blocking_reason}</p>}
      {overdue && <p className="mt-2 font-semibold">超过 10 分钟未领取，尚未确认阻塞原因。请检查消费者运行模式和队列积压。</p>}
      {consumer && <div className="mt-2 flex flex-wrap gap-x-5 gap-y-1 text-xs">
        <span>预期消费者：{modes[consumer] ?? consumer}</span>
        <span>可用消费者：{available_consumers ?? "未监测"}</span>
        {available_consumers != null && <span>{consumer === "youdub" ? "按近 15 秒推理心跳统计" : "按本机角色进程统计"}，不代表任务已通过准入</span>}
      </div>}
    </section>
  );
}
