# 发布批次清理：隔离只读审计与事务演练

这是测试夹具，不接 C 的 CLI、API、Outbox 或 GC。使用合成数据、独立的网络与挂载命名空间（网络仅回环且无默认路由）、本地缓存的 `pgvector/pgvector:pg18` 镜像和一次性 PostgreSQL Unix socket，运行真实 bootstrap 和 migrations。不加载生产配置，不触碰业务库、队列或媒体文件。

从仓库根执行（需要 Linux `unshare`、本地 Docker 和 Python 3）：

```sh
env -i PATH=/usr/bin:/bin LC_ALL=C python3 -Bu backend/c/tests/publish_cleanup_event_audit.py
env -i PATH=/usr/bin:/bin LC_ALL=C python3 -Bu backend/c/tests/publish_cleanup_storage_audit.py
env -i PATH=/usr/bin:/bin LC_ALL=C python3 -Bu backend/c/tests/publish_cleanup_transaction_fixture.py
```

## 如何解读结果

- **事件门**：[逐事件审计](../tests/publish_cleanup_event_audit.sql)对事件 UUID 和固定时钟做只读判定。历史尝试/交付、租约或缺少明确完成时间的同键回执从严处理。`would_ack` 只表示观察到已处理账本，不确认事件；只有 `review_storage` 才进入第二层，同一条 SQL、同一只读快照。
- **对象**：[存储投影](../tests/publish_cleanup_storage_audit.sql)以本任务资产键为范围，按行数区分本任务/其终态工作流的引用和其它引用。成片、配音、发布结果、跨任务资产/字幕，以及缺成片时最新 raw 阻止整个键入选。其它持有人可以保留同一键；人工保留不阻止拟释放本方引用，只提高保留期限下限 `max(已登记期限, 人工保留, as_of+1h)`。保留资产和字幕业务行。
- **旧布局**：精确生成名、任务、资产种类、登记 SHA 与摘要前缀相符且字节数正值相等，才叫 `legacy_ledger_owned`。这是账本匹配，不读旧文件、不验证实际字节，也不扫描旧目录。
- **工作目录**：只投影四条 `v2/{raw,sub,render,dubbing}/{task}` 路径。新行取最近一代成功工作流；已有归属一致的 retained 行仅拟延长期限，不重绑旧工作流。没有成功工作流就不投影目录；零资产不阻止目录登记建议。已有子对象或业务行也不等于阻止登记，物理 GC 要另查。

这不是 [Rust 批次处理](../../../rust/src/publish_batch_events.rs) 的逐分支等价实现。存储审计额外限制 ASCII、规范 UUID、已知 v2 类别、对象路径必须有后续段及旧键完整十六进制 SHA；有效对象/目录租约、不一致的目录工作流也从严 hold。超过 1,000 个不同资产键时，对象和目录都不输出，整次为 `asset_key_limit`；这是夹具输出上限，不是 Rust 的依赖关系，也不是查询耗时的保证（夹具有 statement timeout）。

实测：事件层 60 项；联动存储层 8 个事件、40 个专项对象键、1,000／1,001 键边界、8 条工作目录判定。两层均在 `REPEATABLE READ READ ONLY` 下验证未分配事务 XID，审计前后 17 表整行摘要和测试哨兵文件不变。

存储结果始终 `deletion_authorized=false`；即使 `refs_after_candidate=0`，也不表示安全删除。真实写路径须在新事务锁内重验事件、批次、归属、租约、在途活动及当前保留规则；确定回滚与 COMMIT 结果不明必须区分，后者只按原 operation key 对账，不盲重放。物理 GC 是独立路径，还须重验精确领取租约、所有引用、目录前缀的业务行和旧对象实际文件身份。

## 一次性数据库事务演练

[事务夹具](../tests/publish_cleanup_transaction_fixture.py)另需宿主 `libpq.so.5`。它只写一次性合成库：在 `READ COMMITTED` 中先锁精确 task → batch → event，再锁合成对象和引用并复核；拿到唯一操作键后，才一起写引用与留存期限、目录账本、批次标记、回执和原事件 ACK。锁表仅用于夹具的跨任务资产/字幕写入屏障，不是生产锁方案；未证明其它业务写者遵守同一锁顺序。

实测 **9 个事务场景、3 个回执负例**：

- 正常提交只释放同一对象的两条本方引用，回执计 **1 个键**，保留外方引用、成片、资产行和人工保留。四条目录只登记或延后，已有目录不重绑。原事件只确认一次。复核前新增跨任务资产时，整个共享键保留。
- 最后一次 Outbox 写入拒绝与延迟触发器在 COMMIT 时拒绝，分别由数据库返回明确错误；独立连接核对 17 表整行摘要不变。任务锁冲突、同键外来回执（复核前与插入前）、目录在复核后被独立会话置为 `deleting`，均不留下本次部分写入。
- 数据库真实提交后，夹具在应用层抑制成功结果；调用方只收到 `commit_unknown`。不重跑写路径。新的 `REPEATABLE READ READ ONLY` 连接以原 operation key、原事件、类型正确的 `scheduled` 回执、原事件 ACK 与批次标记共同确认。缺失、外来、错误事件 ID、字符串计数或缺批次标记一律保留待核；重复对账未分配写入 XID，也没有更新账本。合成文件哨兵不变。

这不是 PostgreSQL 线协议回执丢失测试，也不是 C/Rust 正式消费者联验。仍须验证正式写路径、真实断连/重启后的对账和竞态、脱敏历史以及现场单消费者停领/接管/回滚。本演练不执行物理 GC 或生产切换。
