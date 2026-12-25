# V1 dubbing job control — implemented admission/receipt handler

原 `task_manual.rs::control_dubbing/ControlQuery/read_task`、`scheduler::pause/cancel/stop_remote_render/event/workflow`、原 DB projection `vr2_workflows/vr2_jobs/vr2_render_executions`、匹配 subtitle_jobs mirror、原 frontend tasks.ts control?action= 与 contract_media_v3.py 已对照。此 route 仅 DB 状态变更，不直接 kill/调用 YouDub、Echo、render/发布 Worker；被动 Worker 后续自行观察状态和 fence。原 handler 任务可见性（Rust 或 native historical owner），action= pause/cancel，指定 task/job 必须 native dubbing、running workflow/current stage=dubbing、job pending/running/awaiting。然后 scheduler peek 实际 workflow owner Task lock，native-batch awaiting/unknown parent fence，再 workflow lock/recheck running/paused（原 handler initial state 与 transaction recheck 不同；不引入 task-wide stop 规则）。原 task-wide stop/resume 不是该 control 行为。

C `vr_dubbing_job_control` 复用已有原生 libpq transaction wrapper/Task lock/remote awaiting job lock/remote pause query/subtitle mirror。Normal pause：相符 native remote execution id-ticket/job/flow/task/owner fence 后 state paused，保留仍活 lease、清过期 lease，保留 fence/receipt，matching running subtitle_jobs→queued、lease clear，不修改 job row/task status/stopped_status，flow paused+event。Normal cancel：相同 remote fence 后 canceled + finished timestamp（原仍保留 live lease/fence），匹配 queued/running subtitle_jobs→failed，所有 pending/running/awaiting native jobs canceled/清 token/lease，保留 attempts/error history，非 published Task canceled/stopped_status=NULL，flow canceled+event。外部 ticket/owner 不符的 remote execution 不动；只有事务成功才返回原 DTO。Protected route Path 两 UUID（id/job_id），query action 缺/重复、只 accept pause/cancel，body 无提取。没有改 schema/config 或调用外部 service。

**原有 partial 阶段的历史记录（B80 已补齐）**：running/awaiting sibling Publish 需要 `bilibili_publish_v1::mark_uncertain`、receipt/batch aggregation/outbox/auto parent 同事务处理。C 在原 Task/Workflow/Publish row 锁顺序中发现该情况便明确 409，整笔 transaction rollback，无 Job/Workflow/Task/receipt/event/remote execution 修改；不假称原 unknown reconcile 完成、不重试或投递通知。原 native-batch parent 409 完整保留。普通 pause 即便有无 batch 的 risky publish sibling，按原 workflow pause、不改 publish receipt/job。该阶段路由曾标记 **partial/inventory_only**；以下 B80 验收取代这一历史状态。 旧 `dubbing_job_control_differential.py` 的 executable main 已明确退役（非零退出并指向 B80）；其原 seed/snapshot/check_transition helpers 仍保持源码一致、由 B80 安全夹具使用。

原有 partial 阶段实际随机 PG18 original Rust API/C API `dubbing_job_control_differential.py` terminal exit0：pause/cancel、pending/running/awaiting、真实 DB native remote live lease/token vs mismatched ticket（过期 lease）保持、matching subtitle mirror running/queued、published/foreign Task 原语义、repeat refusal；workflow/job/status/stage/missing/native-batch fencing、原 plain risky pause、C-only risky cancel 完整状态不变、缺/重复 query action、malformed tuple UUID、wrong action/auth；四个实际 Rust/C concurrent cancel 仅一次 event、最终 event trigger error 两边完整 transaction rollback。合成 DB remote execution rows only，无实际模型/remote/Worker/media/publish、零 job.claimed/assets，随机 PG 清理。Debug -j1、217 route audit、git diff check 通过。

## B80 — risky cancellation completed

Source comparison: `rust/src/task_manual.rs::control_dubbing`,
`legacy_contracts.rs::read_task`, `scheduler.rs::pause/cancel/stop_remote_render/workflow/event`,
`bilibili_publish_v1.rs::mark_uncertain`, `bilibili_batch_reconcile_v1.rs::reconcile/current_batches/settle_auto_parent`,
and `publish_batch_events.rs::enqueue`. Original Rust source is unchanged.

The previously held running/awaiting sibling Publish branch now locks the
actual selected row, marks it unknown, clears native lease token/deadline and
records the cancellation error. It quarantines only the matching submitting
Bilibili receipt identified by the original direct/automatic configuration
UUID, preserves previous response/result envelopes and ownership predicates,
and matches no-receipt/no-match/no-batch task failure semantics. It does not
perform the ordinary remote/subtitle/task cancellation branch. The workflow
becomes unknown with the linked `workflow.cancel_publish_unknown` event,
but the original HTTP control response remains `status=canceled`.

The dedicated production transaction helper `publish_cancel_reconcile.c`
evaluates original target keys, latest receipt/outcomes fallback, per-target
currentness across all history, aggregate task state, and exact automatic
parent settlement. It uses dynamic actual rows, not the bounded B66
test-only aggregate/parent fixtures. The original per-batch 1–64 target
validation remains. Terminal batch notification and eligible delayed
cleanup are admitted as exact `native_pending` outbox rows with the
original key deduplication; cleanup due uses the maximum current finished
timestamp plus 24h (current clock if absent). This is **database admission
only**, never delivery, cleanup execution, publishing, or Worker dispatch.
Ordinary pause/cancel, original native-batch refusal, query/path/auth and
lock/rollback ordering are retained; the final WorkflowInfo read follows
commit as in Rust.

### Actual isolated acceptance

Base `bdb106c93c770d479385cdef8261ff5a87958eab`. Full private Debug -j1 build
`wc_job_nj8lmBcoOXK74eI0` terminal 0, 217-route audit and Python AST pass.
Tested binaries SHA256:
- C `ee6f1eeaee710b2dd1d9c06302a66c8b5d3724986c6943e2c250fee320a7ab4f`
- Rust HTTP reference `9a1e6b1b4d35d5d0f35c94174af7edcf3ba76d4108bbfcf89aea953a73e4a38d`

`tests/dubbing_control_uncertain_differential.py` actual job
`wc_job_1hIOjVNQHNFp-EmZ` terminal 0:
- 62 exact full HTTP/physical ledger pairs: 12 normal pause/cancel,
  12 refusal, risky pause, 35 risky cases and two trigger rollback cases.
  Compare original receipt/operation/batch/outbox, workflow/job/task/event,
  remote execution, subtitle mirror, assets/refs/workdirs. Explicit no
  write on refusal and exact replay after transition. Includes absent,
  wrong/cross-task/platform/state receipt, direct UUID precedence,
  invalid configuration UUID, response object/scalar/SQL NULL and inbox
  ownership, no-batch task failure, active/failed/partial/success aggregate,
  dynamic account key and 65 historical batches, currentness, malformed
  target/history/parent, parent settlement and duplicate outbox keys.
- Two mixed four-way concurrent controls, ordinary and risky, each one
  successful transition; auth, missing/duplicate/invalid action and malformed
  path comparisons. Both event and outbox trigger failures roll back all
  affected physical rows.
- Two separately classified malformed-database Chrono safety holds, not
  exact wire pairs: invalid Task timestamp disconnects original Rust before
  writes; invalid WorkflowInfo timestamp disconnects after commit. C returns
  generic HTTP 500 in both, matches the pre-read unchanged / postcommit
  retained ledger state, and both health checks pass. Other corrupt
  timestamp variants were not exhaustively tested.
- Private cached PG18 fixture: exact container ID/name/label, network none,
  no published ports and single owned RW Unix-socket bind. Both API
  processes traced exact exec/connect (no Worker/model/provider/network
  dispatch), distinct parent/PID1 netns with loopback only/no external
  routes. Root and RAM resource supervisor passed, owned teardown/trace,
  source/borrowed test helper/binary hash fences, checked container
  absence and root identity, then independent postrun absence confirmed.
  No actual media, account, publication, delivery, production DB or
  deployment. No schema/config modifications.

The sole control endpoint is now `implemented/inventory_only` for its
HTTP admission/receipt scope. The separate Worker/dispatch execution paths,
raw ingress qualification and full `contract_verified` status remain
unqualified; no production cutover is claimed.
