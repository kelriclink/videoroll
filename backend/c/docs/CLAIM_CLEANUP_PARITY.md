# Claim 与终态清理：按锁的保护对象核对

基线 `126c0b67`。不能用调度器的全局阶段名额代替远程执行器的设备名额，也不能用清理租约的超时代替计划表锁。以下结果只覆盖列出的路径。

| 层 / 保护对象 | Rust | C | 判定 |
|---|---|---|---|
| 阶段准入 / `vr2_jobs` | `rust/src/scheduler.rs`：`pg_try_advisory_xact_lock`，失败回滚、下轮重试；`FOR UPDATE OF j SKIP LOCKED`；`media/hardware_admission.rs::render_capacity` | `src/services/render_dispatch.c::claim`：同 key 的 try、空轮返回 idle、同样跳过锁行；`vr_render_slot_limit` | 渲染均读 `VIDEOROLL_V2_RENDER_SLOTS`（默认 1，范围 1–6）。字幕对应 `native_subtitle_lease.c` 的 `VIDEOROLL_V2_SUBTITLE_SLOTS`，不是 worker 上限；本次实测渲染。 |
| 远程领取 / `vr2_render_executions` | `remote_render/routes.rs` → `Scheduler::queue_paused_tx` 阻塞 advisory；worker `FOR UPDATE`，比较有效租约数与 `max_concurrency`，执行行 `SKIP LOCKED` | `src/services/worker_claim.c::vr_worker_claim` 对应同序列 | 两端均阻塞于 `hashtext('videoroll:v2:job-claim')`，不是一端跳过、一端阻塞。 |
| 清理计划 / 资产表 | `maintenance_terminal_storage_v1.rs` 五表 `SHARE ROW EXCLUSIVE MODE NOWAIT` | `src/services/terminal_cleanup_plan.c` 同一语句 | 表锁立即失败，SQLSTATE `55P03`；未死锁。 |
| 清理互斥租约 / `app_settings` | `maintenance_terminal_storage_v1.rs::acquire`，`FOR UPDATE`，该函数未设专属锁超时 | `src/services/terminal_cleanup_lock.c::begin/acquire`，`FOR UPDATE`，事务本地 `lock_timeout=250ms`，`statement_timeout=1s` | 互斥一致，长时间行锁竞争的等待策略和错误码不同，见下。 |

## PG18 证据与边界

[竞争测试](../tests/claim_cleanup_contention.py)使用一次性 `pgvector/pgvector:pg18`、随机 loopback 端口和迁移后的库，退出删除容器及卷。锁持有者先回传同步标志；观测阻塞用 `pg_locks`，不是靠固定延时猜测。

1. 已占满唯一阶段名额时，Rust worker 的实际候选 SQL 和 C tick 均未领取。额外持有 advisory 时 C 返回 idle；PG 日志观察到 Rust 至少两次 try 而不执行候选 SQL，释放后恢复轮询。解除占槽后 6 单全部派发，未多扣尝试。
2. 两个 API 连接同库，两个 worker 上限 1、2。每轮先各发一请求，确认两名 advisory 等待者，再并发追加 6 请求。第一轮另锁最高优先级执行行，验证它被跳过。每轮只发出 3 张不同票据，模拟完成释放名额；第二轮取回跳过的行。共 16 次请求、6 张唯一票据，每单 attempt=1。说明有限竞争消失后可恢复，不是持续高优先级流量下的公平性证明。
3. 直接取两端生产五表 SQL（assets、subtitles、storage_objects、storage_object_refs、render_executions）并断言一致。一事务持表锁，分别运行两条语句，均返回 `55P03` 而非 `40P01` 或 `57014`，释放后成功。这里测生产 SQL，不声称执行完整清理或删除文件。
4. **另一个实验：租约行**。预置未过期的其他 owner，以事务锁住 `orchestrator.storage_resource_cleanup`。先发 Rust cleanup HTTP，确认在等待 transactionid，再启动 C acquire core。C 约 0.30–0.33 秒（含进程和连接）返回 500、held=false；这时 Rust 请求仍未完成。释放持有事务后 Rust 读到有效 owner 返回 409；C 再试同样 409，行未改变。移除夹具 owner 后 C 可正常取得和释放。Rust 的等待长度由外部事务/数据库超时决定，不承诺 250ms 内失败。

**保留理由**：普通有效租约冲突都返回 409。仅当持行锁事务超过 C 等待预算时，C 更早报告数据库错误，可能多一次 500 和稍后重试；不夺取、不更换 owner，也不进入删除阶段。改成无界等待会拖住清理线程，改成 NOWAIT 则连短暂写入也拒绝。保留 250ms 作为独立防护；监控时区分租约数据库错误与正常 409。不能把该行锁称为与 NOWAIT 字节级或时序等价。

## 复跑（仓库根目录）

```sh
sh backend/c/tools/build-backend.sh
cmake --build backend/c/.deps/cmake-backend --target vr_terminal_cleanup_lock_core_test
export VIDEOROLL_C_TEST_BINARY="$PWD/backend/c/.deps/cmake-backend/videoroll-c"
export VIDEOROLL_RUST_TEST_BINARY=/4t/vr-dubbing-receipt.RiodtEwA/oracle/debug/videoroll-v2
python3 -B backend/c/tests/claim_cleanup_contention.py
python3 -B backend/c/tests/handler_501_differential.py
```

本机有效 Rust oracle SHA-256 `9bb67af1de038697c84d995fe7edb812cf839347ce9c277cd53551b771905da8`，也可重建包含 `6ca6dd28` 的当前 Rust。旧 `/4t/vr-retirement-target/release/videoroll-v2`（`66eba13799126375fd0a24d29f5d9bbd40260ff8748a8e06d1e2330d0f514e25`）缺 try-lock SQL，实际轮询观测超时，不能作为调度器竞争参照。
