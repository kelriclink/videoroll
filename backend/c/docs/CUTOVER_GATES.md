# Rust → C 切流门禁

**不要用预检通过或 PR 绿灯作为停掉 Rust API / Worker 的依据。** 下列三项都要通过，每项分别留存候选提交、配置指纹（勿含密钥）、检查时间、输出及值班负责人。只切已经验收的角色；未验收的生产者/消费者应继续由现任所有者负责，或明确禁止相关功能。无法确保两套运行时不重叠时，不做混合切流。

## 三项独立放行条件

1. **数据库预检**：用候选二进制、目标配置与目标数据库执行 `videoroll-c standalone-preflight`，要求退出 `0`、JSON `ready: true`。检查迁移版本/校验和、排序规则版本、历史任务/工作流/租约、发布对账、Outbox 投递账本以及启动所需配置。`--startup` 的阻塞口径不同，不能用它代替切流检查。预检只读；保留 Rust/C 同一契约，不把 `native_batch_queue` 等账本分类当作消费能力。
2. **角色消费能力**：独立于数据库预检，逐行对照下表核对候选工件、实际部署命令及各服务单元的有效配置；读取 CI 比较结果，并在隔离环境用将要部署的角色验证输入、状态变化、持久化回执、租约归还、重试和 SIGTERM。本页脚本的 `--capabilities-only` 可在无数据库时校验两个发布 Outbox 事件的声明与开关，但这不是进程存活或其它角色行为的证明。没有可复现证据的角色不通过此门禁。
3. **队列归属移交**：逐队列记录旧/新生产者和消费者、租约 fencing、积压/未来到期任务数量及回滚负责人。暂停该队列的写入和消费、确认没有在途副作用/租约；必要时按 [历史任务归属](TASK_OWNERSHIP_CUTOVER.md#outbox-boundary) 单独移交，不能靠改状态或删除事件清空报告。对拟停 Rust 投递者的数据库，执行下面的 Outbox 只读检查，要求退出 `0`、`ready: true`；另检查 `vr2_jobs`/发布作业/媒体回执等非 Outbox 队列的归属和积压。只在确认旧 owner 已停且新 owner 唯一后启动新消费者、恢复对应入队。恢复写入前后复查一次并观察积压和回执。

```sh
# 先核对实际将部署的服务单元配置，再用同样的非敏感开关检查。
# DATABASE_URL 从受控环境注入；检查账户需要全表可见的 SELECT 权限。
export VIDEOROLL_V2_STANDALONE=true VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=true
export VIDEOROLL_V2_C_OUTBOX_WORKER=true VIDEOROLL_V2_C_PUBLISH_CLEANUP=true
bin=/path/to/videoroll-c
python3 backend/c/tools/cutover-queue-gate.py "$bin" \
  --capabilities-only --batch-finished outbox-worker --cleanup publish-cleanup-worker
python3 backend/c/tools/cutover-queue-gate.py "$bin" \
  --batch-finished outbox-worker --cleanup publish-cleanup-worker
```

`cutover-queue-gate.py` 的发布切流检查要求为两个事件各声明一个受支持且开关启用的角色，即使暂时没有积压也不能省略。它从 `outbox-audit --require-ready` 获取数据库快照，按事件**精确名称、状态、账本分类**逐组检查；未来才到期的记录也计入。`native_pending / native_batch_queue` 的 `rust.publish.cleanup` 没有 `--cleanup publish-cleanup-worker` 即报 `no_declared_consumer`，声明了但未启用即报 `consumer_flags_disabled`。未知、未对账及没有受认可 C 消费者的未完成事件（包括 `native_sau_queue`）阻断，而非因为名字带 `rust` 或开了 SAU 开关自动放行。`1` 表示阻断或无法获得可靠报告；`2` 表示 CLI 用法错误。读取快照不写数据，也**不判定每条合法分类事件一定可立即投递**（包括当前性、载荷、外部回执、持有的媒体引用）。

## 消费能力矩阵（不等同于验收状态）

| C 角色 | 可承担的入口/队列 | 条件与不能替代的范围 |
| --- | --- | --- |
| `api` | 公共 HTTP、管理 HTTP、事件连接及入队 | 不消费 Worker 队列；按已验证的方法/路径上线，不以路由注册或响应 200 代替契约。 |
| `service bilibili-publisher` / `subtitle-service` / `youtube-ingest` / `egress-gateway` / `social-publisher` / `desktop-authorizer` | 分别提供内部接口（含候选构建中限制或未迁移的入口） | 要独立验收鉴权、绑定、调用及账户/外部回执；服务监听本身不是消费者。 |
| `download-worker` | 符合持久化归属及租约条件的 native Download 工作；自动来源扫描另由对应 source 角色承担 | 核对下载器、ffprobe、存储与领取范围；不替代 Rust 全部来源。 |
| `subtitle-worker` | native Subtitle 工作 | 核对可用 ASR/翻译/索引配置及回执；不承担 Render 或一般 Cleanup。 |
| `render-worker` / `render-receipt-worker` | 本地/远程 native Render 派发与租约；远程回执消费另部署回执角色（如使用远程模式） | 验收失联、过期、ASS 安装后回滚、回执与文件一致性。不要把远程 dispatch 与成功回执混为一谈。 |
| `dubbing-worker` | native Dubbing，本地隔离 YouDub 或显式 skip-only | 不兼容旧 Worker gateway/Index-Echo；skip-only 不产生配音产物。 |
| `publish-worker` | 自动发布关闭时的 skip 路径 | `VIDEOROLL_V2_C_PUBLISH_SKIP_WORKER=true` + standalone + native-only；不能代替实际平台发布、Cleanup 或 SAU 队列。 |
| `outbox-worker` | 仅 `rust.publish.batch_finished` | `VIDEOROLL_V2_C_OUTBOX_WORKER=true` + standalone + native-only；**不消费 Cleanup**。与下一行二选一。 |
| `publish-batch-finished-worker` | 仅 `rust.publish.batch_finished` | native-only；与 `outbox-worker` 二选一，不并发接管同一事件类型。 |
| `publish-cleanup-worker` | 仅 `rust.publish.cleanup` | `VIDEOROLL_V2_C_PUBLISH_CLEANUP=true` + native-only。不是 `terminal-cleanup-worker`，也不等同于全量 Cleanup stage。 |
| SAU native publish、`rust.render.dubbing_failed`、其它未知或旧投递 | 不纳入此 C handoff 的合格集合 | 留已验收 owner 或先隔离、排空、对账，并防止再入队；发现新类型停止扩大切流。 |
| 其它维护、对账、定时角色 | 如发布超时、终态清理和存储保留 | 每条任务单独安排所有者；不替代上表中发布投递。 |

## PR 和发布验收步骤

- [C cutover workflow](../../../.github/workflows/c-cutover.yml) 在 PR/合并队列上跑完整 C 构建、`ctest --no-tests=error`、隔离 PG18 上的 Rust/C 预检差分、Cleanup 交接及五项 P1 回归：单连接 Render 回执与派发、ASS 回滚重试、DB 重启后连接池恢复、Cookie 鉴权数据库故障语义、HTTP 角色启动/停机。仓库设置应将 **C build, CTest and PG18 regressions** 设为 branch protection/ruleset 的必需检查；workflow 本身不能配置远程规则。CI 不触碰生产 DB 或平台账号。
- `videoroll-c contract-audit --json` 输出可解析的旧契约账本计数。PR 校验报告结构，`verified=0` 时给明确告警；发布证据检查使用 `videoroll-c contract-audit --json --require-verified`，零项验证返回 `1`。非零仅是最低门槛，不代表全量覆盖。不能通过改标签补证据；只在给出可重放测试和通过记录后晋级，并逐项覆盖 [304 个正式 HTTP 入口盘点](RUST_C_API_AUDIT_20261228.md) 中本次实际开放的接口。
- 测试以隔离 PG18 快照、合成文件/本地 stub 为输入，比较 Rust/C 方法与路径、身份边界、状态码、头和 JSON/流式内容，记录预期差异。再按角色核对原始行、Outbox/Inbox、幂等键、租约、文件及外部请求次数；覆盖成功、拒绝、重试、崩溃、停机和回退，不能只检查 `/health`。
- 制作可回退快照、保存旧角色和流量配置、一队列一位 owner。短窗口监测队列深度/最老年龄、反复延期、处理/失败率、锁等待和 DB 连接；达到预先约定阈值或发现未知任务时停止放量。恢复 Rust 前先停 C 的生产/消费并确认外部副作用/租约已对账；回滚不以重放不确定发布为代价。
