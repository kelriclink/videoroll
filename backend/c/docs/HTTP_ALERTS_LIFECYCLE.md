# 告警生命周期（2026-12-30）

[审计清单](RUST_C_API_AUDIT_20261228.tsv)第 70–74 行，GET 列表及 POST report、scan、ack、resolve。对照 [Rust](../../../rust/src/alerts.rs) 与[双库脚本](../tests/alerts_lifecycle.py)，30 对请求通过。环境和隔离要求见[设置验收](HTTP_SETTINGS_ROUNDTRIP.md)。

```sh
python3 -B backend/c/tests/alerts_lifecycle.py --rust "$RUST_BIN" --c "$BUILD/videoroll-c"
```

五条路由缺鉴权；列表 status、limit 0/1/1000/1001、任务过滤；不存在的 UUID、标题 255/256 字、空指纹、非法 severity/details。已有指纹重复报告累加、确认后仍确认、解决后重开清时间、按指纹解决及未命中。真实 failed 任务重复扫描不增加次数、不换 UUID，unknown 升 critical，成功后只解决一次。

逐次比状态、媒体类型、JSON、alert_events 全行及设置，按指纹匹配动态 UUID，动态时间检查可解析及有时区、保留 null 区别，不比绝对时刻。既有 1 个任务（vr2_jobs 视图与 operation_inbox），其他队列为空，数量不变。未测损坏 JSON、重复查询参数、扫描千条上限、并发扫描或真实故障。

复现 9 对错误文案不符，仅修正 [HTTP 告警错误映射](../src/http/server.c#L2854) 的报告校验、状态、限制与未找到文案，不动 501。既有[过滤回归](../tests/alert_task_filter_differential.py)也改为严格比对非法状态详情，复跑通过（99 个 DTO）。
