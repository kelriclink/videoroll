# 审核读取与 AI 用量（2026-12-30）

[审计清单](RUST_C_API_AUDIT_20261228.tsv)第 47、49、86–88 行：审核设置 GET、任务审核结果 GET、AI 用量 GET、定价 GET/PUT。5 个入口，24 对请求，未改生成清单。

[脚本](../tests/review_usage.py)通过[夹具](../tests/paired_behavior.py)克隆两份合成 PG18 数据库。需要 Docker、本地 `pgvector/pgvector:pg18`、可写 `/run`、unshare、ip 和 strace。API 只走 loopback，数据库走私有 socket。每对比较状态、媒体类型、响应值、任务和用量全行、设置值及版本，并检查五张队列表为空；非写入请求另验状态不变。退出核验进程和连接、销毁容器。

```sh
sh backend/c/tools/build-backend.sh "$BUILD"
python3 -B backend/c/tests/review_usage.py --rust "$RUST_BIN" --c "$BUILD/videoroll-c"
```

- 各入口未鉴权 401；审核默认开启、禁用、屏蔽词拆分去重、规则去空白、已有过期指纹、任务不存在与非法 UUID。
- 三条事件覆盖默认窗口、1/2160 小时和近期条数 1/200、成功与失败、已记录成本与按 provider:model 估算。写入及清空定价后回读，版本到 2。
- `models: []` 和两参数各自上下越界返回 400，比较完整 detail。C 对齐 [Rust 校验](../../../rust/src/operations_v1.rs#L106)和 [Invalid 前缀](../../../rust/src/error.rs#L19)。未覆盖非数字查询、各模型价格错误、并发更新、审核写入、实际模型调用或外部账单。
