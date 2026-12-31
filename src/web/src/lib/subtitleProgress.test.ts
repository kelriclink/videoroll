import { expect, it } from "vitest";
import { subtitleProgress } from "./subtitleProgress";

const job = { stage: "subtitle", state: "running", subtitle_progress: 75,
  translation_progress: { completed: 14, batches: 26, translated: 680, rows: 1240, parallelism: 6, reused: 8 } };

it("shows measured counts and labels parallelism as a limit, not live requests", () => {
  expect(subtitleProgress(job)).toBe("正在翻译字幕 · 已完成 14/26 批 · 已翻译 680/1240 句 · 并行上限 6 · 断点复用 8 批");
  expect(subtitleProgress({ ...job, translation_progress: null })).toBe("正在翻译字幕");
});

it("does not leak stale translation statistics across retries or stages", () => {
  expect(subtitleProgress({ ...job, state: "pending" })).toBeNull();
  expect(subtitleProgress({ ...job, stage: "render" })).toBeNull();
  expect(subtitleProgress({ ...job, subtitle_progress: 20 })).toBe("正在识别语音");
  expect(subtitleProgress({ ...job, subtitle_progress: 88 })).toContain("正在检查字幕质量");
  expect(subtitleProgress({ ...job, subtitle_progress: 94 })).toBe("正在排版并生成字幕");
  expect(subtitleProgress({ ...job, subtitle_progress: 98 })).toBe("正在登记字幕文件");
});
