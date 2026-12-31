import { renderToStaticMarkup } from "react-dom/server";
import { expect, it } from "vitest";
import { TaskSchedulingPanel } from "./TaskSchedulingPanel";

const pending = { current_stage: "publish", state: "pending", consumer: "auto_publish", available_consumers: 0,
  wait_seconds: 744, blocking_reason: "历史任务，自动发布策略待确认。" };

it("shows the failed admission condition, not just the pending state", () => {
  const html = renderToStaticMarkup(<TaskSchedulingPanel scheduling={pending} />);
  for (const text of ["当前阶段：发布", "处理状态：等待调度", "已等待：12 分钟", "可用消费者：0",
    "阻塞原因：历史任务，自动发布策略待确认。", "publish-worker（自动发布）"]) expect(html).toContain(text);
});

it("does not infer zero consumers for an unmonitored skip worker", () => {
  const html = renderToStaticMarkup(<TaskSchedulingPanel scheduling={{ ...pending, current_stage: "dubbing",
    consumer: "dubbing_skip", wait_seconds: 8, available_consumers: null, blocking_reason: null }} />);
  expect(html).toContain("跳过配音");
  expect(html).toContain("可用消费者：未监测");
  expect(html).toContain("已等待：8 秒");
  expect(html).not.toContain("阻塞原因");
  expect(renderToStaticMarkup(<TaskSchedulingPanel />)).toBe("");
});

it("flags unusually long waits without claiming a known cause", () => {
  const html = renderToStaticMarkup(<TaskSchedulingPanel scheduling={{ ...pending, available_consumers: 1, blocking_reason: null }} />);
  expect(html).toContain("尚未确认阻塞原因");
  expect(html).toContain("可用消费者：1");
  expect(html).toContain("按本机角色进程统计");
});
