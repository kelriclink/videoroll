# C 研究运行时：接入契约与验收

## 边界

`vr_agent_runtime_run(const vr_agent_runtime *a, yyjson_doc **context, vr_error *e)` 在工作线程同步执行。零初始化的 `enabled=false` 在任何 I/O 前返回 `VR_ERROR_UNAVAILABLE`；本模块不读环境变量开后门、不修改路由、接管策略、任务归属或调度器。即使外部配置启用 RAG，也不能自行获得执行权。执行方须先通过既有接管策略并持有真实作业租约。`vr_agent_lease` 核实已有租约，不领取、续期或转移作业。保持现有表/视图约束 `runtime_owner='rust'`、`engine/runtime_engine='rust-v2'`。

调用方持有 `vr_agent_runtime` 和内嵌的 `vr_agent_callbacks`（按值复制，均无析构器），提供存活到调用结束的 `ctx`、数据库池、规范小写 UUID、已解析的 `vr_model_provider`、同一份有效配置的 DTO、字幕、基础上下文和证据。`rag` 是 Rust `RagConfig` 的序列化快照（含实际 `max_research_steps` / `max_web_searches`），`original` 是 `{enabled,domain,top_k,min_score}`；`domain` 和两个限额必须与快照一致。调用方负责通过现有 `vr_model_provider_resolve` 解析提供方，不能把凭证放进日志。成功时 `*context` 由调用方 `yyjson_doc_free`；失败为 NULL。不能在 HTTP reactor 上运行，不能用同一个租约并发启动两个主循环。

## `VR_AGENT_TOOL_CALLBACKS` 契约

工具模块提供初始化宏，核心模块定义结构。以下是宏绑定的成员签名（`V` 代表 `yyjson_val`，`D` 代表 `yyjson_doc`）；入参全部借用，回调不得留存、释放或原地修改。字符串返回值由运行时 `free`，文档返回值由运行时 `yyjson_doc_free`，不能返回借用的输入。`out[65]` 由运行时分配。`ctx` 由调用方持有，使用默认工具时是指向 `vr_agent_tools` 的指针。

```c
char *research_source(V *cues);
bool provider_identity(const char *kind, const char *endpoint, const char *credential, char out[65]);
D *response_json(V *envelope);
D *gate_candidates(V *reply, const char *source, V *known);
bool mentions(const char *source, const char *term);
char *query_key(const char *action, const char *query);
D *retrieve(void *ctx, const vr_agent_job *job, const char *action, const char *query,
            uint64_t remaining_ms, vr_error *e);
D *terms_from_result(V *action, const char *source);
D *suppress_conflicts(V *terms, V *glossary, V *reviewed);
D *merge_result(V *base, const char *source, V *final, V *web, V *documents, bool parallel);
```

1. `research_source` 取首尾字幕样本；租约验证后计算语料版本与 `provider_identity("research",...)`。仅存指纹，不存提供方密钥。相同指纹的成功缓存直接返回，不重复模型或工具调用。
2. 每次模型调用先保存尝试数，再预留 token，调用提供方，写遥测，观测 usage，最后 `response_json` 解析严格 JSON 对象。启用门控时由 `gate_candidates` 返回候选数组；已保存门控可恢复，空数组直接成功并返回原始上下文。
3. `query_key` 做同类查询去重，`mentions` 校验候选与搜索范围，web 额外要求 `need_search=true`。仅接受 `search_knowledge`、`search_web` 和 `finish`。先存有效 pending，再存工具尝试数，随后 `retrieve` 返回完整 SearchHit（最多 5）或 WebEvidence（最多 20）数组。无结果须返回 `[]` 而非 NULL。工具回调不得访问任意模型指定 URL。回执、消息对、证据、清除 pending 在同一事务完成。恢复 pending 不再请求模型，但没有持久化回执的工具可能重试，故仅支持有界只读工具。
4. `terms_from_result` → 可选 `reviewed` → `suppress_conflicts` → `merge_result`，串行传 `parallel=false`，结果须为含 `prompt/digest/evidence_ids` 的上下文。原始知识启用且有候选术语时，缺少审核查询回调会拒绝完成，不允许跳过冲突抑制。

补充回调（不属于基础宏）：

```c
D *reviewed(void *ctx, V *terms, vr_error *e);
bool request(void *ctx, const vr_model_provider *p, const char *body, size_t length,
             uint64_t timeout_ms, vr_model_result *result, vr_error *e);
D *parallel(void *ctx, const vr_agent_runtime *a, const vr_agent_run *run,
            const char *source, vr_error *e);
```

合并工具分支后，工作线程可包含 `videoroll/agent_parallel_runtime.h`，用 `.tools={VR_AGENT_ALL_TOOL_CALLBACKS}, .ctx=&tools` 绑定基础宏、`reviewed` 和 `parallel`。审核查询返回带 `normalized_term` 的当前批准命中。`gate && parallelism>1` 只分派并行适配器，不回退串行；适配器负责并行检查点、子任务清理、最终落库，返回含 `context` 的摘要，模型回调经 `vr_agent_call_model` 共享预算。核心不实现并行调度。

`request` 缺省走现有仅限数字 IPv4 loopback 的模型客户端（4 MiB，支持 SSE 解码），不改变出站策略。可信替代传输须自行限制响应为 4 MiB、禁止重定向、遵守剩余超时、每次只做一次请求。返回 true 表示有最终结果（含 HTTP/网络失败，填 `outcome`）；成功的 `envelope` 转移给运行时释放，不能含 SSE 推理内容。返回 false 表示本地启动失败，没有可记录的请求。同步回调不能被运行时强制抢占，调用方必须执行传入的时间限制。纯回调以 NULL 表示失败，`mentions=false` 表示未命中。带错误参数的回调应设置脱敏 `vr_error`，核心在无具体错误时返回 `UNAVAILABLE`，失租优先返回 `CONFLICT`。失租者不写失败状态。

## 恢复和预算

- 事务依次锁 `tasks → pipeline_runs → operation_inbox`，取完最后一个锁再用 `clock_timestamp()` 检查到期。所有进度更新限定任务、工作流、run、running 和指纹；不跨网络调用持锁。工作流 ID 用 OID UUIDv5、`VideoRoll-Rust-RAG:` 前缀；revision 7 指纹使用 serde 规范 JSON + SHA-256，语料修订为范围内 `count` 和 `id:xmin` 的交换式聚合。指纹变化不复用步骤，但不刷新原截止时间、预算或用量。
- 串行 revision 1 检查点上限 256 KiB，历史 45000 字节、动作 32000 字节。模型尝试上限 `steps + gate + 1`，知识 `steps + 1`，网页 `max_web`。持久化尝试不是回执。恢复校验字段、计数、序号、消息角色、候选、命中类型、重复查询和 pending；损坏即拒绝。C 入口另限 128 步、256 条初始命中。
- 两阶段账本只作用于该工作流的 `pipeline_runs.research_plan`，不使用进程全局计数。各阶段独立加行锁并原子更新。`subtitle.translate.rag_agent_max_total_tokens` 缺省 500000，夹在 10000–20000000 之间，重试取与旧值的较小者。预留 `input = 紧凑 JSON history 的 UTF-8 字节数 + 64`（每字节按一个 token 保守估计，另计消息框架，不是计费分词器），`output = min(提供方配置或 1200, 2500)`，与 Rust `call_model` 一致。检查上下文窗口、截止时间和剩余总额后增加 `token_reserved` 与 `model_requests_reserved`。
- `observe` 仅在输入输出均为非负整数时发生，支持 prompt/completion 和 input/output 两套字段。`total=max(total_tokens,input+output)`，只追加超额，失败、未知或少用均不退款。若已观测次数达到预留次数则拒绝。`ai.usage.pricing` 按 provider:model 或 model 补算微美元；价格未知不计已定价次数。独立的 `vr_model_usage_record` 每个终态请求尽力写一次 `ai_usage_events`，操作名 `rag_agent`，不含原始请求、响应或凭证。遥测失败不改变工作流结果。

## 验收

```sh
sh backend/c/tools/build-backend.sh /tmp/vr-agent-build
ctest --test-dir /tmp/vr-agent-build -R agent_runtime --output-on-failure
sh backend/c/tests/agent_runtime_pg18.sh /tmp/vr-agent-build/vr_agent_runtime_fixture
```

默认 CTest 只验证关闭时无 I/O。脚本启动 `pgvector/pgvector:pg18`，随机 loopback 端口，创建最小同形表和可更新视图，退出销毁。覆盖租约替换、错 stage/generation/run/fingerprint、停止、暂停、换归属、锁等待过期、100→105 超额对账、重复观测、失败不退款、缺失用量、价格事件、pending 中断恢复、成功缓存、语料新增/更新/过期、受损检查点、空 gate。模型与检索为可控回调，不是生产提供方或全量迁移验收；工具域过滤和合并策略由工具分支测试。完整宏的头文件可编译性与运行时夹具分开验证。切换前还需真实调用方装配、全量迁移库、跨语言指纹样本、并行分支及生产传输联调。
