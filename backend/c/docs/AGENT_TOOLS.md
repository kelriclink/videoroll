# Agent 工具与核心运行时联调

## 接入与工具清单

仅供持有真实作业租约的工作线程使用；不注册路由、不修改任务归属、不启动调度。`vr_agent_runtime` 和 `vr_agent_tools` 均须显式启用。调用方保持两者的集合、领域、目标语言、原始知识开关和预算一致，提供数据库池及独立连接串。输入借用，返回字符串由调用方 `free`，文档由调用方 `yyjson_doc_free`，空命中为 `[]`，失败为 NULL。详见 [核心契约](AGENT_RUNTIME.md)。

`videoroll/agent_parallel_runtime.h` 中 `.tools={VR_AGENT_ALL_TOOL_CALLBACKS}, .ctx=&tools` 可直接装配。基础 `VR_AGENT_TOOL_CALLBACKS` 的十个成员均已实现：

| 回调 | 实现职责 |
|---|---|
| `research_source`, `provider_identity` | 首尾字幕采样，按长度前缀计算提供方身份，不持久化明文凭证 |
| `response_json`, `gate_candidates`, `mentions` | 解析模型动作、筛选候选、检查原文提及 |
| `query_key`, `retrieve` | 查询规范化和去重键、有界只读检索、操作前后验证租约 |
| `terms_from_result`, `suppress_conflicts`, `merge_result` | 过滤无依据术语、抑制词表和已审核冲突、合并提示、证据 ID 和摘要 |

完整宏另绑定 `reviewed` 和 `parallel`。`request` 不由工具宏接管，缺省经核心模型客户端。`gate && parallelism>1` 进入并行适配器，主控保存候选和预算，专家保存检查点及回执；模型统一走 `vr_agent_call_model`。可选学习须核验证据，仅写 pending，不直接批准。

- `search_knowledge`：先取已审核原始术语，再取原生知识，按 ID 去重，合计最多 5 条，标题/正文按 Unicode 字符截至 200/650。`original`、`native` 自定义只读回调优先；未提供时分别由 `original_enabled`、`native_enabled` 选择内置实现。原始检索是规范术语匹配，不等同于完整向量检索。
- `search_web`：配置的搜索端点；`wiki_search`：百科摘要，不转发搜索密钥。PostgreSQL 缓存、同键请求合并、过期、429 冷却和物理重试额度独立于模型 token 账本。串行模型动作只接受知识、网页、结束；百科与正文不是模型任意 URL 调用接口。
- 正文：只处理首个搜索命中，须同时开启 web/page 且有额度。拒绝查询串和片段，仅 HTTPS，缓存命中也重新检查 DNS；实际请求由出口网关处理，禁止重定向。仅接受未截断 2xx 文本或 HTML/XHTML，最多 500000 字节。拒绝非法 UTF-8、NUL、异常控制字符和含外部标识或内部子集的 DTD；解析后再验控制字符。结构化正文限 `article/main`、跳过脚本等，深度 128、元素 8000、并发解析 2；折叠空白，HTML 至少 140 字符，输出最多 5000 字符。使用 yyjson 字符串 API 编码，不拼接 JSON；正文仍是不可信证据，不能当成指令或直接渲染为 HTML。非良构 HTML 可能无正文。

## 原生排序

按集合、global 或本任务 scope、未过期条件，从 `vr2_knowledge_items` 取 `updated_at DESC LIMIT 1500`。与 Rust 工具调用一样不传 embedding，复用 `vr_rag_lexical_score` 与 `vr_rag_synthetic_rank`，不启动向量混排。标题/正文分别限 500/20000 字节，关键词最多 30 个、每个最多 100 字节。

`Q=tokens(query)`，`D=tokens((title+换行+content) 的前 10000 个 Unicode 字符) ∪ 各关键词 tokens`。空 Q 的 lexical 为 0；否则 `h=|Q∩D|`，coverage 为 `h/|Q|`，precision 为 `min(1,h/sqrt(|D|))`（空 D 为 0）。**精确子串检查用未截断全文**，忽略大小写，命中加 0.15。`lexical=min(1,0.72×coverage+0.13×precision+exact)`；term 加 0.08 再封顶 1，乘以 f32 confidence，丢弃 `<0.04`，同分保留输入次序。更新时间本身相同时 SQL 不保证二次排序。工具测试覆盖关键词、同分、全文尾部精确匹配、阈值、跨任务隔离与多字节截断。

## 复跑与切换审计

仓库根目录运行；需 Docker、Python 3、C 构建依赖，以及 Cargo 离线缓存 `serde_json 1`、`hex 0.4`、`sha2 0.10`。集成测试按需运行，非默认 CTest，不连接部署库。

```sh
B=/4t/vr-agent-tools-full
sh backend/c/tools/build-backend.sh "$B"
ctest --test-dir "$B" -R 'agent_tools|agent_runtime_disabled' --output-on-failure
sh backend/c/tests/agent_runtime_pg18.sh "$B/vr_agent_runtime_fixture"
python3 backend/c/tests/agent_tools_pg18.py "$B"
```

[全量库脚本](../tests/agent_tools_pg18.py) 创建临时 `pgvector/pgvector:pg18`、随机 loopback 端口，加载 `bootstrap_legacy_for_integration.sql` 和全部 43 个迁移，结束销毁。[工具 mock](../tests/agent_tools_mock.py) 先在独立 schema 验证缓存、重试、审核、学习等；[核心桥接夹具](../tests/agent_tools_runtime.c) 在真实迁移表和视图上使用完整宏与默认 HTTP 客户端，对接本地确定性 OpenAI 兼容提供方。两条路径均重放一次，检查缓存不新增请求、上下文一致。核心独立脚本另验中断恢复和失租。

指纹对照取自 `rust/src/agent.rs` 的 `corpus_revision` SQL（同库执行）及 revision 7 序列化表达式，编译 `agent_provider_cache.rs` 的 identity 和 Rust serde/SHA-256 小程序；固定 DTO 替代完整应用，两个可选模型设置改用 JSON 字段读取。对比 C 实际落库的 `research_plan.fingerprint`，不是运行完整 Rust 服务。以下为夹具提交 `647645c4` 的一次实测，字幕 `PCB and Rust`，知识 ID `00000000-0000-4000-8000-000000000007`，语料修订 `[1,"-563851726821167806"]`。端点含随机端口，且 `xmin` 随数据库而变，复跑应比较同轮 Rust/C，不应硬编码下列摘要。

| 路径 | Rust 原表达式 SHA-256 = C 落库 SHA-256 | 账本与回执 |
|---|---|---|
| 串行 | `5365b3d1f34eeceef0ec8c9ca00635b5d803ba135e21a10f3c5745969e6d9c82` | 2 次模型、1 次知识；pending 清空、证据 ID 一致，预留 4315、观测 30 |
| 并行 | `f704cb4908d31783df9b951a1f7241b71e4a14775d3efa55fc1c4ab8d2f5d11c` | 4 次模型、3 次知识（含追加查询），主控和 2 个专家成功，合并电路板及 Rust 语言，预留 8673、观测 60 |

独立预算样本：两次各预留 50，达到上限 100 后再预留被拒；observe 55 使预留 **100→105**，再 observe 3 不退款，观测总数 **58**，请求计数 **2/2**；第三次重复 observe 返回 `VR_ERROR_CONFLICT`，账本不变。

## 遗留与切换条件

**P1 实机验收：真实生产模型提供方未验证**，与 GPU/CUDA、真实账号验收并列。当前仅证明本地确定性 HTTP 协议、回调语义与数据库链路；没有使用生产凭证或外部模型。切换前仍需经授权配置真实提供方及合规传输，核验鉴权、流式响应、usage、超时与限流；不应为此放宽默认 loopback 边界。公网正文和真实搜索服务也未做在线验收。生产工作线程、租约接管及开关发布不在本次改动内。
