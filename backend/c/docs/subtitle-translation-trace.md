# 字幕翻译思考流验收（sweep-subtitle #45）

字幕翻译 worker 在启用 thinking 时为每次提供商聊天请求建立独立 run（含重试）。只记录成功 HTTP 响应中 `text/event-stream` 的显式推理增量；普通翻译不会记录提示词、最终字幕或错误响应正文。翻译结果和 AI usage 仍由原有路径处理。

## Rust 契约

- `rust/src/media/translation_trace.rs`：首个非空可见增量立即落库。后续收到可见增量时检查距上次刷写是否满 1 秒，或待写内容是否达到 4096 UTF-8 字节；这不是空闲定时器，也不在阈值位置拆分单个增量。结束时补刷。`[DONE]` 之后不再采集。
- 每个 run 最多持久化 16000 个 Unicode 标量，且不截断单个 UTF-8 字符。终态统计分别记录看到和已保存的标量数，超过上限时标记 `truncated`。
- 每次事务先锁定 `pipeline_runs`，再锁定 `operation_inbox` 并检查未过期的租约；刷写和终态也要求 run 仍归当前租约。`translation_agent_events` 存正文；对应的 `workflow_events` 只存 run id 和状态，二者原子提交。`translation_agent_runs.checkpoint` 存 `native_job_id`、`native_lease` 和 `operation`，与字幕文件检查点无关。接替租约会中断前任 run，不影响同租约兄弟 run。追踪写失败不更改翻译结果。

## 复跑

```sh
sh backend/c/tools/build-backend.sh /tmp/videoroll-trace-build
cmake --build /tmp/videoroll-trace-build --target vr_subtitle_translation_trace_test
sh backend/c/tests/subtitle_translation_trace_pg18.sh /tmp/videoroll-trace-build/vr_subtitle_translation_trace_test
```

该测试启动独立的 `pgvector/pgvector:pg18`，加载 Rust 的 agent history 表迁移。回环 HTTP fixture 经 C 字幕 worker 的真实 SSE 解码路径验证：跨 HTTP chunk 的 UTF-8、响应结束前可查到的分批事件、空闲时不补刷、4092/4096 字节边界、16000 标量上限、`[DONE]` 后不采集和最终回复不泄露。还验证替换租约、结束补刷，以及某个事件写入失败时两表原子回滚。
