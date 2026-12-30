# 发布接管、批次清理和终态引用释放：隔离验收

仅验证合成库和单一 C 消费端，不是切换生产的批准。既有[只读审计](PUBLISH_CLEANUP_AUDIT_OFFLINE.md)保持不变；它既不执行业务写，也不识别本文新增的交付意向，不能单独作为放行证据。

## 显式开关

以下开关均须字面值 `true`，均要求 `VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=true`。不要将新旧消费者同时接到同一库。

- `VIDEOROLL_V2_C_OUTBOX_ADOPT`：停生产者及消费者后单次 `videoroll-c outbox-adopt --quiesced`。仅在原键、信封、任务归属、批次状态一致，无历史尝试、租约、心跳、错误、交付、同键事件或回执且时间有效时转换原行。已登记清理的批次不接管其旧清理事件。保留原可用时间。不要无意附加 `--sau-ready`（另行开启原有社交接管）。
- `VIDEOROLL_V2_C_PUBLISH_CLEANUP`：`videoroll-c publish-cleanup-tick` 或 `publish-cleanup-worker`，缺少开关时 tick 拒绝写入。`outbox-worker` 仍只处理批次完成通知。清理只释放本任务或其终态工作流的中间引用；其它持有人引用保留，跨任务资产/字幕、成片及有效对象租约保留。四条目录如有成功工作流须完整登记或延期；已被领取、租约有效或归属冲突则整体回滚。不是物理 GC。
- `VIDEOROLL_V2_C_TERMINAL_RELEASE`：另要求 `VIDEOROLL_V2_STANDALONE=true`。单次 `videoroll-c-terminal-release TASK_UUID`，使用规范小写 UUID。与物理清理共用租约，但无需打开 `VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP`。只处理计划内独占的原生 `audio_wav`、`metadata_json`、`segments_json`；多引用、人工保留、有效租约、关联字幕、其它种类或不明状态保留。保留业务行和对象，期限不缩短且至少一小时。无自动重试；失败时先核查租约和引用。未改 HTTP 入口。

## 断连与核验

C 批次通知及清理在独立短事务中按 operation key 写入 `app_settings` 的 `c.outbox.intent.<operation_key>`；须有该表读写权限。该行不是限时租约。业务事务按 task → batch → event → inbox 重验，以同一 token 删除意向并原子提交回执、效果和 ACK。明确回滚后才能另行清除自己的意向。未确认回滚/提交时不主动清除；提交已成功则意向已随事务删除，已完成事件不再入队。中途强杀也可能留下意向，宁可停住该键。已有 `existing operation requires reconciliation` 的行不会因延期到期而自动重新执行。其他程序（包括 Rust）不遵守这个额外约定，故停领是前提。

停领后在新连接中以只读事务核对，不要按时长删意向、改状态或补造回执：

```sql
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SELECT a.key, a.value_json->>'event' AS event_id, e.status, e.attempt_count,
       e.delivered_at, i.runtime_engine, i.status, i.request_json, i.result_json,
       i.completed_at, b.cleanup_enqueued_at, b.cleanup_delivery_version
FROM app_settings a
LEFT JOIN outbox_events e ON e.id::text=a.value_json->>'event'
                          AND a.key='c.outbox.intent.'||e.operation_key
LEFT JOIN operation_inbox i ON i.operation_key=e.operation_key
LEFT JOIN publish_batches b ON b.id::text=e.aggregate_id
WHERE starts_with(a.key,'c.outbox.intent.');
ROLLBACK;
```

对已消失的意向另按原事件 ID、原键核对。清理 `scheduled` 要求完成回执指向原事件、任务和批次，非负整数键数、原事件 ACK 和版本 2 批次登记时间与回执相符；见[对账断言](../tests/publish_cleanup_transaction_fixture.py)。缺失、矛盾或他人持有一律人工核验。停止常驻进程、关闭开关不撤销已提交效果。没有自动解除隔离或复原旧投递的命令。

## 可复现验收

从仓库根运行，使用本机缓存 `pgvector/pgvector:pg18`、隔离命名空间和真实 bootstrap/migrations：

```sh
sh backend/c/tools/build-backend.sh "$PWD/tmp/build"
env -i PATH=/usr/bin:/bin LC_ALL=C unshare -mn -- python3 -Bu \
  backend/c/tests/outbox_write_recovery.py --parent-netns "$(readlink /proc/self/ns/net)" \
  --c "$PWD/tmp/build/videoroll-c"
```

实测：正式 CLI 接管幂等、同键通知/释放一次、损坏回执保留；正常清理、丢失成功响应、末次写拒绝、延迟 COMMIT 拒绝、任务锁忙、已有外来回执、插入前同键抢占、跨任务资产并发加入、目录并发领取九类场景通过。Unix socket 中继还在发送 COMMIT 前断开；两种断连后重启 CLI，17 表摘要不变。另测终态独占释放、共享和成片保留、延迟拒绝及重复运行。未模拟 PG 主机掉电、脱敏历史切换、真实媒体 GC 或现场多写者遵守锁顺序；跨任务业务写者仍需遵从对象/父任务锁约定。
