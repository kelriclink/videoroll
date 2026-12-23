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

# 普通已登记原片复用与 Subtitle 接续

原 Rust 对照：`ingest.rs::download_youtube` 先检查 source 类型/URL、取最后一条 video_raw、`storage.rs::task_asset_key`/resolve_existing、精确 hash/size（已登记 hash 比较忽略大小写，null 允许）、`source_duration_ms/duration_ms_from_probe`、heartbeat、duration 更新、`AssetRegistry::register` 的 v2 object/ref、保持既有文件与 asset id 及 CREATED/INGESTED → DOWNLOADED，返回 `source:existing_asset` 原 receipt；`executor.rs::worker_loop_inner` 暂停/续租/失败；`scheduler.rs::{transition,settle_locked,insert_job}` 原 task→workflow→job 锁、lease token/expiry、job succeeded 事件、manual/recovery 专用终结与 ordinary `Stage::after()`（Subtitle）分支、operation_key/idempotent insert、5 attempts。阅读 `media/dubbing.rs::{echo_selected,dubbing_enabled}` 与 `task_manual.rs::auto_platform_selection`，Index-Echo 的下载后并发 Dubbing 尚未迁移，本入口明确在 claim 前排除此 backend；YouDub 的并发 Dubbing 是 Subtitle 结算分支，不在本单元。原 `operation_inbox`/`pipeline_runs` 兼容视图以及前端任务、下载进度和 workflow job 查询没有 schema/DTO 修改。

C `download_reuse.c::vr_download_ordinary_reuse` 提供明确 task/workflow 的 `download-ordinary-reuse TASK_ID WORKFLOW_ID` 命令，仅完成已登记、非空、规范 task-owned raw 路径；不扫描其他队列，不传输媒体，不启动 Subtitle。安全 descriptor 全程校验，使用前批普通 lease、分块 SHA guard、worker ffprobe supervisor，事务重新锁 task/workflow/job/原 asset 并核验 token/expiry/generation/source、文件 inode/ctime、queue pause，注册 object/ref、更新 duration 与 task、写原 receipt/event、插入原业务键 Subtitle pending、更新 cursor。Rust 原版先写 duration 后 GC register；C 安全强化为同事务回滚，GC 拒绝不会留下 duration 更新。归属/路径校验比 Rust 的广义 task_asset_key 更窄，仅 canonical raw / v2/raw。无已登记文件、异常 namespace、无效 source URL 或 Index-Echo 不领取，待一般 Worker 完成；非明确 conflict 的未映射一般 I/O 错误尚不能宣称与 Rust 等价。选定已登记原片的 ffprobe 常规媒体失败现按原 Rust 错误分类进行正常尝试失败结算（不是基础设施退款），包括无法解析媒体、invalid JSON、缺少有效视频流/时长、超范围时长及超时；原手动/恢复 probe 错误文本不变。并未迁移新下载、缺失已有资产的再下载、普通全量 Worker loop、所有错误映射、Echo 并行 Dubbing 接续或完整 HTTP 差分；route counts 不变。

实际隔离随机 PG18 + 真实 matching Rust trial-worker：用 1s ffmpeg 本地视频验证 local、YouTube、旧 raw/ 路径三组，阻塞后续 Subtitle 领取以精确比较任务状态、workflow cursor、receipt JSON、lease 清除、finished、duration、storage object/reference、job.succeeded event、Subtitle operation_key/generation/attempts/max_attempts/payload；三组完全相等（归一化 UUID），重放不再产生 receipt。错 checksum 和 deleting GC 对比失败状态/错误/event/无 Subtitle（GC duration 事务差异已注明）；真实阻塞 ffprobe 过程中全局暂停返还 attempts、lease token 被替换时不写原片或新阶段；初始暂停、无文件和 Echo 不领取。独立 code review 后加入真实有效 checksum 的损坏 MP4 与纯音频 M4A 各两种 attempt budget：Rust/C 完全相同的失败或 pending retry（30s）、lease cleared、无 duration、无 Subtitle；每次比较后清理测试熔断样本。测试 `backend/c/tests/download_ordinary_reuse_differential.py` 完整通过，临时容器清理。

# 普通新 YouTube 原片获取与下一阶段

原 Rust 逐项对照 `ingest.rs::download_youtube` 完整 registered / missing_source / fresh 下载分支，`find_finished_video` 根目录候选及 `download_runtime.rs::run` 各 backend fallback/进度/lease，`youtube_meta.rs::{recover_downloaded_info,persist_downloaded_info,prepare_downloaded_cover,persist_downloaded_cover}` 真实副作用/可选失败，`storage.rs::register` 及 GC 拒绝，原 scheduler 的非 manual/non-recovery/non-Echo Subtitle 接续与 worker failure/pause。原前端任务详情下载进度仍以99 storing、成功 receipt 100为界。

C `download-ordinary-run TASK_ID WORKFLOW_ID` 复用普通 existing-asset 入口与同 lease/同一最终 transaction。新增分支只在尚无任何 video_raw asset、合法 YouTube URL、非 Echo 的普通工作流领取后，先确认 task/source/flow/lease/无 raw 仍成立。尝试规范 lowercase root source 文件、复用已完成 backend 目录、原 supervised downloader fallback（不会覆盖旧历史资产）；单次 claim 贯穿真实 SHA、ffprobe、原99 progress、optional info / cover 准备、原子 raw+metadata+cover+receipt / Subtitle admission，已取消或失去租约无成功 receipt。新 raw asset 在最后事务锁定后重新验无历史条目；若其他 actor 已登记，拒绝提交而保留 checkpoint，供后续准确复核。新 transfer receipt 不含 existing_asset 标记；CREATED/INGESTED → DOWNLOADED 同时清除旧 error。失败使用已验证 downloader/metadata typed 错误语义及独立 chosen-probe 错误映射。普通缺失历史原片（即 asset row 存在但路径丢失）仍不领取，不代替历史 checksum+hard-link恢复；Index-Echo、无效 URL/namespace、非规范大小写 candidate、全部 I/O/基础设施 error 差分、任意全局 Worker loop 和 HTTP route 完整契约仍待补齐。C 原子事务比 Rust 分段 register/asset/settle 更保守（失败时不发布部分 durable receipt）；实际下载仅由明确 scoped CLI 启动，不改生产服务配置。

隔离真实 Rust/C 使用本地随机 PG18、offline fake yt-dlp、1s MP4、只处理固定 i.ytimg.com fixture 请求且不转发的本地 HTTP proxy/FFmpeg：sidecar 并真实封面、backend fallback、可选 metadata failure、root/backend checkpoint、wrong metadata identity、普通 extractor failure、已 fenced deleting raw GC（保持 deleting 且无 raw/meta/cover/Subtitle durable receipt），实际 DB task/flow/job/Subtitle/99进度/raw+metadata+cover assets、digest/refs、receipt/event 都同值（仅归一化生成 UUID/cover filename nonce）。C 阻塞 downloader pause 返还 attempt、失权不得写 raw/meta/cover/Subtitle、新 raw asset race 拒绝提交、历史缺片不取新文件均通过。测试 `backend/c/tests/download_ordinary_run_differential.py`，原普通 reuse（含媒体错误重试）、普通 claim 差分、断言单测、Debug CMake、217 route audit 和 git diff check 重跑全部通过。
