# 普通下载 Worker：限定作用域领取

## 对照范围

- Rust `main.rs` 的 trial-worker 入口、`executor.rs::{trial_worker,worker_loop_inner,manual_download,auto_worker}`：普通 Worker 领取后执行阶段，再由 scheduler 成功、失败、暂停或基础设施延期结算。trial-worker 禁止发布/配音真实副作用。C 此批只迁移可供下一批普通 Worker 使用的领取原语，不新增会领取而不结算的生产命令。
- Rust `scheduler.rs::{claim_scoped,heartbeat}`：使用原 advisory try-lock、全局暂停、当前 generation/stage、运行中的 workflow 与 Rust 所有者、取消、attempt 限额、延迟入队、过期租约恢复、并发数与遗留 processing 操作计数。下载排序依据任务 priority、可用时间加估计字节数惩罚（最多 5 分钟）、创建时间与 ID；领取原子写 running/lease/token/attempt/timestamps 与 job.claimed 审计。
- Rust `subtitle_queue_v1.rs::read_concurrency`：默认 2，clamp 1–16，接受整数/整数文本；C 已实现同一设置，复用。
- Rust `ingest.rs::download_youtube` 对 local 与 YouTube source 分别重用或下载，验证 source_recovery proof，独立恢复目录与普通目录不同；普通任务不应经过手动或 source-recovery 的 C 特有收尾。Rust `scheduler.rs` download 完成分支对 manual_download_only 工作流提前 succeeded 普通工作流继续下一阶段。
- Rust `rust/migrations/20261121000001_v2_control_plane.sql`、`20261123000022_unify_pipeline_runs.sql`、`20261123000023_unify_operation_inbox.sql`：workflow/job 表已对应 pipeline_runs/operation_inbox 兼容视图；不新增数据库 schema。
- Rust `rust/tests/queue_claim_limits.rs` 原真实 PG 原语并发、熔断、暂停、预算和过期租约；C `download_progress.c` 已有手动/恢复原语及 worker failure/defer，`tests/download_lease.py` 已覆盖手动领取与心跳。前端 `src/web/src/api/tasks.ts` 的下载 progress DTO 不因领取原语新增而改变。

## C 实现与边界

`vr_download_claim_ordinary` 复用已有事务和安全围栏，只领取明确 task/workflow 的普通 download generation。明确排除真 manual_download_only 和包含 source_recovery 的工作流；对于其余业务校验由未来普通 Worker 的原 ingest 路径执行（不能提前吞掉原应产生的错误）。普通领取按 Rust priority/size penalty/created_at/id 排序，不改手动/恢复排序。与 Rust 全阶段全局 claim 不同，本原语限定 download 和指定 workflow；不触发其他阶段、Echo 或 GPU 外部状态。
测试入口限定在 `vr_download_progress_test claim-ordinary`，隔离 DB；没有新增生产命令、HTTP API、配置、schema、部署和路由计数变化。普通下载执行、媒体/元数据/封面登记、next-stage/receipt 原始成功结算和完整通用 Worker loop 仍待迁移。

## 实际验收

独立随机 port PostgreSQL 18 + 原 bootstrap/all Rust migrations，实际 matching Rust trial-worker 与 C 领取原语比较 3 个真实领取场景：YouTube 缺少 URL、local 无原片、到期 running job 再领取；对领取事件 stage、attempts、previous_state、previous_lease、token/host/boot_id、重复领取与 stale heartbeat 检查一致。C 测试另外验证 manual/recovery 排除、future availability、active lease、generation/current_stage 不一致、canceled task、failed workflow、耗尽 attempts、global pause、两个并发 C poller cap=1、legacy processing quota、原 manual 入口可正常领取且不会抢普通任务。无真实媒体下载或外部请求；fixture 自行清理。Debug CMake 构建、断言单测、217 route audit、`git diff --check` 通过。普通领取尚未连接到生产 worker loop、没有完整端到端 HTTP 契约签核。
