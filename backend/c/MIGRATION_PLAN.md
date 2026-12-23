# C 后端迁移计划

更新日期：2026-12-23
仓库基线：`f74484f` (`main`, 本次迁移的 Rust 源码基线)
路由清单基线：`backend/c/contracts/legacy_routes.json`，源快照 `f74484f`

## 当前扫描结果

本计划只覆盖 `backend/c/` 的后端重构。前端和现有生产 Rust 部署不在本计划的变更范围内。C 后端是并行实现；在逐项契约验收完成前，不代表可以切换生产流量。

| 服务 | 路由总数 | C 已实现 | 部分实现 | 未开始 |
|---|---:|---:|---:|---:|
| `orchestrator_api` | 132 | 97 | 17 | 18 |
| `subtitle_service` | 55 | 35 | 4 | 16 |
| `youtube_ingest` | 9 | 9 | 0 | 0 |
| `bilibili_publisher` | 10 | 8 | 2 | 0 |
| `social_publisher` | 9 | 3 | 0 | 6 |
| `egress_gateway` | 2 | 1 | 0 | 1 |
| **合计** | **217** | **153** | **23** | **41** |

当前 0 条路由标为 `contract_verified`；所有条目的 `contract_status` 仍为 `inventory_only`。内部服务 allow-list 的 72 条只表示该路径被服务边界接纳，不表示 C 业务处理器已实现。

最近已迁移 `POST /tasks/actions/resume_failed_recent`、YouTube 下载入队 admission，以及同步下载 action 的 C 下载执行和结算。同步 action 已能执行实际 C 管理的 yt-dlp 下载；入队 route 仍交由 Rust Worker 执行。两条 YouTube 下载路由继续登记为 `partial`，契约状态仍是 `inventory_only`。C 代码已有 HTTP/数据库/JSON/安全存储基础层，部分设置、任务读取、媒体读取、字幕入队、Worker 协议和 YouTube ingest 路由已接通。路由状态和 `backend/c/README.md` 的功能说明应分开看：`implemented` 只代表 C 有处理逻辑，不能据此推断与 Rust 已完成行为差分。

迁移要求：每个功能开始实现前，逐项读完原 Rust 入口、全部相关调用链、数据结构、错误语义、状态/事务边界、前端调用及已有测试；记录原文件及对应 C 代码，优先用同一份隔离数据做 Rust/C 请求及状态差分。无法验证的行为不得标记为完整契约验收，也不得提前切换生产。

### 本次迁移记录：字幕无 context 初译与 targeted repair 的真实原 prompt（纯核心）

- Context-enabled 初译 prompt 已迁移并与上述 fit helper 连通：原 `translate_batch_once` 完整 payload block（system optional context_update/summary instruction，hard plan 单独 system，reference 固定 index2，original base 含 hard plan/row/research，未知窗口32768）。`vr_translation_context_prompt` 明确区分 JSON null 与缺失 context；复制有界 context，不修改持久化值；最终 preflight 仍只在已知 window 时比较预算，通用 C byte/resource guards 始终生效。全部原 provider options、精确 embedded JSON、source-as-data 边界与原错误字符串一致。
- 扩展 `translation_prompt_core_differential.py`：编译完整 Rust 原 batch statements、fit/mentions 与现有 repair/style/budget oracle，323 cases（新增112 context-enabled：空/非对象/恶意 reference、显式 null hard plan、summary 开关、large memory relevant/alias、unknown/small/large window、meme style 和 provider options）。额外过大 context guard fail-closed；仍未接入模型 transport 或生产 worker，路由状态不变。
- 独立动态 context fit 核心 `translation_fit.c`：逐条对照 Rust `translation_context.rs::fit_batch_context/mentions/norm`、large/tight-window 原测试以及 ASR `translate_batch_once` 实际 reference-message token closure；保留 context 非对象时原样返回、memory 32/64/32 截断、最小 context、相关优先且同 index 原 kind 顺序、recent_scene fallback 与 Unicode summary/topic/style 逐字符二分。硬约束在返回 context 不删除，仅预算 reference message 不重复计算；base_tokens 加上实际原英文 reference prefix 的保守 Unicode/byte token cost。使用 yyjson native mutable copy/array/object 与现有 canonical/grounding 模块。2 MiB shape/8192 nodes/depth32、512 candidate trials、128 MiB aggregate copy、128 MiB grounding 搜索、1024 cues/16 MiB cue input 上限，超限不返回 partial。本 helper 已由上述 context-enabled request builder 使用，仍未接入 worker。
- `translation_fit_core_differential.py` 编译原 Rust 函数和 ASR 原闭包（offline pinned serde_json/unicode-normalization），155 个实际 Rust/C exact selected Value 比对（空/异常 shape、相关短语/aliases、Unicode/NUL、hard plan、memory cap、scene fallback、tiny/large/saturated window、randomized），额外验证 depth/bytes/aggregate copy budget fail-closed。211 原 no-context/repair prompt source regression 与 test-only pipeline fixture 通过；无外部模型/DB/route activation。
- 对照 Rust `media/asr.rs::{translate_batch_once,repair_translation,check_translation_prompt_budget,translation_chat}` 全部 prompt/constraint/context fit/typed response/provider options 与调用链、`translation_style.rs::style_instruction/MEME_RULES` 原预设、`translation_context.rs::{prompt_tokens,input_budget,fit_batch_context}` 及 Index/overview caller、原 quality/mapping/repair tests。将 no-context 初译分支与完整 targeted repair request 单独迁移；context-enabled 初译分支由后续独立 core 继续实现。
- `translation_prompt.c` 采用现有 yyjson mutable API 与 canonical 内层 JSON（原 serde Value raw key lexical order）；原 system 文本、精确高强度玩梗 preset、research 前8000 Unicode chars、逐行 i/source、repair 仅 non-number_mismatch affected 的排序/去重 valid 1-based IDs 对应 zero-based i/source/draft，但保留原 nonnumeric issues 列表和约束 plan。无有效 affected IDs 即 needed=false，不发请求。保留 max_tokens min8192、thinking chat_template_kwargs、Cerebras medium reasoning（后续 translation_chat 再做 stream/options）。
- Token estimate 原每 string message max(chars,ceil(UTF8 bytes/2))，忽略非字符串，input_budget 原 output reserve/default/clamp + framing512 饱和减法；有 context_window 时超过预算保留原详细 error，未知窗口不冒充已检查。输入 profile/1024 rows/16MiB byte bounds，opaque plan/issues aggregate 2MiB/65536 nodes/depth32，inner 和 outer JSON 转义分别预计字节量，异常超限 fail closed 不返回部分 body。
- `translation_prompt_core_differential.py` 使用当前 Rust **原 statement blocks** 和 style/budget/check 函数的 locked serde_json 1.0.154 临时 offline -j1 oracle，211 项真实 Rust 执行输入与 C 完全一致（精确 messages 文本与 embedded JSON、Unicode/NUL、meme preset、provider params/no-op repair、预算详细错误和边界）。额外 opaque plan/issue/内外层 JSON escaping resource guards；test-only pipeline fixture/progress/hash/route audit regression。无实际模型/worker/文件/DB、无路由变更，返回 pre-translation_chat payload，context-enabled fit 由后续独立 core 完成。

### 本次验收：字幕纯核心组合测试（仅 test executable，非生产 worker）

- 集成 fixture 现在改用真实 C `vr_translation_context_prompt` / `vr_translation_repair_prompt`，移除旧 test-only 简化 payload。原 Rust adaptive pre-model selective_lease、full valid summary admission、partial persist、repair selective_lease 与 final quality gate 顺序复核。Loopback mock 校验真实 system/user 文本及顺序、hard glossary 独立且 context reference 不重复、source/draft 数据边界、provider options。新增实际网络 request 的 12000 byte topic fitting、4096/256 窗口 token budget（保留场景和 hard plan）、512 极小窗口零 provider attempt、synthetic post-response checkpoint 与 repair fence 失效后不接受任何新 row/summary。现有 partial/resume/split/quality/thinking 回归全通过。此 fixture 仅 test binary，lease/fingerprint 为 synthetic/in-memory；不等同真实 PG owner 检查、durable checkpoint、生产 worker 调度或 Rust worker 端到端测试。
- 对照 Rust `media/asr.rs::{translate_batch_once,translate_batch_adaptive,repair_translation,can_shrink_translation,translation_chat,selective_lease,atomic_write}` 完整 prompt/context fit/constraints、partial revision/lease/repair/quality/final checkpoint 链及原 `translation_recovery_real_postgres_http`/thinking fixture。新 `tests/translation_pipeline_fixture.c` 只构建 test executable（不进入生产 role/router/worker），以固定四条 synthetic cues、最初的测试-only payload（后续已替换真实 C prompt）、numeric loopback mock 驱动现有 C provider/model_translation、response parser、adaptive split、scope rebase、glossary/quality/repair、eligible memory/summary、内存 checkpoint restore。只有 synthetic model、无真实模型/凭据、无 DB 或文件 checkpoint 写入。
- `translation_pipeline_fixture.py` source-based 集成验证：原 partial 0/3 成功、repair401 失败，内存 checkpoint 恢复时只请求 1/2 且 1-based glossary/scene scope 正确重定位；HTTP503 或 duplicate mapping 触发 4→2+2，部分 repair 后仅再请求剩余单行，partial summary/未 grounded memory 不学习。完整 batch 的 hard term repair/拒绝阻塞、数字告警不触发 repair、取消下一请求边界、错误 fingerprint 不复用；thinking HTTP400→SSE fallback 保留 stream/Accept，1 logical batch/2 distinct observed attempts，其余每 mock 请求一次 observer。全部通过。
- 这里只是**C 集成 source fixture**，未运行原 Rust async worker，未声称完整 prompt 文本/fit/context tokenizer、实际 lease/atomic file/checkpoint、SQL usage writing 等已迁移；各纯函数此前实际 Rust extracted oracle 与 HTTP/usage differential 证据独立。Debug/progress/hash/217-route audit 通过；路由状态无变化，不启用生产。

### 本次迁移记录：字幕 rolling memory、parallel canonical merge 与 summary（纯核心）

- 对照 Rust `media/translation_context.rs::{clean,take,norm,mentions,field,merge_context,merge_parallel_context}`、`RUNNING_SUMMARY_CHARS`、`asr.rs::translate_batch_once/translate_batch_adaptive`、video overview/parallel wave caller、glossary protect/quality gate、原 context learning/parallel canonical terms/large summary fixtures。只迁移纯 memory/summary，调用者仍须使用原完整回复 eligibility、租约与 checkpoint fence；不凭部分修复学习原不完整记忆。
- 新 `translation_memory.c`：base 非 object 时原 default memory，保留 object 未知字段。topic/style/scene summary Unicode whitespace clean + character limits；仅从当前 source cues 或 character aliases grounded 的 name/term 学习，处理上限 2×32/64/32、保留原 row order/上限 32/64/32、归一化 identity 匹配/非空字段更新、8 个非空 aliases，未 grounded/无 target/resolution 忽略；scene_summary 优先再 recent_scene，scene_id.max(1)。Parallel merge 保留 prior canonical nonempty translated targets/topic/style 原值（包括未 trim 的原文本），新项仍学习。Running summary 按原启用/eligible gate、trim 及 2000 字符截断。
- 与 glossary 复用 ICU norm/KMP grounding（预计算当前 cues、每个候选 pattern、128MiB comparison work cap）及 canonical JSON memory parser。Base/update 各 2MiB、8192 nodes、depth32；输出同样在返回前检查 conservative escaped bytes/node/depth，避免合并后扩张不受限；旧 row identity 缓存使匹配有界，超限或 malformed row fail closed 不返回部分 memory。旧 memory rows 超上限部分原本也 truncate；不复制它们进保留数组。Unicode 版本限制沿用前一批。
- `translation_memory_core_differential.py` 以原 Rust 精确 merge/source/summary 片段与锁定 serde_json/unicode-normalization 缓存编译临时 offline -j1 oracle，328 个实际 Rust 输入与 C 一致（含原 fixtures、随机字段/aliases、Unicode/NUL、grounding、raw old canonical preservation、rows/scene/summary boundaries）。Hostile input/output byte/shape 和 aggregate search exhaustion 验证 fail closed；glossary 475 + quality 325 及 hostile guards regression 通过。无真实模型/DB/网络/文件读写，不启用 worker，路由清单不变。

### 本次迁移记录：字幕术语身份、显式词汇保护及约束生成（纯核心）

- 完整对照 Rust `media/translation_quality.rs::{validate_glossary,glossary_key,glossary_contains,protect_glossary,constraints}`、`subtitle_knowledge_write_v1::normalize_term`、`translation_context::{norm,mentions}`、ASR profile/quality/context 更新 caller、manual task glossary validation、agent/parallel candidate 检查及原 explicit_glossary_protects_memory/hard_vs_preferred tests。此单元不改 REST 写接口或持久化 memory。
- `translation_glossary.c` 复用 shared ICU NFKC/scalar lowercase/whitespace/casefold-special norm；identity 原 hyphen/underscore/space 分隔同义、最多 64 distinct mappings、非空/≤240 Unicode 字。原 Value BTreeMap raw key 字节顺序、重复 JSON 键末值，另建 normalized identity sorted index/binary search（保留 raw order 以保持优先级）。mentions 依据原 context 4000 字 norm、ASCII alphanumeric boundary（非 ASCII substring）、非重叠 KMP；保护 memory terminology/characters 排除 glossary name/source 或任意 alias 冲突，保留其他字段。
- 约束生成先硬 glossary（raw sorted first 64），再 memory terminology first64、characters first32（aliases 可 grounding，glossary 冲突优先跳过 preferred）。仅出现在当前 cue 的项、trim 词/译名、identity 去重、1-based applies_to_blocks、最多64，累计 scope IDs ≤8192 与 quality consumer 资源边界一致。防御性 batch 1024 行/16MiB raw、alias ≤64/960 bytes、catalog raw keys ≤256/960 bytes、linear mention search ≤128MiB byte-work，memory clone ≤2MiB/nodes8192/depth32、各类 rows1024；超限失败不返回部分输出。
- `translation_glossary_core_differential.py` 实际原 Rust 函数提取并以锁定 serde_json 1.0.154/unicode-normalization 0.1.26 缓存编译 offline -j1 oracle；475 个 validate/contains/mentions/constraints/protect 输入逐例对照，含随机双语术语、Unicode boundary、同义冲突、排序、别名及 hard/preferred 规则；额外超大 aliases/aggregate scope/memory shape guards。复用 quality 的 325 项 Rust 差分及 hostile guard regression；ICU 数据版本限制与前一批相同。
- 纯核心未激活 worker、model、REST、DB/file 写入；仍须完整 grounded context merge、checkpoint/lease runtime、实际字幕链路验收。路由清单不变。

### 本次复审修复：字幕质量 issue aggregate 资源隔离

- 独立复审发现原 160 constraints × 1024 scope ID 在每个 missing issue 复制 opaque source_span，及逐位置 memcmp 可重复拓展内存/CPU；原正常生成 constraints 最多 64、普通 batch 最大 50。C 改为先计费再复制：最多 8192 aggregate scope IDs、8192 issues、16MiB 保守 JSON serialized output estimate、单 opaque span 8KiB/256 nodes/深度16、累计重复 span 4MiB/65536 nodes。先按形状/字符串转义上界扫描（不先序列化大对象），只在确实缺词且需复制时测量，每次重复仍计费，不隐藏合法重复 issue。
- 线性 KMP 预计算一次 prefix table（needle normalized ≤16KiB），每个 constraint 对目标 row 的命中/失败结果缓存，重复 IDs 不重复扫描但保留原 issue 顺序/次数；累计预估比较工作 ≤128MiB byte steps，超限按错误失败并释放全部临时结果，不返回部分 warnings。非输出 opaque source 无需深拷贝/测量。
- 同一个实际原 Rust 离线函数 oracle 扩展至 325 个正常输入差分全部通过（包括重复 IDs、小 opaque Value、长重复前缀匹配/不匹配）；另 hostile guards 验证 oversized/deep/many-node span、重复 span bytes/nodes、scope/issue/output/search aggregate 超限、同一目标重复匹配缓存及 no-partial-output。Debug/hash/progress/route audit 通过；仍然 dormant，不启用 worker 或修改生产数据。

### 本次迁移记录：字幕数字语义与质量 issue 分类（纯核心）

- 完整对照 Rust `media/translation_quality.rs::{norm,canonical,numbers,missing_numbers,issues,blocking}`、`translation_context.rs::{clean,take,norm,quality}`、glossary constraint generation/保护与 `asr.rs` quality→repair→blocking→checkpoint caller。原 `semantic_numbers`、`hard_vs_preferred` tests 保持数值告警非阻塞，hard term/空译文为 error，preferred/adjacent duplicate 为 warning；本单元不生成/变更 glossary 或执行 repair。
- `translation_quality.c` 按 [ICU NFKC](https://unicode-org.github.io/icu-docs/apidoc/released/icu4c/unorm2_8h.html) 与 [u_strToLower](https://unicode-org.github.io/icu-docs/apidoc/released/icu4c/ustring_8h.html) 实现 NFKC 后逐 scalar root lowercase（非 context-sensitive whole-string），Unicode 空白折叠，context norm 的 ß→ss、final sigma→sigma 与 4000 字截断。十进制文本运算保留 ± 符号、分组/小数分隔、英文 scale、万/亿/兆、identifier hyphen，按原 sorted difference 仅 12 个 numeric warnings，不用浮点。
- 纯 quality issues 顺序对照：每行 numeric mismatch 与相邻不同原文/同译文重复告警、全部 empty translation errors、按传入 constraints 顺序 hard/preferred term 缺失；原 1-based idx（0 饱和为首条）及 Value source_span 保留；blocking 仅 severity=error 且非 number_mismatch。防御限额：每行 64KiB、1024 行、整批/归一化字节 cap、160 constraints 及每项 1024 scope IDs/240 字术语，越界拒绝不返回部分结果。
- `translation_quality_core_differential.py` 从实际 Rust 源提取以上纯函数，以锁定 serde_json 1.0.154/unicode-normalization 0.1.26 缓存编译临时 offline -j1 oracle；与 C 321 个实际 Rust 函数输入对照（原 test fixtures、随机数值/异常数字、Unicode/全角/ß/İ/Σ、NUL、adjacent duplicate、hard/preferred/empty/issue blocking）。额外 resource guards 通过，Debug 构建无新增 warning。**Unicode 版本限制**：Link ICU 76.1 与 Rust normalization crate Unicode 18.0 data 不同，新分配字符/极端 Unicode 未验证，不标完整字符集 parity。
- 路由清单无变化；不启用 model、worker、DB、文件写或 glossary/memory mutation。后续仍需原 glossary validate/constraints/protect、grounded context merge 及实际字幕质量/lease 端到端验收。

### 本次迁移记录：字幕子批次上下文投影与 checkpoint 恢复 admission（纯核心）

- 对照原 Rust `media/asr.rs::{sub_batch_context,PartialTranslation,TranslationCheckpoint,translate_batch_adaptive,atomic_write,fingerprint,selective_lease}` 及最终 checkpoint caller (revision 8/9、provider/scene/source/context/RAG/model 参数 identity)，`translation_context.rs::batch_context/merge_context/fit_batch_context`、质量 glossary fence 和原 `translation_partial_preserves_good_rows_and_rebases_constraints`、`translation_recovery_real_postgres_http`。读完原 Task→Workflow→Job 事务锁、lease clock recheck 和临时文件原子替换；本单元明确不写文件/DB、不生成 identity。
- `translation_checkpoint.c`：纯 sub-batch context clone，0-based [start,end) 子片段内 hard constraints 的 1-based ID 筛选/重定位；绝对 ID 的 translation examples 过滤不重定位，global batch 起止、scene offset/count，cross-scene boundaries 按实际交集截断、首有效 scene 替换、running summary 非空更新；其余 JSON 原样。对照 Rust 可变 Value 索引缺失 scene 会写 null 的细节，保持 DTO；malformed coordinate/overflow fail closed，不复现 Rust panic。
- 纯 checkpoint 解析：partial revision=2 + identity/count/每行 Unicode≤6000，保留原空行和 update/summary；final revision=8（单并发）/9（多并发）+ identity/count/全部 trim 非空，原 memory/summary defaults。严格原 serde known duplicate rejection、unknown field 忽略、nested Value last-key、positional sequence 支持/长度与默认值。过期/关闭 resume/坏 JSON/超大输入均视为正常 cache miss；防御性 8MiB 和 1024 行上限，final 原本未设读取限额。新 partial DTO 默认空行、null update、空 summary。无 checkpoint 原子写、lease、glossary merge 或真实 worker。
- `translation_checkpoint_core_differential.py` 实际从当前 Rust 源提取 `sub_batch_context`、serde 两 structs 与原 restore filters，锁定 serde/serde_json 缓存编译临时 offline -j1 小 oracle（非整个 Rust 后端），对照 C 共 175 个真实 Rust 函数输入；还验证 malformed coordinates/overflow C-only fail closed。和上一批纯 parser/adaptive regression 同跑。路由清单无变化；生产启用仍需原模型/租约/文件 fence/质量与上下文 merge 端到端验收。

### 本次迁移记录：字幕回复解析、局部修复校验与 adaptive 队列核心（暂不启用入口）

- 完整对照原 Rust `media/asr.rs::{translation_json,parse_translation_value,missing_runs,repair_translation,translate_batch_once,translate_batch_adaptive,can_shrink_translation,sub_batch_context,persist_partial_translation,selective_lease}`、`PartialTranslation` revision/fingerprint/schema、`translation_context` summary/update gate 与原 `translation_json_wrappers_are_strict`、`translation_partial_preserves_good_rows_and_rebases_constraints`、`rejects_duplicate_or_missing_translation_indices`、`translation_recovery_real_postgres_http`。前端/API config 的默认 batch 上限 50/选择性重译 500；C 核心防御性上限 1024 rows、16MiB reply，不接受任意大数组。
- `translation_batch.c` 纯 parser：仅单一 JSON object，兼容原 trim/BOM/think/JSON fence，last-key canonical，索引必须 unsigned 整数/在范围内/不重复，保留独立合法行，缺失/非字符串文本空行，Unicode 字符截 6000，字节长度保留内嵌 NUL。不从部分回复学习 summary/context（`context_eligible` 基于原回复，repair 不得追溯赋予资格）。repair 仅影响有效 issues 中非 number_mismatch 的 1-based indices；返回映射 0-based，拒绝未授权行/重复/空文字，只有全 missing_translation issues 才容许局部 repair 遗漏，保留其他行不变。
- 自然 C owned ranges queue 实现纯 adaptive 调度：首次只请求 missing contiguous runs；preferred_width 限制；可恢复错误二分/减宽；部分 repair 只重新排缺失区间；整批仍空二分，单行仍空或关闭 auto-shrink 则失败；预算 n*4 与原一致。API 不做网络、checkpoint、收敛判定/质量规则/租约检查；caller 保留原事务 fence、summary/context merge 和 error classification，防止已有行重复请求。调用方必须只对当前 active range 更新已校验 rows，settle exactly once。
- `translation_batch_core_differential.py` 从仓库实际原 `asr.rs` **提取代码片段并编译运行** `translation_json/parse_translation_value/missing_runs` 及 `repair_translation` 的纯映射片段，使用锁定 serde_json 1.0.154 缓存的临时 Cargo offline -j1 oracle，不重编整个 Rust 后端；与 C 比对 253 个真实函数执行输入（含随机、wrapper、重复/错误索引、Unicode/NUL、partial context gate、repair 边界）。另 9 个原 adaptive fixture/guard 调度预期与 C 一致（source-based，不宣称执行原异步 worker）；Debug build/hash/progress/route audit 通过，无真实外部模型、DB 或生产操作。
- 路由清单不变；尚未迁移 sub-batch context/rebased constraints 的完整 merge、质量检查、checkpoint 文件写入、真实模型 worker 及 lease、cancel 等 integration，不启用 C subtitle HTTP 或后台执行。

### 本次迁移记录：共享字幕模型 thinking fallback 与 retry 纯策略（暂不启用入口）

- 对照 Rust `media/asr.rs::{translation_chat,translate_batch_once,translate_batch_adaptive,check_translation_prompt_budget,translation_json,selective_lease,repair_translation}`、`providers.rs::resolve/apply_openai_options`、`ai_usage::{chat_json,chat_json_traced,chat_json_inner}`、`translation_trace.rs` 的 lease/cancel、原 `thinking_real_postgres_http` 和 `translation_recovery_real_postgres_http` 实机 mock；完整保留单次 inner fallback 与 outer batch retry 的不同责任，不把 Groq/Whisper 的规则混入翻译模型。
- `model_translation.c` 复用现有 shared model client/provider/usage 接口。用 [yyjson mutable object API](https://ibireme.github.io/yyjson/doc/doxygen/html/api.html) 经 canonical payload 构造原思考请求：stream 与 Accept SSE，Cerebras parsed reasoning + max_completion_tokens，不附加不支持的 OpenAI fields；OpenAI scoped fast/reasoning options 保留原顺序。仅首次、thinking enabled、非 Cerebras、明确 typed HTTP400 enable_thinking rejection 触发第二次，删除两 thinking fields，保留 stream/Accept/其余 payload。每个已观察完成实际请求通知一次 observer，terminal 重复 poll 无重复事件，telemetry fail-soft；下一次请求延至下一 poll，可在 fallback 之前取消、检查 lease。初始和结束时 secret 生命周期受控，仍由共享 client 强制 numeric-loopback。无真实模型路由。
- 纯 `vr_model_translation_retry_delay` 保留 outer batch 的 max_retries clamp 1–5、network/read 或指定 HTTP 429/500/502/503/504 退避 1/2/4/8s，已含有效 content 的单行 mapping/parser failure 等待 2s，其他不重试。调用者负责单行判断、延时、lease/cancel、上下文预算、批次拆分与恢复，不在 inner helper 偷做。
- `model_translation_core_mock.py` 在隔离 PG18 guard + 本地 HTTP mock 精确重现原 Rust unit 四调用/四用量事件序列，并验证无条件 fallback 禁止、second rejection、取消前/两请求之间、重复 terminal poll 不重复 write、Cerebras/OpenAI option order 及故意 DB 拒绝时 final result 仍成功；纯策略穷举状态/HTTP码/配置次数。这里是原 Rust source/unit fixture 对照 C 状态机，**不声称重新运行了 Rust worker unit**；实际 Rust API/HMAC HTTP/SSE/usage 差分由现有同链路 regression independently 验证。
- 路由状态无变化；未启用字幕 worker、实际模型 HTTPS、跨线程 lifecycle/lease/trace、outer batch parse/quality/subdivision。后续集成须在每轮 poll/等待/写入前检查相应 workload cancellation 和事务 fence，observer DB writes 不得阻塞 HTTP reactor，且取消或 local setup failure 不虚增已完成网络尝试。

### 本次迁移记录：共享模型每次调用用量及定价写入核心（暂不启用入口）

- 对照 Rust `ai_usage.rs::{provider_name,counts,estimated_cost,reported_cost,save,chat_json_inner}`、`settings::effective`、`agent.rs::reported_cost` 调用、原 `ai_usage_events` schema/foreign key、价格配置及失败分支。现 C `publish_draft.c::usage_token_count/estimate_title_usage_cost/record_title_usage` 专用路径在首字段为 0/负数时 fallback 不同；不直接替换已迁移功能。
- 新 `model_usage.c` 共享 typed result：原 i64 token aliases、clamp/saturating sum、只在原 reported unsigned 两计数均合法时计算 reported cost；provider:model 优先含 null/类型错误覆盖，缺失价格为 NULL，double ties-to-even 及 Rust i64 边界饱和。仅写 canonical host/provider、截断至 Unicode 255/96 字的 model/operation、task FK、状态/延时/计数/价格/固定 error type 与脱敏 error message，不写 prompt/response/credential/endpoint path/query。
- SQL 复用 DB pool 的 [libpq PQexecParams](https://www.postgresql.org/docs/18/libpq-exec.html) 分隔参数/NULL 语义，独立单次 insert；价格读取失败仍尝试写 NULL cost，insert 失败不改变模型结果，caller 不得盲目重试或在 HTTP reactor 内阻塞等待。pending/cancel/local setup 尚未定义 usage 事件，不当作实际网络 attempt。
- `model_usage_core_differential.py` 使用随机隔离 PG18+DB guard、假凭据与本机 model mock，实际 Rust orchestrator 和 Subtitle HMAC 各 23 类 per-attempt row 对照（除随机 id/created_at/latency，latency 非确定性）：primary zero/negative、alias 型别、饱和、qualified price precedence、ties-even、i64 边界、缺失计数/价格和错误行；reported-only 边界独立按原 Rust 函数语义验算。另验 Unicode label/host-only/task FK/不保存 URL credential，触发器故意拒绝 INSERT 时 Rust 和 C 模型结果成功且无 usage 行。无外部模型和生产 DB。
- 路由清单无变化。共享 writer dormant；后续异步 runtime integration 须落实 per-attempt exactly-once 调用、有限 DB 闭包/statement timeout、trace/lease、生产 HTTPS 和整体测试，尚未替换 draft 私有 writer 或启用其他 AI HTTP 入口。

### 本次迁移记录：共享模型 HTTP/SSE transport 核心（仅隔离 loopback，不启用入口）

- 对照原 Rust `ai_usage.rs::{chat_json,chat_json_observed,chat_json_traced,chat_json_inner,decode_chat_envelope,rejected_field,bounded_error,numeric_retry_after,provider_name,counts,estimated_cost,reported_cost,save}`、`media/translation_trace.rs` 全部 trace/lease fence/16k 字边界、`subtitle_translate_test_v1.rs`、`error.rs` 的 502 脱敏及原 ai_usage_events schema/unit tests。C 按原内容/状态语义设计，不照搬 Rust 实现。
- 按官方 [libcurl multi](https://curl.se/libcurl/c/libcurl-multi.html)、[bounded write callback](https://curl.se/libcurl/c/CURLOPT_WRITEFUNCTION.html)、[timeout](https://curl.se/libcurl/c/CURLOPT_TIMEOUT_MS.html)、[protocol allowlist](https://curl.se/libcurl/c/CURLOPT_PROTOCOLS_STR.html)、[security](https://curl.se/libcurl/security.html) 使用单请求 multi handle：caller-owned 非阻塞 poll(0) 或最多 100ms 等待、总截止时间、取消主动移除 handle、清理认证 header 与请求缓冲；初始 scope 强制 numeric HTTP 127.0.0.1:port，不连接真实 HTTPS/其他地址、不走 proxy 或 redirect。请求/响应 hard cap 16MiB，调用者可设更低预算；400 错误 body ≤16KiB，其余非成功及超大声明 Content-Length 在 header 结束时即停止。
- 纯解析原 OpenAI line-oriented SSE 约定（不宣称完整浏览器 [EventSource](https://html.spec.whatwg.org/multipage/server-sent-events.html)）：UTF-8、CRLF、逐行 data、最后 usage、text string/array、stop/DONE、拒绝 incomplete/tool_calls/content_filter/length/error，略过无效 event/心跳，保留 final content 不输出 reasoning；普通 JSON 使用现有 canonical parser（重复键最后值），SSE usage 同样规范化。typed 结果区分 Transport/Http/Oversized/Read/InvalidJSON/Cancel/Local；仅暴露 status/retry-after/typed rejection，不输出原上游错误文本。非流式 envelope 仍是内部值；严禁直接透传外部。
- `model_client_core_differential.py` 隔离 PG18、实际 Rust orchestrator 与 Subtitle HMAC 各 25 类真实 HTTP 请求/状态/usage counter 对照，mock Bounded JSON、split SSE、stop/DONE、错误/超大/截断/redirect、重复键以及 synthetic Authorization 一致，无真实模型 API。独立 C loopback 验证 timeout、cancel、连接拒绝、非法 endpoint 和同一 caller thread 下快慢两请求互不阻塞/取消。Rust 502 公共响应保持脱敏，C typed 400 classification 对应原 Rust unit tests。Python mock 端不显示取消造成的预期 socket reset。
- 路由清单未变化；尚未迁移共享 DB 用量写入/定价、带 lease 的 reasoning trace、外部 HTTPS/真实异步 resolver 安全策略及服务级 in-flight cap/shutdown，不能挂载生产 HTTP 或 worker。canonical serializer 深度/输出限额和极端 URL 差异之前必须复核，caller integration 必须保持取消和脱敏。

### 本次迁移记录：共享模型 provider resolver 核心（不启用入口）

- 完整对照 Rust `providers.rs::{read_catalog,selected_model,validate_selection,resolve,endpoint,decode_secret,TranslationProvider::apply_openai_options}`、`settings.rs::effective`、`secret_compat.rs`、`subtitle_translate_test_v1.rs::{validate,test,message_text}`、原 provider unit tests、`subtitle_translate_settings_v1.rs`、`subtitle_management_v1.rs` 的调用与原 app_settings schema、前端 `src/web/src/api/translate.ts`、`SettingsAutoPage.tsx`、`ModelChoiceSelect.tsx`。原 C `publish_draft.c::load_provider` 为标题专用，缺少全局继承、字符串精确 token 数、完整 provider fields，暂不切换已部署兼容入口。
- 新 `model_provider.c` 提供共享内部 typed resolver：有效 profile/catalog JSON 快照作为输入，选择独立或继承 ID、拒绝过时/缺失模型、200 provider cap、OpenAI/Cerebras API type、精确 token budget 与原默认值/clamp、复用现有 Fernet/dbplain secret compat（清理私密内存、不序列化）、HTTPS 或 HTTP loopback URL 与 path suffix，provider scoped fast/reasoning options。NUL 字符串 fail closed；libcurl 与 Rust URL parser 极端规范化差异、secret_compat 原有限制留作后续安全验证。
- `model_provider_core_differential.py` 实验使用隔离 PG18 实际 Rust orchestrator 和 standalone Subtitle HMAC 两入口，每入口 22 类请求，C harness 与 Rust 本机 mock 的 URL/path/query、Authorization 有无与 synthetic token 匹配（不输出密钥）、最终 JSON model/options、错误 precedence/状态完全匹配；另测继承/显式选择及 catalog cap。无真实模型请求，无 C HTTP 入口、无用量写入、无生产访问。
- 路由清单无变化；只完成纯 resolver 核心。后续统一 DB snapshot、draft/category prompt/options 使用、异步 HTTP 及 cancellation、无 redirect、用量/Pricing、SSE 和异常 URL 差分后才启用相应 C HTTP。不能将该核心冒充完整推理工作流。
### 本次迁移记录：YouDub/MOSS 原生运行状态（两个 GET 部分迁移）
### System resources test-only native Linux parallelism estimate
- 对照原 `cpu_cores` + Rust std 官方 Linux affinity/cgroup source（实际 rustc1.96.1），native fixed cpu_set_t/count/min quota/sysconf fallback、v2 controller+祖先 quota floor/literal-space/early-stop、v1 优先/default mount/mountinfo bind-prefix，approved injected mount FD only。私有 synthetic 整体 /proc/self + cgroup、仅测试子进程 affinity pin，24 actual installed Rust/C exact、5 C-only traversal/symlink/FIFO/cap guards+pure fallback，ASan/UBSan mounted（LSan requires real own /proc/task）、独立 synthetic FD-only LSan 通过。无真实 host cgroup/proc/GPU、未链接 runtime，仍待 live trust/deadline/parallel sampler/WS 等，详见 SYSTEM_RESOURCES_PLAN。

### System resources 有界 native local FD collector
- 原 `cpu_sample/cgroup_memory/cpu_cores` fixed paths 原始逻辑，test-only fd-relative native collector（trusted injected proc/cgroup FD、nofollow regular/nonblocking、v1 parent guard、cap+1、valid first stat 后 50ms、monotonic deadline/cancel、v2 valid skip v1、missing null/fallback）。5 actual Rust/C private synthetic mount snapshots incl inotify-coordinated dynamic CPU exact，cancel/deadline/FIFO/symlink/oversize/missing 安全，ASan/UBSan 通过，复用到 prior envelope/API fixture 全回归。原 available_parallelism 注入，live kernel FS trust+native affinity/真实 parallel collectors/PMU/WS blockers，仍未接入 production route，不读真实 host proc/GPU 或实际磁盘命令。

### System resources 独立 test-only LWS API fixture
- 独立测试 binary 在新 private user/mount/PID/network namespace，仅 lo 随机端口，synthetic marker/token，reviewed cache worker off-loop 实际读 mounted synthetic proc/cgroup（50ms CPU pair）和 fake df/NVIDIA。原 Rust full synthetic oracle 精确 JSON/event，4 concurrent caller 共用一次 delayed sample，第5个503，health <0.5s，fixture auth401/404，TTL 后断连 discard/retry、新活跃采样 shutdown/drain；ASan/UBSan 通过，原7 full envelope 重跑精确。实际 production server/registry 未修改，仍 not_started/501，不以伪造 GPU null 成功代替。真实可信 adapter/parallel probes/PMU incremental/ordinary auth+real WS lifecycle 等 blockers 仍保留，见 SYSTEM_RESOURCES_PLAN。

### System resources 完整 synthetic envelope + shared cache 验收
- test-only 组合前述 local/GPU/readiness/cache，补原 Intel metadata/available/usage/detail DTO 和 `realtime.rs` resource event shape。实际原 Rust `sample_uncached/gpu_sample/nvidia_sample/disk_sample/cuda_readiness` 提取（仅 synthetic path/clock/PMU buffer/PID map）与 C 7 个完整 DTO+event 精确；私有 user/mount/PID namespace synthetic proc/cgroup、fake df/NVIDIA、synthetic Intel metadata/symlink，原 C bounded command adapter；HTTP-like 与 WS-like 2999ms 共用同一生成 snapshot/token（一次 sample）。ASan/UBSan 通过，无真实 GPU/host cmdline/readiness/DB/API/WS。实时可信 adapter/并行采样/PMU chunk/HTTP auth+WS lifecycle 尚未迁移，仍 not_started，见 SYSTEM_RESOURCES_PLAN。

### System resources test-only 有界共享 cache 协调器
- 原 `sample/nvidia_sample` 3s shared device-key mutex、10s independent NVIDIA null cache、`realtime.rs` 同源采样，C synthetic-only 单 worker FIFO（≤8 total）、completion timestamp/strict TTL、cancel/timeout/queued prune/active 实际占用、stop/drain/handle refs。原 TTL/key condition 15 exact Rust token oracle，8 并发 caller 共用、distinct FIFO/错误/null/deadline/late result、非配合 callback 关闭生命周期；5 次真实线程回归、ASan/UBSan/leak/TSan 均通过。C BUSY/timeout 更保守，不虚构 runtime full snapshot；无 DB/GPU/HTTP/WS/实际采样，完整并行 sampler/cache integration/PMU streaming 等待后续，见 SYSTEM_RESOURCES_PLAN。

### System resources 纯 CUDA readiness 与 Intel cache key
- 原 `cuda_readiness` 与 `sample` setting/device key 原 Rust 提取函数（注入 synthetic file/time/env）对 C 51 exact readiness、76 exact key vectors，age 0..300/future/extreme int、UTF8/size/duplicate-last/原 fresh fields/stale override、bool/Unicode whitespace/invalid env/untrimmed。唯一显式 oversized late-invalid UTF8 差异：两者 ready null，C bounded cutoff invalid_probe vs Rust whole-read probe_not_available。test-only marker/nofollow file 拒绝 symlink/unmarked，ASan/UBSan 通过；不读真实 /run 或 GPU、不运行 repair、不接入 DB/cache/HTTP/WS。全部 acceptance 见 SYSTEM_RESOURCES_PLAN。

### System resources 仅测试的 GPU public projection
- 原 `nvidia_rows`/first64 process/role 和 `pmu_engines`/second buffered JSON loop actual Rust oracle 精确差分 19 NVIDIA +45 Intel synthetic vectors，128KiB/512KiB cap、UTF8、duplicate-last/sorted engine names、unit%/busy 0..100、仅 public fields，无 raw cmdline/client 信息；ASan/UBSan 通过。Intel 完整 live chunk state/timeout、GPU metadata/cache、CUDA 和 HTTP/WS 尚未迁移；未启用接口或实际 GPU，详见 SYSTEM_RESOURCES_PLAN。

### Diagnostic command test-only PID ownership 审查修复
- 对照 approved downloader `waitid(P_PID,WEXITED|WNOHANG|WNOWAIT)` ownership。区分 running/exact exited/ECHILD 或错误 identity，pid<=1 拒绝，cleanup 前二次确认，不可确认则不发任何 signal、返回 unavailable；保留 sole waiter 条件。私有 PID namespace 实际 external reap hook 模拟首次 observation/最终 cleanup/ECHILD、mismatched si_pid、pid1，所有无 signal trace，独立 sentinel 活存，旧 fake command/role/group/cancel 安全及 sanitizer 回归通过。仍 test-only，不接入真实服务。

### System resources 仅测试的有界 diagnostic command adapter
- 原 `system_resources.rs::host_command/nvidia_sample` 固定 df/NVIDIA argv、2s/128KiB capture、UTF8、空成功/非零错误；test-only C synthetic private mount/PID namespace adapter，LC_ALL=C/no shell/closefrom/process group/cancel/WNOWAIT 安全回收。实际原 Rust 提取函数 C 12 个 fake binary output 决策精确，12 synthetic role-only 分类精确，descendant/closed stdout/cancel/env/fd/marker 安全测试及 ASan/UBSan 通过。不读取实际 cmdline 或 GPU、未链接正式 server；Intel streaming、NVIDIA CSV+cache、readiness、HTTP/WS 仍待完成，详见 SYSTEM_RESOURCES_PLAN。

### System resources 第一阶段已验证的纯 DTO
- 原 `system_resources.rs` CPU/mem/cgroup/disk、settings cache/realtime 及 frontend 完整审查，见 [SYSTEM_RESOURCES_PLAN.md](SYSTEM_RESOURCES_PLAN.md)。test-only local projection 精确比较实际原 Rust 提取函数与 C 11 个私有 mount namespace synthetic /proc/cgroup + fake df，核验 Linux counter、overflow/reset/null、quota/fallback、UTF8/磁盘单位和缺值；ASan/UBSan 通过。没有 HTTP/WS/DB/GPU/真实磁盘命令，GPU/cache/deferred adapter/完整 envelope 待完成，route 仍 not_started/inventory_only。

### Native SAU test-only canonical subset/equality
- 复读原 `sau_check_native_v1.rs::canonical/import_account` 的完整 queued+active+pending+exact credential bytes 去重边界。本批只 synthetic canonical 子集：嵌套排序/duplicate-last/默认 origins/compact escapes/整数，严格拒绝所有浮点、指数、-0、溢出整数（不得错误去重）。固定 1MiB 输入、16MiB parser pool、2MiB output cap、清理 scratch allocations；C 比较完整 canonical bytes，hash 仅测试，不回传原内容。121 supported digest/length 原 Rust oracle 精确、13 fail-closed 数字、15 错误、6 equality；完整数值 parity 未完成，尤其 cookie expiry float 常见，不能启用 import。不连接真实 credential/account/DB/外部服务，不增路由；见 SAU_POLICY_PLAN。

### Native SAU 仅测试的 import JSON shape
- 复读原 `sau_check_native_v1.rs::canonical/import_account` 和原 `sau_check_native_v1_isolated.py`，新 test-only yyjson shape helper 仅返回决策、不回传 canonical credential string。1MiB raw cap、UTF8 JSON、原递归深度、object/cookies/origins array、duplicate-last/exact decoded key，135 个 synthetic 实际 Rust 提取函数 C 差分通过（显式使用本地现成 serde_json rlib）；ASan/UBSan 和全 C build、route audit 通过。保留 canonical serialization/dedupe、multipart、内存安全清理、credential storage/account transaction、runtime 和 raw admission 待迁移，详见 SAU_POLICY_PLAN。不链接 active server，不增路由，不访问真实账号或凭据。

### Native SAU 后续纯校验与风险分段
- 原 check/login/publish 及 worker 事务/锁/启动/中断/重复提交契约和对应隔离测试分段见 [SAU_POLICY_PLAN.md](SAU_POLICY_PLAN.md)。本批仅 test-only 名称与 login config 纯校验，原 Rust `name`/`LoginConfig::from_env` 函数原样抽取微型 Rust oracle，113 个 C/Rust 精确向量通过；没有应用、真实环境、凭据、数据库、浏览器或网络调用，未链接 live server。保持尚未实现的 mutation routes/flags 不变；raw URI canonicalization 和 worker no-replay 等 cutover gate 仍阻塞。

### Native SAU 独立登录会话状态只读

- 复读 `rust/src/bin/videoroll-sau.rs`、`sau_account_native_v1.rs::router/authentication/SauState`、`sau_login_native_v1.rs::get/dto`、`error.rs`、operation_inbox schema/active unique index、`sau_login_native_v1_isolated.py`、`sau_login_realtime_isolated.py` 和 `contract_parity_64.py`。GET 不依赖 login enable 开关，固定按 UUID + rust-sau-login engine 查 durable state；原 Start/Cancel/worker 并未迁移。前端经 orchestrator proxy，不直接访问 standalone sidecar。
- C 扩展独立 SAU 两 slot DB read worker：仅 SELECT 公共 DTO 八字段，SQL JSON projection 不读账号表凭据、不回传 request snapshot/result private 字段，默认 state starting、缺值 null、chrono UTC 格式；原 HMAC 鉴权先于 UUID extractor，不调用浏览器或上游，不修改 DB。相同 3s SQL deadline，4MiB response cap；共享 account/session quota，HEAD 无 body。
- 实际 standalone Rust/C 隔离 PG18 synthetic pending/completed/wrong-engine 行，精确 JSON/status/Content-Type、UUID 常规/大写/紧凑/braced/URN、非法 UUID、404、鉴权、query 忽略、编码 %3F/%00suffix 拒绝、账号与 Operation Inbox 并发锁定仍可 health/503；保留 DB 原样，synthetic 私有字段不外泄，无外部进程/真实账号。POST/DELETE 仍 501。LWS 在 callback 前 slash/dot canonicalization 的全局已知 cutover blocker 未解决；不宣称 raw wire 完整契约，仍 inventory_only，不部署。

### Native SAU 审查修复：HMAC 字节边界与 HEAD

- 审查要求 `lws_hdr_custom_length` / `lws_hdr_custom_copy` 精确长度一致且拒绝 embedded NUL；使用原 Rust missing/empty →401、present invalid →403（LWS parser 前置拒绝/断开安全），避免 `strlen` 截断正确 HMAC prefix。实际 raw wire synthetic token+NUL/suffix、prefix NUL 和超大 header 均未授权，并确认普通 token 成功。
- 实际 Rust 原 HEAD 错误（401/403/400）只有原 GET content type/length header，无表示内容；旧 C 错误发送了 GET body。仅 native SAU HEAD 修正 auth/query/worker busy/立即 allocation error，复测 raw HEAD 内容长度、media type、零 body 和 503 饱和。完整 standalone exact DTO、并发及原 HTTP 回归通过。不增路由计数，无真实账号/凭据/服务。

### 本次迁移记录：独立 Native SAU health / accounts 只读服务

- 原 Rust 独立二进制 `rust/src/bin/videoroll-sau.rs`（非 orchestrator 代理），完整对照 `sau_account_native_v1.rs::{SauState::new,authenticate,authentication,health,social_platform,list_accounts,account_json,start_native_checker,router}`、schema accounts、`outbox_dispatcher.rs::native_only`、`sau_account_native_v1_isolated.py`、native deployment health 和 SettingsPublishPage account DTO 调用路径；检查原 native check/login/publish 与 browser outbox 的独立边界，不迁移任何账号操作。
- C CLI `videoroll-c service social-publisher` 专用 DB + 非默认 HMAC secret + `VIDEOROLL_V2_SAU_BIND` 默认 127.0.0.1:18087，原 exact true container-bind opt-in，拒绝配置 native check/login/publish/browser outbox true（尚不支持，不虚构健康），不依赖 orchestrator token/storage。不启动浏览器或后台 checker。独立 dispatch GET/HEAD /health public {status:ok,driver:sau}、GET/HEAD /accounts HMAC；其它原 SAU 操作授权后明确 501、不读取 mutation body，不曝光 admin routes。
- `sau_native_read.c` 原 platform 白名单/Unicode trim/case/empty filter/排序，查询显式 DTO 字段（绝不查询 secrets_encrypted/storage_state），chrono UTC timestamp 0/3/6 小数位及 null，独立两 bounded async worker / SQL 3s timeout / 4MiB HTTP limit；无修改数据库。
- `sau_native_read_differential.py` 实际 Rust/C standalone 隔离 PG18 random IPv4/IPv6 loopback，仅 synthetic accounts，完整 JSON/时间/权限/filter/duplicate/NUL 拒绝、Bili 排除和 inactive 保留、restart、无 fake credential 输出和 DB 不变。锁定 disposable accounts 表，两读取在途 health responsive，第三 503，解锁结果相同。C unsupported flags/secret/非 loopback gate 负向，未在 host wildcard bind 或真实 SAU 上测试。health/list_accounts 两条 implemented / inventory_only；其余登录/check/删除/publish 保持 not_started，原 72 legacy adapter 数不变。不部署。

### Egress resolver 生命周期（纯离线 fixture，仍未启用 fetch）

- 逐项对照 Rust `egress_gateway_v1.rs::endpoint`（16 个实际阻塞任务 permit、spawn_blocking 捕获 permit、即使 HTTP future 超时也不提前释放、保留 resolver preference 且 mixed/private 全拒绝）与 `fetch/fetch_http` overall deadline；尚无真实 libc resolver 或 dial。
- C dormant `egress_resolver_stage.c` 注入 fixture callback，独立 worker/caller 引用、immutable target、绝对 monotonic deadline/nonblocking poll、16 上限和 late result 拒绝；实际 callback 返回后才释放 worker-owned 状态/slot，shutdown stop/drain timeout 时不允许 free，保留 caller handle；literal shortcut 不需要 DNS。当前 saturation 返回 BUSY，与 Rust queued wait 不同，未来接入必须明确 bounded queue/deadline策略。
- 私有 network namespace `vr_egress_resolver_stage_test` 通过取消/超时后仍占 slot、实际返回后回收、16满/17拒绝、stop/drain/拒绝过早销毁、混合/IP/port/empty/excess/失败/改 target、late result、literal、caller handle after pool destroy；另五轮重复及 GCC ASan/UBSan/leak 测试。仅测试链接，无 DNS/socket/transport/server symbol，详见 EGRESS_POLICY_PLAN.md。POST /fetch 仍 not_started 501，无路由计数变化、不部署。

### Egress SSRF 基础策略（纯离线，未启用 fetch）

- `EGRESS_POLICY_PLAN.md` 记录原 Rust 从鉴权、JSON、URL、IP/all-DNS、pinned dial、跳转、body/headers 到 research adapter 的完整行为与剩余 transport 安全门槛。C `egress_policy.c` 只进入独立测试库/程序，不链接服务或 HTTP，不含 DNS/socket/curl_easy transport；仅语法候选、纯 IP/all-answer 校验和保守 header/JSON 限额。
- 实际 `vr_egress_policy_test` 私有 network namespace 通过；nm 检查无 socket/getaddrinfo/connect/curl_easy 引用。比 Rust 更严格的 URL/header/IP policy 明确列出；非实际 Rust/C transport 差分。POST /fetch 仍 not_started / 501，不增加路由计数或对外开放、不部署。启用前必须独立验证 DNS pinning、socket peer/TLS、代理/redirect/总截止/流式截断及完整 SSRF 边界。

### 本次迁移记录：独立 Egress 健康与启动边界

- 编码前对照 Rust `rust/src/bin/videoroll-egress.rs` 独立启动、`egress_gateway_v1.rs::{EgressState::from_secret,EgressState::check,health,fetch_http,router}`、原 `egress_gateway_prod_guard.py`、`egress_gateway_v1_isolated.py` 和 native deployment health 验收。该服务没有前端直连、无 DB/admin API 依赖，只迁移启动/GET health；不迁移 generic fetch、DNS/SSRF 等。
- C CLI `videoroll-c service egress-gateway` 使用专用 `VIDEOROLL_V2_EGRESS_BIND`（默认 127.0.0.1:8020），非 loopback 仅原精确 true opt-in；沿用已有 C 非默认且至少16字节 trimmed secret 安全约束（比 Rust 更严），不需要 DATABASE_URL/storage/API token，无连接池。不启动任何系统服务。独立 dispatch 仅 GET/HEAD /health，POST /fetch 先验 HMAC 再明确 501，拒绝所有 API/其它路由；不读/缓冲 fetch body、不出站、不开放通用代理。保持原有 CLI 与其它服务角色。
- `egress_health_differential.py` 实际 Rust/C 随机 IPv4/IPv6 loopback 端口、无 DB/实际 fetch、默认 secret/非法 bind/错误 gate 拒绝、HMAC 空/错/缺失和 auth-before-body、GET/HEAD/405/404、正确 HMAC 501（Rust malformed JSON 422，明确未迁移）；真 opt-in 的 wildcard bind 仅在验证私有 user+network namespace（唯一 lo）中测试。标 health implemented，fetch 仍 not_started / inventory_only，无生产开放或部署。

### Rust 原生扩展：SAU 健康代理（不计入 217 条 Python 旧清单）

- 原 Rust `social_accounts.rs::health` 由 `router/core_router` 同一鉴权路径提供 `GET /api/v1/settings/publish/social/health`，固定 GET SAU /health，不是本机 /health 或独立 social_publisher 服务；完整原 `call/trusted_sidecar/sidecar_resource/service_token`、config/error、`sau_publish_isolated.sh` 特定测试已核对。前端当前无直接调用该健康端点。
- C 仅精确 orchestrator GET native descriptor（同一 auth，不添加 legacy 清单、不开放其他 method 或独立 sidecar），专用固定 health wrapper，使用已验证的 SAU origin/HMAC/30s/256KiB/no proxy/no redirect 和两 slot 异步 worker；不透传 query、不改数据库。真正 /health 仍独立非 SAU 探测。
- `social_accounts_differential.py` 实际 Rust/C PG18 + 本地 fake SAU 比较健康成功/权限错误/404/409/302/503/损坏及超限 JSON、固定 GET+HMAC+无 body、恶意 query 不转发、错误配置无 call、相同 quota/连接关闭回收、本机 readiness 独立；无真实 SAU/账号，未部署。此扩展单独记录，不增加 217 的分母或已实现条数，不宣称全契约验证。

### 本次迁移记录：B 站公开热点和活动发现

- 编码前逐项阅读 Rust `bilibili_discovery_v1.rs::{QueryArgs,upstream_base,client,upstream,ranking,activities,label,n,public_link,image_link,fetch_ranking,fetch_activities,cached_value,old_value,feed,read,router}` 和 `bili_activity.rs::{positive_id,bounded,active_public,get_json,public_catalog}` 的原共享缓存/SQL、认证/配置、原 `bilibili_discovery_v1_isolated.py`/Rust parser tests 及 React BilibiliDiscoveryView DTO/refresh；发现页公开目录不建立账号投稿资格，不将目录 id 用作 mission/topic。
- C `bilibili_discovery.c` 使用 libcurl 固定公开 ranking/popular/activity 端点，原 UA/Referer/Accept、无 cookie/代理/重定向、4s connect/8s request、1MiB rank/256KiB page、40s 总目录截止和 50 页上限；测试 origin 只允许原明确 opt-in 固定 loopback 18196。保留原 UTF-8 trim/字符上限、排名防重复/path/host 安全链接、活动筛选、短页/重复签名、敏感字段排除，仅返回 unknown eligibility。C 对浏览器不一致的控制字符/反斜线链接、非 canonical test origin 和极端日期/缓存体积使用更保守安全边界。
- 进程级 rank TTL 300s/force cooldown 60s/stale 3600s，原 PG app_settings SHA256 origin key、公用 raw rows 字段、版本递增和 partial/stale 无覆盖；独立一 worker quota、event loop timer 返回、取消/关机清理 rank cache，SQL 本地 3s timeout，目录请求不持数据库连接；仅写原公开缓存、不变更任务/账号/投稿。C HTTP 既有 4MiB output、16MiB shared cache cap，不冒充无边界兼容。
- `bilibili_discovery_differential.py` 实际 Rust/C 隔离 PG18 + 固定本地 fake upstream：auth/query wire、排名/活动 DTO（只对各自采样 timestamp 浮动容忍）、双进程共享缓存/schema/version/cooldown/force、fallback/partial/stale/expiry、重复签名及 50页/1000行、健康/并发/断开回收、invalid test gate 不出站。没有真实 B站网络/账号；inventory_only，未部署。

### 本次迁移记录：Index-Echo 运行状态（完成两个 GET）

- 编码前对照完整 Rust `youdub_control_v1.rs::{status,echo_service_state,get_native,get_settings}`、`media/dubbing.rs::{echo_selected,echo_path,echo_model_revision,echo_selected_revision,echo_revision,echo_installed,echo_url,echo_health}`、`settings.rs::effective`、原 schema/worker count、frontend DTO/auth；不同于 YouDub，Index-Echo 只计算特定 native running/awaiting 状态，开关仅当原 gate state 为字符串 paused 时禁用，必须有真实 healthz 证据才报告 GPU loaded。
- C `index_echo_status.c` 使用 POSIX spawn 官方接口固定 `/usr/bin/systemctl show videoroll-index-echo.service --property=ActiveState --value`，不启停/控制；独立 worker 内最多 3s/4KiB，独立 process group/关闭继承 fd、超时/关闭后 kill+reap；保留安装路径/2B/9B/model-selection 和 revision fallback, Unicode trim。libcurl 仅固定 127.0.0.1 HTTP root /healthz，无代理/重定向/重试，3s/256KiB、ok/revision/zh 验证，原 opaque metric 白名单、gate/active count 分开读事务（每个 3s SQL timeout，curl 前释放 DB），不会写库/配置。C 对巨大/非正规配置、非法 UTF8/特定 URL normalization 有安全边界差异，未全部穷举。
- `index_echo_status_differential.py` 真实 Rust/C 各自私有 user + mount namespace 绑定 fake systemctl，执行前核验 mount namespace 与 inode，宿主实际 systemctl inode 保持不变；无真实 service/GPU 调用。隔离 PG18 + loopback fake healthz：安装状态、active/inactive/failed/activating/command error/timeout、2B/9B/invalid model-selection、gate、native-only count、完整 DTO/opaque metrics 与私有字段不输出、错误/健康证据/302 不跟随、超大和 3s HTTP timeout、origin 拒绝、并发 health/饱和、shutdown child reaped 及 DB 快照不变。两条 GET 从 partial 更新 implemented，仍 inventory_only；真实 GPU/systemd/模型、极端路径或数据未验收，PUT 等控制未迁移、不部署。

### 本次迁移记录：YouDub/MOSS 原生运行状态（原生路径，后续由上节补齐 Echo）

- 编码前完整阅读 `youdub_control_v1.rs::{runtime_path,model_path,moss_model_path,moss_codec_path,native_python,installed,moss_installed,resident_status,engine_status_payload,active_jobs,status,get_native,get_settings,router}`、`media/dubbing.rs::{parallel_phases_enabled,echo_selected,echo_url,echo_revision,echo_installed,echo_health}`、Rust config/error/原 settings 和 schema、`legacy_gap_youdub_skills_local_enroll.py`、`youdub_control_v1_isolated.py` 与 SettingsYouDubPage。保留独立 Index-Echo 服务的真实健康证据要求，不虚构状态。
- `dubbing_status.c` 原生路径只读配置及模型/venv 文件 metadata，保留 VoxCPM2/MOSS 安装阈值、默认值/未知 provider、原 legacy + native active SQL（合为同一读快照），仅当 resident 且无活动任务时发送原 Unix socket ping，400ms monotonic deadline、64KiB 回复及 256KiB 配置上限，拒绝 FIFO/巨大配置返回 500，不读取模型内容、GPU 不探测、不启动/停止/释放驻留进程、不写数据库或配置。独立两 worker quota、SQL 3s statement_timeout、原 event loop timer 与取消/退出 drain。
- `dubbing_status_differential.py` 实际 Rust/C 隔离 PG18、sparse mock models、临时 runtime + fake Unix socket、完整响应 JSON/权限、状态/阈值/重复键/非正常 JSON、MOSS idle/provider mismatch、legacy/native active count、无变更、400ms 超时/健康/饱和，C 额外非 regular/过大配置安全拒绝。原内核 I/O 本身阻塞不能强制中断，bounded workers 避免 HTTP reactor 阻塞。未验证 real GPU/模型。
- 本批原先 Index-Echo 状态明示 501、两个 GET 标 partial，现上节迁移补齐两个 GET；PUT/control 等仍维持 not_started。不部署。SAU account recheck 原型因 libwebsockets 在回调前将编码 slash/dot 规范化导致错误入站会话操作，单独隔离不合并：原 Rust 对 UUID%2Fcheck / bogus/../UUID/check 拒绝且无 sidecar 调用，C 原型误命中 POST；待 raw-path admission 解决。

### 本次迁移记录：SAU 登录会话取消

- 对照 Rust `social_accounts.rs::cancel_session`、`Path<Uuid>`、原 router/core_router 权限边界、`call/trusted_sidecar/sidecar_resource/service_token`、config/error、`sau_publish_isolated.sh`、`contract_parity_64.py` 以及 SettingsPublishPage 的取消按钮。原 Rust 仅向已有 SAU sidecar 发送固定 DELETE /login-sessions/{uuid}，不向数据库写状态、不转发 query/body，不创建或登录账号。
- C 对同一路径的 DELETE 复用固定 canonical UUID、HMAC、可信 origin、bounded worker、错误和取消边界；只由专用 wrapper 设置 DELETE，无任意 method、重定向或应用层重试。客户端断开/上游错误不能证明已取消，保持原不确定性，不自动重发，不声称 rollback。
- 实际隔离 PG18/Rust/C/mock `social_accounts_differential.py` 精确比较 method/path/HMAC/空 body、合法 UUID/无效 UUID/鉴权、忽略来访 query/body、404/409/422/403/302/502、无重定向或额外请求、恶意编码分隔符拒绝、共享 quota、mock 在途 DELETE 退出取消与原数据库快照不变；特别补测合法 UUID + %00suffix 对 GET 与 DELETE 均不触发上游。LWS 编码 NUL 可能在路由前断开，非逐字 wire match。未启动真实 SAU/login，未部署，inventory_only。

### 本次迁移记录：SAU 登录会话查询

- 编码前对照 Rust `social_accounts.rs::session` / `Path<Uuid>`、`router/core_router`、鉴权，以及 `call/trusted_sidecar/sidecar_resource/service_token` 完整 transport、config/error 与既有 `sau_publish_isolated.sh`、`contract_parity_64.py`；检查 SettingsPublishPage 会话 DTO 与生命周期调用。不迁移创建/取消登录或导入。
- C 在原 SAU 两 slot worker 中复制 canonical UUID（不持 HTTP session/path 指针），仅请求固定 `/login-sessions/{uuid}`，transport 二次限制 UUID 字节，原 query 不转发；仅本 GET 保留 LWS 解码后的 %3F 字符用于 UUID 拒绝（不将非法 UUID 截断成合法 ID），其它 route 原行为不变。保持原 credential、host、错误、大小、取消及 DB 不变边界。
- `social_accounts_differential.py` 实际隔离 PG18/Rust/C/本地 mock：标准/大写/紧凑/花括号/URN UUID、无效 UUID 原文本/状态、未授权、query 隔离、成功/404/409/403/502、HMAC/固定路径、编码分隔符拒绝且无上游调用（LWS 编码 NUL 可能在 dispatch 之前断开，非精确状态匹配）、账号和会话共享独立 quota、会话断开回收和退出，未调用真实 SAU；仍 inventory_only，未部署。

### 本次迁移记录：SAU 社交账号列表只读代理

- 编码前完整对照 Rust `social_accounts.rs::{accounts,call,service_token,trusted_sidecar,sidecar_resource,social_platform}`、route/鉴权、`config.rs`、`error.rs`、原 `sau_publish_isolated.sh`、契约及 Rust unit 测试，及 React SettingsPublishPage / api/publish.ts。仅实现 orchestrator GET 账户列表，不增加账号、登录、检查或发布。
- `social_accounts.c` 使用原 HMAC 标签、配置原始 secret 字节、固定 /accounts 路径及平台白名单，支持可信 HTTPS 根或 loopback HTTP、禁止 credentials/query/fragment/path，30s curl 超时、256KiB 上限、无重定向；明确禁止 ambient HTTP proxy 避免泄露 HMAC（安全策略差异）。保持原错误映射、JSON duplicate-last、Unicode detail 上限及前置 query/auth 规则；不修改数据库。
- 与 workdir 共用安全 timer 回传机制但独立两 worker 上限；Bili worker 保持原独立状态，reset 取消两种 job 类型，关机等待三类计数。实际 `social_accounts_differential.py` 隔离 PG18、真实 Rust/C + 本机 mock 验证 HMAC、平台、鉴权、错误、JSON/大小边界、拒绝 origin、无重定向、DB 不变及并发/取消/退出；`async_http_workers_differential.py` 验证三个异步模块交叉运行、独立饱和、响应与取消回收。真实 HTTPS/SAU 外部、极端 URL/JSON 未验收，仍为 inventory_only；未部署。

### 本次迁移记录：B 站直接投稿媒体 admission 纯核心（partial，不启用入口）

- 对照 Rust `bilibili_publish_v1.rs::{Request,MediaRef,VideoPart,enabled,normalize_meta,check_ref,check_parts,prepare,enqueue_prepared}`、`bilibili::ArchiveMeta::validate`、`bilibili_account_v1.rs::selected_publication_credentials`、`storage::{checked_key,verify_original_read,task_asset_key}`、原 `rust/tests/bilibili_publish_direct_v1_isolated.py` 及 P1/P2 proof/operation_inbox、路由鉴权；读完原事务锁/发布状态及重复发布防护。复用已有 C `vr_storage_key_valid`，不复用不等价的任务投稿 metadata normalizer。
- `bilibili_direct.c` 纯媒体/mode 计划：storage ref 默认类型与键检查、force_retry 禁止、typeid_mode 枚举、单片或按顺序两片且不同键并与 P1 一致、原样 Unicode 标题字数/空白及封面校验；生成原 `video`,`video_parts`,`parts`,`cover_key`,`typeid_mode` 的 prospective JSON 计划，没有文件/DB/网络写操作。
- `bilibili_direct_core_differential.py` 用隔离 PG18、独立存储和假凭据，仅启动原 Rust route（不启动 worker），比较 C 纯 harness 与真实 Rust orchestrator/HMAC admission 的 23 类请求、隔离 publish_jobs/workflow 计划以及错误无 job 状态。无真实平台调用。
- `POST /bilibili/publish` 仍 partial/inventory_only，C HTTP 继续 501；全请求类型及 metadata 归一化、enablement、账户/审查确认、任务/媒体归属及文件检查、数据库原子 admission/fences 与实际后台投稿尚未迁移。此纯模块不能绕过这些检查或作为独立 POST handler；调用者须保留原 metadata 校验顺序。

### 本次迁移记录：B 站 AI 分区推荐纯核心（partial，不启用入口）

- 原 Rust 完整调用链：`bilibili_account_v1.rs::{TypeRecommendRequest,recommend_archive_type,recommend_type_impl,type_options,type_choice,bili_get_from,api_url}`、`settings.rs::effective`、`providers.rs::{selected_model,resolve,endpoint,decode_secret,TranslationProvider::apply_openai_options}`、`ai_usage.rs::{chat_json,chat_json_inner,decode_chat_envelope,save,counts,estimated_cost}`、旧 app_settings / ai_usage_events schema 及 `legacy_service_v1.rs` 授权边界；原 `rust/tests/bilibili_account_v1_isolated.py` 模型/分区 mock，前端 `api/publish.ts` 和 `useTaskPublish.ts::recommendBilibiliTypeid`。
- 新增不联网的 `bilibili_type.c` 纯逻辑：同一原始旧分区快照递归提取叶节点、深度 12/每名 Unicode 100 字/1000 候选上限、保留首个 ID、字符串/整型 ID、按原 summary 优先及文本 2000 字截断，原样构造模型 system/user prompt 和 fast/reasoning/max token 请求配置，保留同一 snapshot 验证模型返回、无效/不可用/候选外软失败 DTO。纯核心不解密模型密钥、不记录用量、不连接 API，不提供新的 C HTTP handler。
- `bilibili_type_core_differential.py` 在隔离 PG18 实际 Rust route + 本地 B 站和本地模型 mock 与 C test harness 对照两入口，20 类请求/结果：原 prompt/模型参数完全一致（包括 Cerebras 不加 OpenAI options、reasoning token 切换）、候选 ID 防模型编造、重复/深度/数量/Unicode/summary、错误状态和软失败。没有生产数据或真实平台调用。
- 全路由仍 partial/inventory_only，`POST /bilibili/archive/type/recommend` C 继续 501：未迁移共享 provider resolver/secret catalog、异步模型请求、SSE/用量精确入账、事务读取 summary；不能复制现有偏标题翻译的私有模型客户端冒充完整原契约。此单元不更改其他模型或发布行为。

### 本次迁移记录：只读工作目录报告与异步扫描

- 对照 Rust maintenance_workdir_v1 的 root_path/disk_entries/scan_tree/classify_found/classify/to_response、原 route/鉴权、原 schema/env 与 isolated test；C 可读工作目录分类/聚合但不删除或改状态。fd-relative O_NOFOLLOW 阻止 symlink 遍历；独立 19 目录 Rust/C bytes/order/UTC/归属/租约分类匹配。
- 审查发现同步递归会阻塞 HTTP event loop，修复为独立后台两扫描任务、原 event loop timer 收结果、取消/引用计数/关机等待；访问信号及权限保持原边界。1M visited/128 depth/15s cooperative scan/20k owner/64MiB input 及局部 SQL 10s timeout，不返回部分结果；第三并发请求 503。实测两组 20k 文件扫描、health、取消复用、深度/截止时间/关机测试，原 HTTP/Render Worker 回归通过；独立复审批准，不宣称阻塞内核 I/O 或网络必然在截止时间内退出。只读 GET，清理未迁移。

### 本次迁移记录：B 站元数据网络执行异步化

- 独立审查发现 Rust reqwest async 请求不会阻塞 HTTP reactor，首版 C `curl_easy_perform` 在 libwebsockets 事件循环执行可能让健康和所有 API 等待 15 秒。改为每进程最多 1 个 detached metadata worker（standalone DB pool 2 connections），超过返回明确 503。事件循环与 worker 各持有引用，原子完成/取消；worker 只持 DB/state，不持 wsi/session，事件循环以 timer 取回结果并发送，连接关闭/协议释放/reset 取消并安全释放引用，关机标停止、销毁 context 后等候 in-flight 清零再释放 DB/state。
- worker cookie 读取使用短事务和本地 SQL statement_timeout=3s，在 curl 之前释放 DB connection；原 15s 上限、20s monotonic overall deadline、curl progress cancellation、短路清理 credential。无代理、无重定向、固定 host 与仅 loopback mock gate 不变。底层 libpq 若网络本身长期黑洞仍是原 DB 基础设施的阻塞读限制（SQL/池等待已有界限），不虚报无条件有界关机。
- `bilibili_read_async.py` 固定阻塞本机 mock，两入口验证请求在途 health <1.5s、并发饱和 503 无额外 upstream、断开 socket 后未释放旧 mock gate 即回收 worker slot、15s 超时 502、SIGTERM <5s 回收、DB 未变。真实 Rust/C 旧行为差分仍作为单独回归；并发 cap 是明确的 C 安全边界，不将全契约标 verified。

### 本次迁移记录：B 站账号信息与官方旧分区树读取

- 对照 Rust `bilibili_account_v1.rs::{stored,secret,cookie_header,normalize_cookie,api_url,bili_get,bili_get_from,bili_get_cookie,auth_me,node,archive_types,router}`、`providers.rs::decode_secret`、`secret_compat.rs`、`error.rs`、`legacy_service_v1.rs::{Boundary,guard,router}`、`VIDEOROLL_V2_ALLOW_TEST_BILIBILI_LOOPBACK`/`VIDEOROLL_V2_TEST_BILIBILI_BASE` 原环境 gate、`rust/tests/bilibili_account_v1_isolated.py`、`src/web/src/pages/SettingsPublishPage.tsx` 和 `api/publish.ts`。不迁移 AI 推荐或投稿操作，不使用新的分区体系：遵循被迁移 Rust 的真实旧接口。
- `bilibili_auth.c` 原 Cookie 优先/分离 SESSDATA 与 bili_jct fallback、normalization 和兼容解密；`bilibili_read.c` 固定原官方域/path，仅明确 opt-in 下允许裸 loopback HTTP test base（拒绝 userinfo/path/query/fragment），libcurl 默认 TLS 验证、不代理、不重定向、15 秒/2 MiB 上限，Cookie 临时缓冲清理；JSON duplicate-last，账号 mid/名称/可空字段、分区递归深度 8、保留未知字段并补默认 children，响应映射遵循 Rust。
- `bilibili_read_differential.py` 实际双运行时随机本地 PG18/HTTP mock 仅本地，验证两入口的缺失凭证、fallback、Cookie/UA、账号/分区 DTO、重复字段、深度/错误/超大/重定向不跟随、授权与 DB 不变、错误 origin 拒绝。无真实平台流量、未部署；不声称全契约验收（极端 JSON numeric/Unicode URL 和 MIME/error 等边界仍可补差分），inventory_only。剩余 AI 分区推荐与实际投稿待各自迁移。

### 本次迁移记录：B 站投稿回执查询

- 对照 Rust `bilibili_account_v1.rs::{publish_job,router}`、`legacy_contracts.rs::service_router`、`legacy_service_v1.rs::{Boundary,guard,router}` / `main.rs::Service`、`error.rs`、原 `publish_jobs` schema / `rust/tests/bootstrap_legacy_for_integration.sql` 与统一 migration，以及 `rust/tests/bilibili_account_v1_isolated.py` / `bilibili_publish_direct_v1_isolated.py` 的实际路径。检查 `src/web/src/api/publish.ts` ，当前主要使用任务层投稿路由，未改前端。
- C `bilibili_job.c` 精确复用旧 publish_jobs 行（原 Rust 查询不按 platform 追加筛选），仅输出 id/task_id/state/aid/bvid/created_at/updated_at；Postgres UTC 输出对齐 chrono 0/3/6 小数位和 Z。两个入口保留授权和已知/未知 job/UUID 状态，未查询凭证或改数据库。
- `bilibili_job_differential.py` 使用独立 PG18 全 schema、实际 Rust/C API 与 HMAC standalone，两者均通过：跨平台旧行、不同时区输入与精确 timestamp/null 内容、标准/紧凑/URN UUID、不存在与未授权检查；非法 UUID 的 400 状态对齐但文本/媒体类型仍未逐字一致，不标 contract_verified。

### 本次迁移记录：B 站认证请求边界审查修复

- 实际 Rust/C 原始请求对照确认 Rust `Json<AuthUpdate>` 拒绝重复已知字段（含 null、Unicode escape 后同名），忽略重复未知字段；接受长度 3 的位置数组；不完整/额外数据分别按原提取器状态处理。C 增加线性 key 计数，避免重复 credential 导致错误变更以及 O(n²) 扫描；验证全部类型及请求边界后才开始数据库事务。
- 原 Rust JSON 媒体类型检查：缺少/非 application/json 或 +json 返回 415，损坏 JSON 返回 400，类型/重复字段 422；C 在 auth 设置入口补齐，拒绝无效 MIME 参数；保留显式空 charset（实际 Rust 接受）、兼容 UTF-8 charset/quoted charset。错误体仍使用不回显凭证的 C JSON 安全消息，未声称文本/媒体类型全等。
- `bilibili_auth_differential.py::raw_cases` 在原 Rust/C 实际双服务、随机隔离 PG18 上验证请求状态、成功 flags 与 database value/version，以及拒绝操作无 DB 修改和无明文回显；API 与 HMAC standalone 两入口均通过。

### 本次迁移记录：停用配音 confirm/rerun

- 逐项对照 Rust legacy_reliability_v1::retired、router/core_router、鉴权、Path UUID extractor 与前端 api/tasks.ts，旧接口只返回原 410 停用错误，不查询或改变任务/配音/资产/设置。实际隔离 Rust/C 52 个授权/未授权、有效或缺失 UUID、代表性非法 UUID、忽略 body/query 的状态及响应完全一致，读前后数据库快照相同；不代表整个请求提取器已验证。独立审查通过。

### 本次迁移记录：词典导入 CEDICT / JSONL 纯解析核心（未接入 HTTP/归档/数据库）
- 编码前完整核对 Rust `subtitle_dictionary_import_v1.rs::{receive,ImportConfig::from_fields,persist,import_dictionary}`、`subtitle_dictionary_parse_v1.rs::{Draft,Defaults,compact,base,nonempty,parse_cedict,parse_jsonl,parse_delimited,parse_xml,parse}`、`dictionary_import_v1_focused_diff.py` 原归档/sha256/source/batch/replace/upsert/statistics fixture 与原 schema/front-end；亦核对 `subtitle_knowledge_import_v1.rs::import` 会逐条调用 knowledge upsert+embedding（不是纯 DB 导入，不激活）。原词典 upload multipart 512MiB/field8KiB、10 个 format 值（含别名）、归档有效 upload/事务 source batch+replace/upsert；本批仅 parser Draft 产生，未持久化/计统计，未迁移 ImportConfig 或 multipart/stream admission/归档/写事务。
- C `dictionary_import_core` 仅 `cedict|cc-cedict|jsonl|wiktextract`，其他格式显式 fail closed（CSV/ECDICT/TSV/tab/TMX/TBX 尚未支持）；native ICU Unicode White_Space/whole lowercase、compact 先 full lowercase dedup 再 240 scalars 截断，翻译 cap12（不擅自做 persist 阶段第二次 compact/normalize）；CEDICT 元数据 traditional/pinyin、alias、quality .72/语言 fallback、无效 UTF8 整批错误；JSONL 原 malformed/non-object/invalid UTF8 行跳过、word/term/language presence/fallback 和 case-sensitive 筛选、senses first gloss、empty raw translation prevents fallback、raw tags、quality .65、逐字 Draft 字段。保留 embedded NUL 的输入/元数据（未来 DB text 边界必须验证）；defaults C 字符串形式，未来 multipart 需 length-aware 校验。输入 2MiB、defaults 各8KiB、结果 draft ≤16384 + 8MiB 预分配计费预算/serialized 8MiB；任一安全上限整个输出失败，无 partial array。原512MiB streaming/JSONL per-line4MiB 尚未迁移，旧 Rust 可超此 C pure core 限；无网络、文件、DB 或 Worker。
- `dictionary_import_core_differential.py` 原 Rust `Draft/Defaults/compact/base/nonempty/send/parse_cedict/parse_jsonl` 原文提取（测试用收集器替代 channel，仅临时源文件和离线 Cargo 固定 serde，不编译后端），154 组 actual Rust/C Draft 等价，含 malformed/UTF8/Unicode/NUL/BOM/depth、语言/translation presence、compact truncation、metadata、随机。Unsupported formats/input+output/draft guard；Debug -j1、progress unit/contract audit/diff-check 通过。完整 parse/归档/流式/事务/权限需后续审查，本批无 route 激活，原 import not_started/inventory_only。

### 本次迁移记录：手工 subtitle translation-context PUT（原子文件 + 原 legacy job pointer）
- 编码前读完整 `subtitle_context_write_v1.rs::{save_context,term_map,changed_source_terms,contains_term,affected_indices}` 与 parent::context_memory/read_job_report、storage checked key、原 browser gateway UUID/standalone service auth、schema/原 `python_rust_subtitle_render_diff.py` 对比 fixture/frontend PUT caller。原无额外设置写 gate；仅授权入口，latest original subtitle_job FOR UPDATE（无 owner/status filter，job不存在才查 task）、先读 previous stored key（NotFound 容忍，malformed/symlink非法拒绝）、规范 memory 非空、summary raw nonempty 选新否则旧再 trim/500 scalars、原 changed terms + latest segments_json asset primary-only indices/secondary-only row编号，无实际 media decode/推理。C 复用 prior GET memory、delta/indices 和完整 receipt/request 4MiB/原 artifact 2MiB validator；asset lookup 在同一 READ COMMITTED transaction（原 Rust另 pool connection），不占 standalone第二连接；保持 lock order，3s per-statement timeout，128MiB aggregate matching 安全限，body 原2MiB cap/MIME/json/UUID boundary，bounded detached FS worker (2 slots/诊断单DB lane)，已观察 cancellation 在 commit 前 fail closed。原提取器状态核验，错误 body/transport/chunked 未全面字节验收。
- 文件只由 server 生成 `sub/{task}/translation_context/manual-<v4uuid>.json`，不接收 caller path；payload version=1/summary/memory、旧 pointer 其他 request/artifacts 字段保留，更新同一 row request_json/updated_at，不变 task/workflow/assets/worker。C `vr_storage_install_new` fd-relative O_NOFOLLOW mkdir/open、fsync(file + created ancestor parents + final dir)、atomic linkat no-replace（同名/符号链接绝不覆盖；更严格 than Rust rename）、pinned parent fd + inode identity rollback（不删后来替换 inode），2MiB bounded artifact；mode0600/0700 安全强化。确定 UPDATE/commit尝试前失败先 rollback 再清理自己安装的新文件；**任何 COMMIT attempt 后错误保留该文件**，可能留下 orphan，避免网络回执未知时误删已提交 DB pointer；原 Rust commit error 会删文件，此安全差异明确。未做跨进程崩溃/网络黑洞完整验收，FS挂死 syscall 不可中断，失败删除也可能留 orphan，不自动清扫。**可信 storage 目录本地变更约束**：同一 service UID/本机管理员及其他有目录写权限的流程必须遵守生成的 manual key 在安装→DB commit→核实期间不可任意 rename/unlink 的约束。fd pin/不覆盖/比对 inode 是防普通路径逃逸与协作竞态，不宣称抵御恶意本地同UID在检查和 unlink/commit 间替换名字。未来 GC/cleanup 需协调 job row lock、持久 pointer/引用和 commit-uncertain 文件保留窗口；未核实 commit 时不直接清理，避免 dangling pointer。
- `subtitle_context_write_differential.py` 实际隔离 PG18 Rust/C API/HMAC 两入口 40 组 paired 核验 exact DTO/GET readback/parsed JSON artifact、旧 pointer/非原 job fields/更新时间、owner/state/legacy tie、summary fallback/empty、no prior/malformed/path/ignored body key、latest source malformed/no fallback、missing task/job、auth/MIME/invalid/2MiB body、生成目录 symlink拒绝/外部 canary不变；真实 UPDATE trigger rollback 无新文件、deferred COMMIT trigger失败 C保留自己 orphan/pointer仍旧（Rust删文件）及同 row lock串行两个提交/第三503、health/knowledge spare DB、断开 peer 后 lock release 无 pointer/file mutation。`vr_storage_new_file_test` 实际临时目录同名/并发 no-replace、abort/keep/pinned rollback identity、replacement/symlink 安全。原 GET context、C unit/audit 本轮回归（quality GET 共享 loader 已在上一批复跑）；仅隔离数据/临时文件，未部署，route implemented/inventory_only。实际 lost COMMIT reply 未注入，但未确认提交错误分支统一 keep，已通过 deferred COMMIT failure。

### 本次迁移记录：手工 context PUT 原始 Content-Type 安全边界修复
- 对照同一 Rust save_context 的 Axum Json<Value> 提取器、原 mime::Mime 解析/重复 HeaderMap first precedence 行为与已验收 4666f1a 的 worker MIME helper。仅新 context PUT 改用原长度/fragment-aware worker_json_content_type（隔离分支为独立构建带入相同 helper；合并时复用主线已有 helper，不能重复定义）；无 B 站 legacy helper 或旧路由修改。拒绝任一 Content-Type fragment 内 NUL/非法 control/truncation，valid first 决定 MIME grammar（后续非 NUL 不参与），保留原 vendor +json、json+suffix、合法参数，拒绝额外参数空格等。原 Rust transport 对 NUL 拒绝400/close，LWS scoped C 415；两者均不改变合法已授权 job/file。
- subtitle_context_write_differential.py 增加 actual Rust/C API/standalone raw TCP repeated header cases（first/later NUL、invalid params、invalid first+valid second、valid first+invalid second/empty second、vendor +json），确认拒绝请求原 pointer/DB/文件不变、合法请求原 DTO/指针/文件一致；此前 40 组写入/rollback/commit-uncertain/row-lock/cancellation 回归保留。未改其他 route；生产未触及。

### 本次迁移记录：PostgreSQL COMMIT 命令标签安全修复
- 现有 C libpq commit wrapper 以前将任意 PGRES_COMMAND_OK 判断为提交成功；真实 PG18 已 abort transaction 后 COMMIT 可返回成功协议状态但命令标签 ROLLBACK。现在同时要求 PQcmdStatus == COMMIT，不变其他事务接口/生产配置。`db_commit_differential.py` 实际隔离 PG18 psql 证明 ROLLBACK tag，C 成功提交/abort COMMIT false/已提交行仍正确；原 `subtitle_queue_settings_differential.py` 双入口、版本/并发/回滚/提交后查询回归通过。为后续 context 写入文件/DB 一致性基础；commit false 不应被当作可安全删除已安装文件（网络结果可能不确定）。

### 本次迁移记录：手工 translation-context PUT 前置纯 delta/affected indices（未接入写路由）
- 编码前完整读 Rust `subtitle_context_write_v1.rs::{term_map,changed_source_terms,contains_term,affected_indices,save_context}`、原 `subtitle_management_v1::context_memory/read_job_report`、原 manual context fixture/前端。写语义：latest original subtitle_job FOR UPDATE；旧 key missing 容忍但 malformed/path fail，规范化 memory 非空、summary trim/truncate/fallback，latest segments_json asset 仅按 created_at/id，原 cue filter secondary-only 行仍计编号但只匹配 primary text；生成 sub/task/translation_context/manual-uuid.json、atomic rename、同事务更新 pointer/updated_at，写失败/commit 回滚文件。真实 PUT 尚未激活，下一批须保留行锁/不可覆盖写/失败清理、commit outcome unknown 的安全边界、body/auth/FS lane。
- C 暴露原 GET 共用 memory normalizer（不是复制），纯 `subtitle_context_delta` 规范化输入上限 32*9+64+32 条每边、ICU root lowercase（非 NFKC/casefold），按原 UTF8 key lexicographic/order + last duplicate，比较完整 trimmed record，union key sorted 后新值优先、exact name 去重保序；原 ASCII latin/digit 边界/nonoverlap 与非 Latin substring、only primary 匹配，secondary-only 计 cue index、1-based。线性扫描 segments，预 lower 每个 term/行，匹配 aggregate bytes 128MiB 超限 fail closed（原 Rust 无此限；未来不在 row lock 持有期间无限处理）。没有读取/writes 真实 artifact、DB/HTTP 或 runtime。
- `subtitle_context_delta_differential.py` 从 Rust 原文提取 context_memory/term_map/changed_source_terms/contains_term/affected_indices iterator，临时离线 Cargo 固定 serde_json，不构建整个后端；213 组实际 oracle 对照 C normalized before/after、changed array、affected array（Unicode/NUL、case-sensitive alias、duplicate/last, type/word boundary/secondary-only/index、随机 fixtures），额外 128MiB 工作界限拒绝。ICU 与当前 Rust Unicode 版本差异仍需真实 worker 级全面验收。Debug -j1/progress unit/contract audit 通过，PUT route 仍 not_started/inventory_only。

### 本次迁移记录：字幕任务 translation-context GET（只读原 legacy artifact/DTO）
- 编码前核对 Rust `subtitle_management_v1.rs::{task_translation_context,context_memory,collapsed,latest_task_subtitle_job,job_artifact_key,read_job_report,router}`、共享 storage/DB/schema/error/auth/UUID browser gateway、`subtitle_context_write_v1.rs` 的共同 memory 规范（仅阅读，不迁移 PUT/changed_terms/affected indices 计算或写 pointer）、`python_rust_subtitle_render_diff.py` 原 GET 与 PUT 后 GET fixture、`src/web/src/api/subtitle.ts::TranslationContextResponse/Memory`。与 quality 不同，此 GET 仅 latest original subtitle_jobs，不读取 native receipt 或 workflow，无 owner/status 过滤；无 task/job 404，无 key 则 false/empty summary/default memory/empty affected_indices，有 key 且合法任意 JSON root 皆 true，summary 只取500 scalars、不 trim，memory 规范化 version=1。
- C 复用同一 off-reactor FS/诊断 DB lane、4MiB 完整 request JSONB cap/2MiB 安全 artifact regular-only/no symlink/relative key/depth127 loader，provider/DB 不写。原 memory DTO 只 whitelist fields；ICU Unicode scalar + White_Space split/join/截断（保留截断末端 inserted space、embedded NUL/control、Unicode astral）、character 32（name fallback target）、aliases 8（去重保序、大小写敏感、空数组省略）、terms 64/ambiguities 32（跳 invalid，不去重）、recent_scene summary nonempty + signed64 scene_id default/min1，所有字段原长度限。已验证正常 huge arrays 通过线性 visitor（跳过无效项，达有效 count 才提前止），native yyjson bounded mutable builder；无任意 artifact field 泄露/部分输出，原 GET affected_indices 恒 []。先前质量路由、独立 PUT 未改业务；共享 storage/DB 资源安全边界与 serde_json/yyjson 极端数字/Path 400 文字差异保持 inventory_only。
- `subtitle_translation_context_differential.py` 56 组实际 Rust/C API+HMAC 双入口，真实 native-only/not-needed/inactive/invalid native result/operation_inbox lock 无影响、legacy tie/status/owner、missing/unsafe/size/depth/duplicate/NUL/Unicode 字段及所有 count/scalar caps、含12000 invalid rows 后 valid、auth/DB+artifact不变，C FIFO 只读 regular failclosed。实际 subtitle_jobs table lock: 两 worker 共单诊断 DB lane/第三503/health+knowledge read 及时/timeout recovery。原 quality 共享 loader 回归另测60组。仅隔离 PG18/temp files，不接触生产、不执行 PUT。新增一条 implemented；全路线仍 inventory_only。

### 本次迁移记录：字幕任务质量报告 GET（native receipt / original artifact）
- 编码前完整核对 Rust `subtitle_management_v1.rs::{task_quality,latest_task_subtitle_job,job_artifact_key,read_job_report,router}`、`storage.rs::{checked_key,resolve_existing}`、`browser_gateway_v1.rs` UUID operation allowlist / standalone HMAC boundary、`error.rs`、`20261123000023_unify_operation_inbox.sql` vr2_jobs view/原 subtitle_jobs/task schema、`python_rust_subtitle_render_diff.py`、前端 `api/subtitle.ts::SubtitleQualityResponse/quality`。原 native 仅 rust-v2 subtitle report 对 task runtime_owner=rust 且不存在 strictly newer original subtitle_jobs，created_at/id tie、status=succeeded & object quality 才 available；即使最新 native 失败/无报告也不回退旧报告。legacy fallback task exists、latest job，无 owner/status filter、原 trimmed string artifact key、missing key false，任意有效 JSON root true。沿用原 schema，无状态更改。
- C 复用 off-reactor 有界 FS lane 2 slots 与共享诊断 DB 单 lane/3s statement timeout，原 native/legacy SQL 比较与查询顺序，完整 receipt/request JSONB 先验解析（包含 ignored fields, 不在 SQL 内只投影报告），DB 池释放后再读取/解析；安全响应和 DB row transfer 4MiB caps（原 Rust 未同限），无额外生产 DB/文件查询。复用 fd-relative O_NOFOLLOW/O_NONBLOCK regular-only 安全读，2MiB artifact exact bound、invalid relative key/UTF8/control、symlink、missing、JSON depth 127 与 duplicate-last canonical、decoded JSON value opaque。不读取 caller 自由路径，仅原授权 task 的 stored key；原 Rust 路径检查/读之间竞态和 FIFO 读潜在阻塞 C fail closed，真实坏文件系统 syscall 仍不可中断；极端数值 serde_json/yyjson rounding caveat、Path UUID extractor 原 400 文字非完全一致。路径正常/compact UUID 保持，未动 translation-context/PUT。
- `subtitle_quality_differential.py` 实际隔离 PG18 Rust/C API/HMAC 两入口，native/legacy owner/status/tie/fallback/缺不存在，完整 receipt/request ignored overflow、独立超 4MiB fail closed、原 artifact JSON scalar/list/null/duplicate/depth/2MiB exact+1/unsafe symlink/path 等、授权与 DB snapshot 不变；C-only FIFO 不阻塞；真正 PostgreSQL table lock 两 worker 共享一连接、第三 503、health + knowledge read 仍及时、timeout/recovery。仅临时路径与隔离数据库，不接触实际生产数据。route implemented，inventory_only。

### 本次迁移记录：RAG/Embedding 纯 vector_literal 和零向量门控（未接入 DB/Worker）
- 对照 Rust `subtitle_embedding_infer_v1.rs::{vector_component,vector_literal}` 原按 f32→f64、log10 floor 的指数分支、科学计数精确七位小数、固定小数去尾零、±0 规范成 0，原 `text_and_endpoint_match_python` 单测；`rag_original_v1.rs::vector` 在存在 eligible 原知识向量后才推理，推理后 all-zero 检查、再 literal、后续 transaction/CASE mixed dimension/score LIMIT；知识 create、dict promote、rebuild、original_rag_retrieval.rs 的实际 literal 消费。此批只 pure literal 和 zero gate，不移植 eligible SQL/score 查询/写库/inference。
- C `subtitle_embedding_literal.c` 采用 libc snprintf 原格式分支（不是擅自改 %.8g），仅规范科学指数 C 的 +/前导 0 为 Rust 字符串，保留七位；逐次有界 4096 f32、拒绝非 finite (IEEE bits，含 signaling NaN，不触发原调用者 FP exception)，空 vector literal `[]` 与原相同，RAG 另拒绝全零/空；输出 owned 有界分配、失败无部分 output。POSIX `newlocale`/`uselocale` 线程局部 C numeric，`feholdexcept` / `fesetround(FE_TONEAREST)` / `fesetenv` 恢复调用方环境，未改 process-global locale；非默认硬件 FTZ/DAZ 下的完整平台差分仍未验收。此前 response parser 的极边界 raw decimal/负零 caveat 保持（本次 oracle 直接传 f32 bits，不混淆 raw JSON 解析）。
- `subtitle_embedding_literal_differential.py` 原 Rust 原文提取格式与 zero gate，临时 rustc 独立测试 oracle，不编译后端。实际 365 vector / 42,382 f32 components（随机 finite、全部指数范围、次正规值、FLT_MAX、±0、powers-of-ten 两侧、原示例、4096 vector、empty/zero rag）；逐字 literal/error 一致。另测试 alternate FP rounding/exception flags/thread locale 恢复、nonfinite/signaling NaN 和超维安全拒绝；原 response 519 精确 + 显式边界差异回归、C Debug/unit/audit 通过。非 DB/HTTP/Worker 验收，未连接任何服务，路由不变。

### 本次迁移记录：Embedding 响应纯向量验证（未接入真实推理/Worker）
- 编码前核对 Rust `subtitle_embedding_infer_v1.rs::load_db/embed` local/OpenAI 两段 vector extraction、`subtitle_remaining_v1.rs::embedding_test` dimensions 1..4096、`local_inference.rs::invoke_direct` request/response 边界、`rag_original_v1.rs::vector` 另行拒绝 zero、`subtitle_knowledge_write_v1.rs::create`、`subtitle_dictionary_v1.rs::promote`、`subtitle_knowledge_rebuild_v1.rs` 失败/向量 model/hash 使用、原 `knowledge_write_v1_focused_diff.py`、`subtitle_remaining_v1_focused.py` 与 `local_inference_isolated.py`。只移植已经收到的响应向量纯验证；不打开模型、不解析 endpoint/secret、不发 HTTP、不写 DB、不启动任何实际服务。
- C `subtitle_embedding_vector` 固定 4096 f32 输出、解析前 1MiB raw cap（原 local transport 12MiB、remote response.json 未同样限；安全差异），配置 expected dims 1..4096；原 Value duplicate-last 的选定字段通过 additive native yyjson 线性对象查找，证据数组用已有 native linear visitor，全部组件先验证再检查 dims/zero，无失败后部分输出。local 类型/有限检查按原先 cast 再 check、IEEE binary32 round-to-nearest overflow midpoint guard，避免 C 超范围 cast；local 拒绝全零，OpenAI 分支按原接受全零（RAG caller 单独检查），未移植 RAG/pgvector 字符串化、查询/入库。
- `subtitle_embedding_vector_differential.py` 离线临时 oracle 直接提取原 Rust 两段 vector extraction（Cargo.lock serde_json），逐 f32 bits 与错误内容/优先级（包括 5000 个值后 malformed tail、超长维度、Unicode/NUL key/重复字段、subnormal/overflow）差分。serde_json default decimal 解析与 yyjson 在极值原始 token 可能不同：C 远端 abs>=FLT_MAX 保守拒绝（Rust 条件 <=，三个特定 above-max raw token 经 Rust 舍入接受、C 拒绝）；-0 整数字面原 Rust 保留负零、yyjson +0 两例同数值，原 vector_literal 均规范到 0。未改全局数字解析，其他极罕见边界与非默认浮点 rounding 环境未全面验收；local malformed JSON 是测试 wrapper 边界而非真实 inference transport 错误。1MiB exact/+1、dimension 0/4097 安全边界单独验证；路由状态不变，非实际 inference/HTTP/DB 差分。

### 本次迁移记录：字幕 Agent 独立验证纯安全决策（未接入 Worker）
- 对照原 Rust `agent_parallel.rs::{Verification,verification_decision,Verification::accepted,verification_input,verify_pending,learn_pending}`、`agent.rs::response_json/call_model` 的 JSON 抽取边界、原证据限定/租约/预算/事务以及 `translation_context_isolated.py` 的 forged evidence 和 pending-only fixture。原验证模型输出不等于批准写入：此 helper 仅处理已经解析的 model Value + 调用方现有证据 UUID 集合，不发请求、不执行 Agent、不触发 DB、不授予自动批准。
- C 使用 vr_json 严格类型/unknown-key 拒绝、原 Value duplicate-last、ICU native UTF-8 scalar 计数、标准/compact/brace/大小写 URN UUID 归一化到明确的16 bytes（证据比对/去重按 UUID 值）。confidence 必须有限且 0..1，reason <=1200 Unicode scalars、citation <=5 且唯一且属于允许集；accepted 三个 bool 及 >=0.7/confidence + 非空 citations，should_auto_approve 不参与判定。顶层 >256 原始键 fail closed，避免重复键 ordinal lookup 的二次扫描；原 Rust 先去重，无此限制。
- 资源审查修复：依据原 `verification_input` SQL LIMIT 10 / grounded evidence take(5) 约束调用方允许集最多 5 个 UUID。原 `agent::call_model` 外层 reply 4MiB、token 上限 2500；C 未接入的纯政策入口增加内部原始 model JSON 256KiB 硬限（解析前拒绝），不接受无界外部已解析对象；输出复制 reason 到固定 4801 bytes（包含内嵌 NUL），无 JSON document 借用。`vr_json_array_visit` 复用 yyjson 线性 iterator 读取证据，即使末尾嵌套非 flat array，所有 UUID 类型先验后再按原 count/confidence/allowed 语义报错。原纯函数本身无 raw/allowed 大小限，明确安全差异，不迁移 transport。
- `agent_verification_differential.py` 从本仓 Rust 原文提取原 struct、decision 和 accepted，临时目录离线编译仅测试 oracle 与 Cargo.lock 固定 serde/serde_json/uuid（不编译后端），实际 289 组模型输出/类型/未知键/重复键/UUID 表示/Unicode/浮点/证据/布尔 flags 与 C helper 相比（含 5000 个合法 UUID 后 malformed/nonflat tail 的原错误优先级）；另测超键、256KiB exact/+1、允许集 5/6 安全差异。非 HTTP/Worker 差分；没有移植 verification_input、checkpoint/receipt fingerprint、重新读锁证据、学习/rollback、模型 transport 或真实 provider，全部 route 状态不变。

### 本次迁移记录：字幕 Agent Skills 只读 metadata 清单
- 编码前核对 Rust `agent_skills_v1.rs::{flag,builtin_root,user_root,strings,markdown_metadata,one,registry,gather,list,router}` 全函数、`settings.rs::effective`、原 packaged/resources 结构与 unit、`legacy_gap_youdub_skills_local_enroll.py`、前端 AgentSkillInfo/translateApi 及 browser/service auth。仅 GET summary metadata；不执行 Skill，不返回 instructions，不读 resource 内容，不修改 DB/files。
- C 原 builtin/user 开关（总 research flag 不影响 list）、环境配置/可执行文件相对 packaged fallback/source fallback、稳定 Unicode lowercase 目录/名称去重和 builtin 优先、UTF8 lossy name/path、JSON duplicate-last、Markdown 原实际“closing --- 后正文”解析/256行、原 scalar/default/trim/name120/desc500/list120/triggers20 等、资源仅 regular metadata count，ICU native UTF8。DB config 使用共享单 diagnostic lane + 3s SQL timeout 后释放，FS scan off-loop bounded。
- **安全边界**：原 Rust child canonical containment 后读 metadata 跟随 symlink 可读 configured root 外文件。C canonical path component containment + root fd 固定逐级 O_NOFOLLOW；metadata O_PATH/fstat 确认为普通文件后 via 可信 /proc/self/fd reopen 固定 inode，防 device/FIFO/替换 symlink，拒绝 outside metadata symlink；resource 暴露 count only、拒绝词法逃逸/外部绝对引用且验证 canonical child containment。原可接受绕外部符号链接后返回目录的复杂路径有意 fail closed。metadata 512KiB 预读上限、总16MiB、2048 registry/seen、256 keys、4096 list/resource items、10s/cooperative deadline、4MiB response；超界 503 或原无效 metadata 跳过，无部分输出；文件系统挂死 syscall、procfs 不可用、Unicode 版本及源代码 fallback packaging 未完整验收，inventory_only。
- `subtitle_agent_skills_differential.py` 实际 Rust/C 隔离 PG18 两入口，synthetic builtin/user roots、开关/JSON/Markdown/default/malformed/duplicate/Unicode/hidden/alias/invalid UTF8/FIFO/资源计数及无 instructions 输出；outside metadata symlink 仅用 synthetic canary 证明 C 拒绝（Rust 原能读），明确 list bound 安全差异。真实双配置 SQL lock/第三 503/授权 knowledge query + health<1s、DB/文件无改变；私有复制的两个 binary 共用 synthetic release/share/agent-skills 测试 packaged fallback，不接触实际默认、生产 skill 文件或资源。

### 本次迁移记录：Whisper 本地模型清单及配置 DB lane 容量修复
- 编码前核对 Rust `subtitle_models_v1.rs::{model_dir,dir_bytes,list_models,router}`、官方 `std::fs::create_dir_all` 语义（https://doc.rust-lang.org/std/fs/fn.create_dir_all.html）、系统 libc `mkdir/stat` 头文件、`python_rust_subtitle_render_diff.py`、前端 SettingsASRPage WhisperModelInfo 与 browser/service auth。仅 GET /subtitle/models，不移植模型删除/下载/上传/代理测试。原 route 缺 root 时明确 create_dir_all，因此 C 仅按可信进程配置 SUBTITLE_WHISPER_MODEL_DIR 创建必要 root/parents，0777 受原 umask，已有目录不更改，纯清单读取；所有测试配置独立临时路径，不读取/创建真实默认 /models/whisper。
- C 复用 fd-based 有界扫描、Unicode lossy display、逻辑字节原语，Whisper 特有顶层 dot 文件夹过滤、原 case-sensitive UTF8 byte sort（非 embedding lowercase）、空 env 原 mkdir 空路径 no-op 后读失败、非目录/坏 root symlink 500、configured root symlink 跟随及并发创建成功；无 chmod/文件内容读取/删除、网络或推理。现有扫描边界 503、异常 mount/syscall 与并发外部 FS 替换仍 inventory_only。
- 审查修复：embedding root 配置查询加入同 listener 单 diagnostic DB lane（与 broker/runtime 共用），等待后 recheck cancel，3s local SQL timeout，释放 transaction/lane 后才执行 FS 扫描。两个 FS worker 不会因配置锁同时占满 standalone 两个连接；真实双列表 lock fixture 验证只有一个 SQL blocked、第三请求 503、不同表的授权 knowledge GET 和 health <1s、timeout 后正常恢复；未改变全局 DB policy。
- `subtitle_whisper_models_differential.py` 实际 Rust/C 双入口 scoped missing parent/root mkdir、并发首次创建、无授权不创建、原 case-sensitive/hidden/Unicode 及嵌套逻辑 bytes、配置 symlink/regular/empty/broken link 行为、FS canaries/DB 不变；`subtitle_embedding_models_differential.py` 更新真实认证读取容量 regression。生产仍 Rust。

### 本次迁移记录：字幕 embedding 本地模型只读清单
- 编码前核对 Rust `subtitle_embedding_v1.rs::{config,directory,list_dir,list_models,router}`、`subtitle_translate_settings_v1.rs::view/defaults`、共享 `subtitle_models_v1.rs::dir_bytes`、原 `embedding_v1_focused_diff.py`/inventory unit、前端 api/translate.ts typed 模型清单及 browser/service auth。仅 GET configured root，绝不实现 POST caller supplied 路径/下载/删除、无 mkdir，使用的 fixture root 均为独立临时目录（不读取实际默认 /models/embeddings）。
- C 复用 base view，Unicode trim 只判断路径有无而保留原字节路径，configured root 的正常 symlink 可读；POSIX stat/fdopendir/fstatat(AT_SYMLINK_NOFOLLOW)/openat(O_NOFOLLOW) 防止嵌套 symlink 逃逸，逻辑 regular file size 饱和累加（硬链每个目录项、稀疏 logical size、隐藏模型和嵌套内容与原契约一致）、不访问文件内容、lossy UTF8 名称路径/ICU root lowercase 排序且 tie 保留枚举次序。missing root 空清单、不创建，现有非目录 500；nested metadata/dir 错误沿用原 skip/zero。off-loop 复用现有 cancellable FS worker lane，配置 SQL scope timeout 3s 后释放 DB 再扫描；最多 100000 目录项/64 层/4096 models/10秒，超界 503 不返回部分清单。特殊 mount/挂死文件系统 syscall 无法硬取消、ICU Unicode 版本、并发外部文件变化和极端响应边界保留 inventory_only。
- `subtitle_embedding_models_differential.py` 实际隔离 PG18 Rust/C API/standalone 双入口、absolute/relative/trailing slash/root symlink/空缺失/非目录、隐藏/大小写/Unicode/非法 UTF8、嵌套/稀疏/硬链/FIFO/子 symlink 和循环、精确排序/路径/逻辑 size；C over-depth 503（Rust 原可成功，明确安全界限）、锁住 app_settings 的 actual SQL timeout + health<1s 后恢复、认证、DB/文件无修改。既有 workdir scanner 回归独立核验。

### 本次迁移记录：字幕 embedding PostgreSQL runtime 诊断
- 编码前核对 Rust `subtitle_embedding_v1.rs::{config,runtime,router}`、`subtitle_translate_settings_v1.rs::view/defaults/pick`、`settings.rs::effective` 原调用、pgvector 原 `translation_knowledge_items` bootstrap 与 unify/RAG migration、`embedding_v1_focused_diff.py`、`src/web/src/api/translate.ts::EmbeddingRuntimeStatus` 与 browser/standalone auth。仅 GET runtime，非模型目录/下载、重建、向量推理或真实服务调用。
- C 复用 base subtitle.translate view（不读 selected catalog/fail 因无关 provider），trim/opaque non-string 舍空/dims.max(1)，libpq pg_extension/pg_attribute/pg_indexes 查询、按原 count/model/dims 排序和向量维度/model 精确/colon suffix 匹配，正确 total/active、variable/fixed vector HNSW 与 exact_scan。仅本路由事务 SET LOCAL statement_timeout 3s，聚合 off-loop 复用有界单 DB lane，避免 reactor 阻塞；DB error 保持 HTTP200 unavailable 初始 DTO，已知 missing relation/column 静态与原相等，其他错误返回安全通用 detail 而非暴露原 DB internals。额外超时/503 是安全边界，4MiB、极端 DB error detail/access/search_path 与整体契约不标 verified。
- `subtitle_embedding_runtime_differential.py` 实际隔离 PG18 Rust/C 双入口：空/混合向量、model/dims/suffix、trim/legacy malformed、无关 201 provider catalog、variable expression HNSW 不可用、fixed vector HNSW 可用/尺寸错/no index、缺列/表/extension 与异常 type（仅错误 detail 有意脱敏，其余一致），auth/DB snapshot 不变；实际 C table lock 3s SQL timeout、health<1s、恢复。未执行任何模型，未接触真实队列/生产。

### 本次迁移记录：字幕 Broker/下载并发配置 HTTP 非阻塞验收修复
- 原 Rust broker 与 settings SQL/写后快照语义保持；C 专用 worker 不持有 wsi/session，独立 refs/cancel/done，事件循环 timer 取回响应；每 listener 单 DB lane（standalone pool 2 保留另一个连接），最多一运行一等待，超额 503 明确安全边界。仅原授权路由 dispatch 后复制请求，释放/关闭取消尚未开始的 PUT，已开始写遵循原 committed-before-snapshot；关机停止接单、context 清理后 drain，再释放 DB/state/mutex。使用 POSIX pthread 与现有 libpq 事务原语，无全局 DB/连接配置变更。
- 只对本模块每 SQL 事务 `SET LOCAL statement_timeout='3000ms'`，读 rollback/write commit，锁竞争失败返回 500；UPSERT commit 与随后独立 snapshot 保持原语义。此限制是 C 额外安全边界（Rust 可等待更长），不能保证 libpq 底层网络黑洞时无条件有界关机；原 DB pool 获取超时仍有效。超额、超时/长等待场景不得标为完整契约 verified。
- `subtitle_queue_async.py` 在隔离 PG18 真实 ACCESS EXCLUSIVE lock 阻塞 broker 或配置时，C API/standalone 两入口 health <1s、容量 503、3s SQL timeout 后正确回滚/恢复、成功 UPSERT 后 snapshot timeout 已提交不回滚、等待中的断开 PUT 不触发修改、SIGTERM <5s 完成。实际 Rust/C broker 与完整 queue settings 差分均已在最终构建回归（含并发两次更新）。生产仍 Rust，无真实队列操作。

### 本次迁移记录：字幕队列下载并发设置
- 编码前核对 Rust `subtitle_queue_v1.rs::{DownloadUpdate,write_enabled,read_concurrency,settings_snapshot,queue_settings_put,router}`、`scheduler.rs::{queue_pause_info,claim_scoped}` 原配置消费与有效租约、`media/dubbing.rs::{parallel_phases_enabled,cpu_extra_slots,echo_selected}` 环境分支、`config.rs::worker_count`、原 app_settings 与 unified pipeline/op ledger、`python_rust_subtitle_render_diff.py`、`realtime.rs` 原 fixture、前端 RenderQueuePage settings/save 与 auth。与 download worker agent 确认不改其 concurrency parser 或 Worker 代码。
- C typed Json<DownloadUpdate> 正常 field/位置数组，拒绝缺失、重复 decoded field、错误型别，未知 field 忽略；JSON/MIME extractor 优先于原 write gate true|1，再校验 1..16。原独立已提交 UPSERT 替换整项 max_concurrent，初次 version=1、更新保持旧 version，之后只读 snapshot。snapshot 错误不撤销已提交设置；并发 last-writer-wins。C 用同一 SQL snapshot 读取原 legacy/native 租约统计含未来/耗尽、pause_info 去 samples、原环境 slots/cpu extra、实际 C worker count，不调用真实服务或更改 job/pause。Rust 多 SQL snapshot 并发瞬时读取可能不同；C worker_count 非标准 +signed env parsing 与原 worker parser 极端值及 extractor 文本/MIME 仍未全验收。
- `subtitle_queue_settings_differential.py` 实际隔离 PG18 API/standalone、空/已有行与原 version、typed array/重复/unknown/边界/gate/auth、真实 legacy/native 2 active/8 pending、pause_info 空/数组/异常标量及 committed-on-snapshot-error、模拟环境与双并发 update，无其他 DB 状态变化。原同步 aggregate reactor 阻塞已由下述专用有界线程/SQL timeout 修复；整个契约未 verified，仍不允许生产切换。 `inventory_only`。

### 本次迁移记录：字幕原生 Broker 队列快照
- 编码前核对 Rust `subtitle_queue_v1.rs::{broker_snapshot,queue_broker,secs_since,router}`、`scheduler.rs::claim_scoped` stage/owner/generation/lease 前提、`realtime.rs` 原 WS 调用与 PG fixture、原 unified `20261123000022/23` pipeline/operation views、`python_rust_subtitle_render_diff.py` 原待领取/租约测试、前端 RenderQueuePage broker DTO、browser/standalone auth/route。仅原 GET /subtitle/task_queue/broker，未迁移 WebSocket/队列写入、claim 或实际推理。
- C 单次 libpq 原表视图 SQL，严格按原优先级与资格：awaiting/live/expired publish/attempt exhaustion/delayed/ready/unknown；只包含现有合格 stage，按原 stage 排序，各计数、warning、reserved=null/unacked=0 及不声称 worker heartbeat。POSIX clock_gettime/gmtime_r 捕获查询前 UTC，Chrono 0/3/6/9 位 fractional；年龄 SQL numeric 以同一捕获 epoch 秒+纳秒计算 trunc/max(0)。不改任何持久状态。
- `subtitle_broker_differential.py` 实际 Rust/C 隔离 PG18 API/standalone 双入口，空队列、全部六类 bucket、真实 native view 的过期/活动/无租约、延期/重试耗尽、publish unknown、awaiting external、parallel bool、错误代数/阶段/owner/canceled/terminal 排除、legacy operation 隔离、显式 fixture lease 变更观察。完整静态 DTO 精确比较；动态 observed_at 真实时间窗口/格式和各 oldest age 精确计算验证（不以任意归一化掩盖差异）；auth/DB 不变。4MiB 极端响应/时钟极端及 WS 整体未验收，inventory_only。

### 本次迁移记录：字幕旧运行配置只读视图
- 编码前核对 Rust `subtitle_remaining_v1.rs::{env,env_i64,subtitle_settings,router}`、`subtitle_asr_settings_v1.rs::view`、`settings.rs::effective`、`local_inference.rs::{configured,cuda_configured,env}`、原浏览器与服务 auth/route、原 `subtitle_remaining_v1_focused.py` 与前端 SettingsASRPage。对照 Rust std 官方 `available_parallelism` Unix 实现（https://doc.rust-lang.org/stable/src/std/sys/thread/unix.rs.html）CPU quota floor，使用系统 libc/内核头文件 `sched_getaffinity/CPU_COUNT`、`sysconf`、`stat/S_ISREG`；不执行推理程序。
- C 复用原 ASR 49 项设置公开 DTO，投影旧 34 个字段，独立 whisper/env 配置、threads/workers 下限、明确 threads 覆盖 affinity、标准 Linux cgroup2 与常见 cgroup1 quota floor/祖先限制（kernel path/depth 有界，非标准 v1 bind mount 不完整）、OpenVINO 配置环境存在即 true、CUDA 两路径是普通文件（跟随正常 symlink）才 true、faster_whisper_installed false。无推理/网络/真实 provider 访问，不修改 DB。
- `subtitle_runtime_settings_differential.py` 实际 Rust/C 隔离 PG18 两入口 24 个 cases（默认/非默认 env、限两 CPU affinity、1 CPU+显式 7 threads、环境非法、普通/缺失/目录及 symlink synthetic fixture paths、legacy/malformed ASR/secret flags），完整 34 项 JSON、auth、DB 不变；不声称真实模型安装或硬件功能验收。C 现有 4MiB 与非标准 cgroup1 bind mount、极端 affinity/namespace 边界仍 inventory_only。

### 本次迁移记录：字幕 ASR 高级设置写入
- 编码前逐项核对 Rust `subtitle_asr_settings_v1.rs::{patch_nested,validate_number,patch,asr_put,asr_get,view,router}`、`subtitle_providers_v1.rs::normalize_openai_url`、原 app_settings 原始实体、`legacy_contracts.rs`、`browser_gateway_v1.rs`、`legacy_service_v1.rs`、原 Rust unit 与 `python_rust_subtitle_render_diff.py`、前端 SettingsASRPage。原 `Json<Value>`（duplicate-last、按 decoded key 排序）和 gate `VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=true|1`，null 忽略、未知非空字段拒绝、每个数值/布尔/UTF8 长度、cuda batch/idle/整数、Groq model 原 pre-trim 判定，三 nested 设置及旧/未知字段保留。
- C 原 `SELECT ... FOR UPDATE`、原固定 version=2 UPSERT、完整 patch 及响应提前构造在同一事务，失败 rollback。secret 严格复用原 `dbplain:v1:` 兼容格式（不是加密），空串删除、null 保留、暂存缓冲使用 secret compat wipe；响应只复用 GET 白名单/secret_set，无凭据解密或网络。未添加 schema。原 C adapter 4MiB 场景，顶层字段枚举 cap 2048（防止 O(n²)），Axum extractor body/MIME 边界、极端类型或初次并发插入原 race 未完整验收，inventory_only。
- `subtitle_asr_settings_write_differential.py` 实际隔离 PG18 Rust/C 双 entry 比较完整 DTO、row value/version/updated_at、初次建行、空/重复/null/未知、三 credential 置/清除、全字段和错误范围/型别、原 gate、失败无变、已有行并发合并、HMAC/auth。未访问真实模型或生产数据库。

### 本次迁移记录：字幕 ASR 高级设置读取
- 编码前逐项核对 Rust `subtitle_asr_settings_v1.rs::{env,env_n,env_f,env_b,string,integer,number,boolean,secret_set,short,view,asr_get,router}`、`subtitle_providers_v1.rs::normalize_openai_url`、原 app_settings schema 与 browser/service auth/route、原 Rust tests cuda_settings_and_validation/views_and_updates、`python_rust_subtitle_render_diff.py`、前端 SettingsASRPage。仅 GET `/subtitle/asr/settings`，PUT/runtime/test 不在本次范围。
- C 原 49 项字段显式投影，按引擎/环境 default、退役 faster-whisper 替换 model、Groq model 限定、非零数值 fallback+clamp（speech_pad 特例）、cuda batch/idle、OpenVINO VAD 错误值回环境、布尔解析、Unicode trim 和长度、nested URL 正规化、三种 credential 只投影存在布尔，不解密或出站。无 DB 写；4MiB 输入/响应边界与极端环境/JSON numeric 未全验收，inventory_only。
- `subtitle_asr_settings_differential.py` 实际隔离 PG18 双入口默认/非默认环境两组，包含 mock/openvino/cuda/external/Groq/Cloudflare/auto-local、非法/退役、完整字段、clamp/null/malformed、Unicode 字符长度、fake DB/env secret flags 与授权/DB 不变；38 个 case-env pairs status/完整 JSON 对比，Debug -j1 通过。

### 本次迁移记录：字幕自动任务配置读取
- 编码前逐项核对 Rust `subtitle_management_v1.rs::{default_profile,shared_dub_prefix,normalized_profile,normalized_preset,profile_get,router}`、`settings.rs::effective`、`legacy_contracts.rs`、`legacy_service_v1.rs`、`browser_gateway_v1.rs`、原 app_settings schema、`auto_runtime_profile_v1_isolated.py` 与 `python_rust_subtitle_render_diff.py`、前端 SettingsAutoPage 与 api/subtitle.ts。仅 GET；PUT 的 provider validation 等行为独立待迁移。
- C 精确默认及白名单 DTO、原 opaque JSON 保留、formats 顺序及重复值语义、无效 codec/ASR/provider fallback、YouTube 旧 bool/mode 优先级、字体和 CRF clamp、codec preset 规则（严格 i32 十进制/超界/前导零）、platforms Unicode trim/ASCII lowercase 稳定去重、配音旧前缀兼容及 28 Unicode 字符规则、错误类型 bool false；无额外 DB 写或 provider 解析。
- `subtitle_auto_profile_differential.py` 实际 Rust/C 隔离 PG18 两入口 41 个 cases status/json 对比、auth/DB 未改变。Debug -j1 通过。既有 4MiB 请求/响应边界、极端 JSON/Unicode 及 PUT 未验收，inventory_only。

### 本次迁移记录：字幕翻译连接测试 HTTP 仅校验（partial）
- 循原 Rust subtitle_translate_test_v1.rs typed Json → validate → settings/profile provider selection → providers.rs::selected_model/read_catalog/resolve 的 credential decode 前顺序、原 browser/service auth、真实 user-facing AppError。C 实际 API/HMAC 仅 deterministic input/metadata 验证，原 semantic invalid/unsupported mode/missing selected ID/Index via OpenAI/provider/model removed/first duplicate provider catalog cap/base_url 类型/API type/context token budget 错误精确。SQL 仅投影非敏感 selected IDs/provider mode、count/existence、base_url string-type boolean（绝不读取 URL 值）、API type boolean、context token metadata；不读完整 credential-bearing config/legacy secret、不解密、不解析或连接实际 endpoint。已通过的请求包括 Index 和 fake invalid Fernet/URL 都明确501。无真实 model call/usage DB write。严格 scoped MIME/raw NUL检查，bounded queue DB lane；语义 error JSON 原文一致，typed/syntax extractor 保留400/422及 plain text，动态 serde line/column/message未声称等价。
- Serde depth 修复：原 pinned serde_json::IgnoredAny iterative typed unknown fields 不递归检查 Value limit；实际 Rust API/HMAC 在126/127/128/129/200 nested unknown 均接受，已知字符串字段 deep typed422，C 2MiB body上限且不递归访问未知 subtree保持原行为。Inner model JSON Value 精确最多127容器层（包括根），128+ 在原 Rust 502，不允许 C fallback/source；C before value lookup 检查原完整树、逐对象 last duplicate translation。25 actual dual-entry root array/object/unknown subtree深度差分通过。
- translate_test_partial_differential.py 27 actual invalid cases per entry exact pre-secret semantic DTO/status（含 first duplicate selection, type, budget）；有效支持 provider均501，无任何 mock/model/usage，DB snapshot unchanged，raw MIME/NUL/auth。原 pure诊断57 cases两入口及25 depth新增，response regression，217 audit。JSON+C registry 仅本 route partial; 未启用 live transport、Index UA/endpoint resolution或 ai_usage 生命周期。

### 本次迁移记录：字幕翻译连接测试纯核心（HTTP 未启用）
- 逐项核对 Rust subtitle_translate_test_v1.rs::{TranslateRequest,validate,message_text,test}、providers.rs::{resolve,selected_model,apply_openai_options}、media/index_translate.rs::{options,Options::bounded,url,MODEL}、media/translation_style.rs::style_instruction、ai_usage.rs::chat_json/chat_json_observed、原 bilibili_account_v1_isolated.py 与前端 translateApi.test。C translate_test.c dormant pure typed request defaults/validation（Unicode trim、2000 scalar source、target/style byte/control limits；serde struct positional array 和 duplicate known rejection），原 raw profile provider优先/settings fallback；复用现有 provider resolver / exact style preset / OpenAI options，中文 prompt 全文、Index bounded token/temp/timeout + safe URL + fixed User-Agent plan；独立 response mapper解析 envelope content、OpenAI JSON translation 字段（last duplicate或 source fallback），Index plain output。输入/输出有界，密钥仅由 caller 清理 internal plan，不写DB、不打印、无生产路由。
- translate_test_core_differential.py actual Rust original API/HMAC on disposable PG18 + numeric loopback fake provider，比对 actual full emitted request/payload/DTO/status，C test-only 一次 vr_model_client_start numeric loopback mock（不使用 subtitle translation_chat thinking fallback，原 diagnostic 只有一次 chat_json），Index 比对实际 Rust mock payload/UA 与 C plan-only/response parser（未在 C 发 Index 网络请求）。57 cases each entry，含 SSE、503、invalid JSON、empty/duplicate/Unicode/NUL、meme style、OpenAI thinking/fast/reasoning、Index clamps、invalid provider/secret。附加 extractor trailing positional array 400/typed invalid422 顺序回归。
- 本阶段实际 C /subtitle/translate/test API/HMAC 都保持501且没有任何 mock/model请求；后续仅校验状态为 partial，允许输入仍501。待完成 reviewed transport production allowlist/admission/cancellation、Index actual User-Agent/transport、ai_usage 每次结算与真实 worker/service HTTP 生命周期前不启用；非生产模型/凭据/网络、无 C DB mutation。

### 本次迁移记录：自定义字幕模型 Provider DELETE
- 对照 Rust `subtitle_provider_write_v1.rs::{delete,remove,writable,lock_and_read,protect_default,persist,error_response}`、原 `browser_gateway_v1.rs::{decode_path,valid_provider,legacy_allowed}`、`legacy_service_v1.rs::Boundary/guard` 与 `parity.rs::V1_ADAPTERS`、Python/Rust 原删除比较、UI `src/web/src/api/translate.ts::removeModelProvider`。仅配置 DELETE，不联系模型、不解密现有 credential。复用同一 locked provider_save flow 之独立 deleting branch；无 JSON extractor（原忽略 body）、gate 409、legacy/index builtin422、missing422、global model dangling conflict409；删除所有完全相同 ID，保留其余 raw rows（含 malformed opaque/Fernet）及顺序，原顶层仅 providers，原 profile→catalog advisory order + FOR UPDATE / version+1。Browser ID 限制与 standalone 原任意 string ID（DELETE 不施加 PUT 128-byte 限制）严格分离；encoded NUL/拒绝 path 未写入。DELETE不触发 GET safe projection。
- Rust `parity.rs` 明确原 standalone DELETE allow-listed，真实 Rust HMAC 请求证实；C inventory 此单路由 adapter false 属 generator regex 未识别 multiline tuple 内 trailing comma，现只校正该路由 canonical JSON 与生成 C 的 flag=true，不扩大其他原未实现内部路由。后续应单独审计 generator trailing-comma bug。Bounded shared DB lane，原 lock_timeout250ms/statement_timeout1s（正常 SQL），held profile advisory时 DELETE500~0.264s，health~1ms，无落盘。
- `subtitle_provider_delete_differential.py` actual disposable PG18 Rust/C 20 enabled+4 disabled 双入口 exact response/raw row/version，opaque survivors、same ID duplicate、long/Unicode/dot/case-sensitive standalone/browser split、no-body与 malformed body ignored、auth/raw NUL path。8 mixed same/disjoint concurrent delete pairs（same only one version increment）；3 mixed delete vs default-model selection races 原共享 advisory lock保证无 dangling profile。Shared POST/PUT regression 与 C -j1/217 audit；无 production。inventory_only。

### 本次迁移记录：字幕模型 Provider PUT（custom + Index builtin）
- 对照 Rust `subtitle_provider_write_v1.rs::{update,save,normalize,models,lock_and_read,protect_default,persist,safe,error_response}`、`subtitle_builtin_provider_v1.rs::{required_model,positive_int,named_text,locked_translate,patch_index,update}`、原 `browser_gateway_v1.rs::{decode_path,valid_provider,legacy_allowed}`、原 app_settings schema/SQL、Python/Rust provider 更新及 builtin 测试、`src/web/src/api/translate.ts::saveModelProvider`。Custom 复用 create 验证；真实 URI ID 在 browser 僅1..128 ASCII alnum/_/-，不符404；standalone 原 UTF-8 ID<=128 bytes，未找到 ID 新增、legacy422，匹配重复 ID 时保留第一个既有 secret（null/omitted 原样保留含 Fernet、空清除、非空 dbplain:v1），移除所有旧同 ID row 后 append，保护全局默认 model，version+1；URI 只解码一次，raw NUL/malformed MIME 无写入，极端 LWS 路由/extractor差异仍 inventory_only。
- Index builtin 另行保存 `subtitle.translate`：原 gate、完整 model normalization + EXACT one，timeout/temperature/max tokens/batch/context/Unicode texts fallback/truncate，忽略不适用 metadata/credential/max_retries；单独 `hashtext('subtitle.translate')` advisory lock + FOR UPDATE、INSERT v1/UPDATE 保留 version。原 post-commit catalog read 与 unrelated invalid provider errors 仍按 Rust 可在已写入后422。未使用任何真实 endpoint/secret 解密。共享 bounded queue DB lane、strict worker MIME、owned path ID/detail。250ms lock timeout 类资源保护仅覆盖本地 SQL；没有 hard network deadline。
- `subtitle_provider_update_differential.py` 36 actual isolated PG18 Rust/C enabled +4 disabled 双入口逐项 exact DTO/DB/version，最初10 cases 通过后发现 browser/standalone ID 边界差异，修正并完成后续26 cases；8 cross-role/concurrent pairs 含 Rust/C混合 custom/builtin Index missing-row advisory lock，原 version/合并行为一致。旧 synthetic Fernet 未变。另 raw MIME/NUL path、held custom & Index advisory lock/health tests，shared POST regression 与 217 contract audit。本阶段无 DELETE/remote catalog/model invocation/production；DELETE 后续独立实现。

### 本次迁移记录：自定义字幕模型 Provider POST
- 逐项核对 Rust `subtitle_provider_write_v1.rs::{writable,normalize,url,models,token_budget,int_field,lock_and_read,protect_default,persist,safe,save,create,error_response}`、`subtitle_providers_v1.rs::{normalize_openai_url,public_models,catalog}`、原 `providers.rs` credential contract、原 Python/Rust provider 差分/fast and reasoning unit、app_settings schema、前端 `src/web/src/api/translate.ts::saveModelProvider`。仅 POST config create，本阶段不迁移 custom PUT/builtin update/delete/remote catalog；后续独立批次完成 PUT。无 model/network 调用。C 用 libcurl URL parser（只解析）与原 Unicode trim、模型数量/重复/JSON safe token/temperature/thinking/effort/format/fast/stream 验证、随机 UUIDv4、原 API key null/空→""、非空 `dbplain:v1:` envelope。保留已有 provider entire row（包括 opaque synthetic Fernet），不解密旧值、不回显 secrets；使用原 C safe projection。原写开关、422 bare detail vs 409 conflict、原保护全局默认模型。Rust 的 post-commit safe Unicode model ID 字节限制可返回422但已写入，及已有200 entries→201原特殊行为按实际差分保留；并不改变原 GET cap。
- 保留原 advisory lock 顺序（先 `app.settings:subtitle.auto_profile`，再 `hashtext('subtitle.model_providers')`）、FOR UPDATE、原 INSERT version1/UPDATE version+1、顶层只存 providers。GET/POST 共 bounded queue DB lane + scoped strict MIME, lock_timeout250ms/statement_timeout1s。实际 PG first/existing row跨 Rust/C API/HMAC 并发 two creators 无丢失，version +2；故意持原 profile lock 时 POST500约0.266s/no seed row、并行 health约1ms。已验证 4MiB cap 内及普通 URL；curl vs WHATWG 极端 URL parser 差异仍 inventory_only，不声称任意 URL 等价。
- `subtitle_provider_create_differential.py` 实际 isolated PG18 39 enabled +4 disabled (both entries) exact DTO/DB rows with RFC UUID normalized, credentials redacted, malformed MIME/auth and raw NUL no mutation; concurrent lock/fence, existing Fernet preserved. 初次全量 case pass 后 raw fixture CRLF escaping 修正，再次代表性6 cases+全并发/resource checks通过。原 GET catalog regression，Debug -j1，217 route audit；无 production model/config。

### 本次迁移记录：字幕自动处理 profile PUT
- 编码前逐项核对 Rust `subtitle_management_v1.rs::{default_profile,normalized_profile,shared_dub_prefix,normalized_preset,supported_update,validate_update,profile_put}`、`task_manual.rs::auto_platform_selection`、`providers.rs::{selected_model,validate_selection,resolve,endpoint,decode_secret}`、`settings.rs::effective`、`error.rs`、原 app_settings schema/SQL、原 `auto_runtime_profile_v1_isolated.py` 及前端 `SettingsAutoPage.tsx::autoProfilePatch`。复用已有 C GET normalize、shared provider resolver。按 serde Value last duplicate/lexical key order、未知字段409（包括 null）、普通 null保留/nullable preset 与 CRF清空、strict boolean/format/platform/scale/mode/engine/model checks、平台原顺序去重、codec 变化清空不兼容 preset、ASR model trim、YouTube 旧 bool 与新 mode 优先、共享配音 prefix normalization；不将 normalized defaults 错写为 whole raw profile，保留旧未知值。
- 原事务 advisory key `app.settings:subtitle.auto_profile`、INSERT{} version0 后 FOR UPDATE、成功 version+1/updated_at；provider validation 与合并同事务，Index-only/disabled 空选择豁免、明确启用 OpenAI 必须选非 Index provider，实际合成 catalog 验证只在内存/DB，不调用任何外部模型。失败/无 provider rollback 初始 seed row。复用 strict scoped MIME 与 bounded queue DB lane（GET/PUT，2 slots），TLS detail owned copy；local lock_timeout250ms/statement_timeout1s，故意持原 advisory lock 首次写失败500，不落 seed，health约1ms。4MiB adapter cap、过大/控制未知 field 类型保守拒绝；DB 网络失联无硬实时 deadline。无 Worker、ASR、task intake 或真投稿。
- `subtitle_auto_profile_write_differential.py` 实际 Rust/C disposable PG18 49 cases（双 API/HMAC）exact DTO/status/raw row/version，8 pair groups（missing/existing row, Rust/Rust C/C Rust/C C/Rust 两 HTTP role）两 disjoint patches 均保存且 version 正好+2。另3 provider boundary（不安全 URL/无 key 的 fake Fernet/cap201）回滚无 row，raw MIME/NUL不落盘、auth与 concurrent health。原41 GET regression；C Debug -j1、217 route audit。仍 inventory_only。

### 本次迁移记录：字幕翻译高级设置 PUT
- 编码前逐项核对 Rust `subtitle_translate_settings_v1.rs::{patch,int_bounds,float_bounds,set_secret,write,selected_view,view,router}`、`translate_defaults_v1.json`、`providers.rs::{resolve,selected_model,read_catalog,endpoint,decode_secret}`、`settings.rs::effective`、`secret_compat.rs`、`subtitle_providers_v1.rs::normalize_openai_url`、原 app_settings SQL/migrations、`error.rs`、Python/Rust 对比测试及 `src/web/src/api/translate.ts::updateSettings`。复用原 C GET public view、Unicode CSV/URL helper、provider resolver；没有任何模型/外部调用。原 write gate、serde Value last duplicate/lexical validation 顺序、空字段忽略、非模型兼容 raw 字段、未知字段/直接 embedding object 忽略、retired 字段拒绝和旧字段清除，embedding nested secret 保留/null 不改/空删除/dbplain:v1 兼容、summary provider/model 成对校验且 fail closed、65 字段 response 不返回 secret。
- 原 FOR UPDATE transaction（已存在行），INSERT version1 / UPDATE 保留原 version、updated_at 变更、失败不修改；原 post-commit selected_view 使用本次存储值。保留 4MiB adapter cap、2048 input fields 与 NUL CSV/embedding fail-closed；C transaction local lock_timeout 250ms/statement_timeout 1s；原初同步 handler 已通过后续审查修复移至 bounded queue DB lane（2 slots，worker 只持有自有 body/response/detail 与数据库，event-loop 不等待 I/O），超时返回通用500，未在无锁的新行并发竞态声称比 Rust 更强。外部 legacy 错误 envelope/极端 Unicode/资源边界仍 inventory_only。实际 PG 在既有行并发两 patch 无丢失；故意持行锁，API 与 HMAC PUT 约0.255s 返回500且未落盘、初始同步版本并行 health 约0.205s；审查修复后同一 held row lock health ~0.001s。GET 与 PUT post-commit selected-view 同样 off-loop；故意持表锁两 GET 等待、第三 503 且 health ~0.001s，解锁后前两响应200。未声明 DB 网络失联时硬实时 deadline，现有 lane shutdown drain/cancel 规则保留。
- `subtitle_translate_settings_write_differential.py` 实际 Rust/C disposable PG18 两入口 33 enabled（32 全跑 + NUL case 独立追加）和5 disabled 精确 status/DTO/DB row/version，secret omission、validation precedence、重复 key、missing/removed summary model、GET readback、HMAC/auth、malformed JSON/content-type status、并发与持锁 health；仅 synthetic credentials。无 live config/model，Debug -j1 build、217 contract audit 通过。审查补齐 canonical JSON registry 同步，translation PUT 独立使用严格 worker_json_content_type 原始 header byte 校验；原 dictionary/queue parser 不修改。实际双入口 raw NUL、重复 MIME 首字段、invalid params 无持久化，合法 suffix MIME 保存成功；worker TLS 具体 provider 错误复制到 job-owned detail 并在 thread 退出前保留。

### 本次迁移记录：字幕翻译高级设置读取
- 编码前逐项核对 Rust `subtitle_translate_settings_v1.rs::{defaults,present,pick,n,i,b,csv,view,selected_view,read,router}`、`translate_defaults_v1.json`、`providers.rs::{read_catalog,selected_model}`、`subtitle_providers_v1.rs::normalize_openai_url`、`settings.rs::effective`、`legacy_contracts.rs::service_router`、`legacy_service_v1.rs::Boundary/guard`、`browser_gateway_v1.rs`、原 app_settings schema、`python_rust_subtitle_render_diff.py` 与 Rust unit normalizes、`src/web/src/api/translate.ts`/SettingsReviewPage。本阶段仅 GET；PUT 由独立后续批次迁移。
- C 保留 Rust 65 项默认、原 null/empty/zero/wrong type fallback（包括 opaque JSON select fields）、Unicode CSV whitespace/dedup/20x80 字符限制、language/time/safesearch/pageno、embedding URL/timeout 优先级，嵌套 credential 只返回存在与否；退休 OpenAI fields 只从原全局 auto_profile 所选 custom provider/model 投影，未选/找不到使用默认，第一条匹配与缺字段 null、200 provider catalog 限制。单 SQL 读取三份原配置，不变更 version/updated_at；Rust 多语句可能有并发快照差异。4MiB adapter cap、极端类型/Unicode 版本及整个契约仍未验收，inventory_only。
- `subtitle_translate_settings_differential.py` 实际隔离 PG18 Rust/C 随机 API/standalone 双入口 19 个 cases（65 字段默认与 Rust 原 JSON 对照、所有主要字段值/类型、Unicode CSV、selected custom/provider missing/duplicate、retired key redaction、HMAC/auth、无写入）；Debug -j1 通过。

### 本次迁移记录：字幕 Agent 历史读接口
- 编码前逐项核对 Rust `subtitle_remaining_v1.rs::{AgentQuery,agent_runs,agent_run,agent_row,hydrate_empty_steps,router}`、`legacy_contracts.rs::service_router`、`legacy_service_v1.rs::Boundary/guard`、`error.rs`、原 `20261123000034_original_agent_history.sql`、`subtitle_remaining_v1_focused.py` 及 AgentMonitorPanel 前端调用，包括 summary 分页/分组、详情。仅原合同中两条 runs 路由，非原清单的 agents/videos 不在本次范围。
- C 原表只读 DTO、状态过滤与上下限、任务/未分配互斥、递归 roots/子孙、summary 跳过 steps/result、原类型校验与 event object-only hydration/order、subtitle job status 子查询、Chrono UTC 0/3/6 digits，只格式化 typed timestamps。C 单次 SQL 一致快照，Rust 多语句分步读取，并发变更读快照可能不同；未验证百万条历史、4MiB 响应上限或全部 Axum extractor/noncanonical UUID；LWS URL parser 对 percent-encoded ASCII 控制字符存在差别（%0A Rust 400，C 200 空数据），保留 inventory_only。
- 实际 Rust/C 隔离 PG18 随机 API/standalone 双入口 `subtitle_agent_runs_differential.py` 验证 list/detail 分页、递归/孤儿、过滤互斥、事件顺序/原步骤、异常 JSON 形状、时间戳、HMAC/auth 与 DB 未改变。

### 本次迁移记录：字幕翻译模型服务目录读取
- 编码前逐项核对 Rust `subtitle_providers_v1.rs::{text_or,float_or,number_or,bool_or,public_models,catalog,get_catalog,router}`、`providers.rs::read_catalog`、`settings.rs::effective`、`legacy_service_v1.rs::Boundary/guard`、`legacy_contracts.rs::service_router`、`error.rs::AppError`、原 app_settings schema，和 `python_rust_subtitle_render_diff.py` 的 provider list fixture、`src/web/src/api/translate.ts::modelProviders`。GET 只读取原 settings keys `subtitle.translate` 与 `subtitle.model_providers`，不解析或调用真实 provider，不解密 key。
- C 显式白名单 DTO，原 Index-Translate builtin 默认/选项、旧数值/default 型别行为、custom顺序与各字段限制/默认、UTF-8 model ID trim+字节长度、200 provider/model limit、token安全整数/上下文约束、temperature数值校验、reasoning mode。原非数值 temperature 字段按 Rust opaque JSON 保留；api_key_enc 只转 boolean api_key_set，未知字段剔除，未添加任何真实凭据或出站操作。
- 实际 Rust/C `subtitle_provider_catalog_differential.py`：隔离 PG18、随机 API/standalone 端口，26 组正负向 case 两种入口 status+完整 JSON 精确相等，覆盖 malformed legacy/default/custom、fake key sentinel不输出、limit/invalid/errors、anonymous/wrong HMAC、DB snapshot 不变。Debug 构建通过。C 既有4MiB输出边界、全部极端 legacy JSON 及服务契约整体未验收，保留 inventory_only；provider 写入、remote catalog、调用和 inference 不在本次范围。

### 本次迁移记录：字幕知识条目列表及删除
- 补充 Chrono DTO 精度：Rust `Knowledge` 的三个顶层 `DateTime<Utc>` serde 输出对齐 UTC Z/0、3、6 位精度（参照 C `subtitle_jobs.c::UTC_TIMESTAMP`）；排序继续使用原 timestamptz，last_verified_at NULL 原样保留，不触及 aliases/sources 中同名任意 JSON。实际 Rust/C list 回归改为精确 response JSON 比较，覆盖带时区输入、0/3/6位、细微小数时间排序以及 opaque JSON。
- 编码前读完 Rust `subtitle_knowledge_read_v1.rs::{Filters,Knowledge,nonempty,list,remove,router}`、`legacy_service_v1.rs::Boundary/guard`、`legacy_contracts.rs::service_router`、`parity.rs::V1_ADAPTERS`、`error.rs::AppError`，对照 `migrations/vr_schema/auto_migrate.py` 的真实 knowledge/term_matches/agent_runs 表及原 Rust additive agent history migration 20261123000034、`dictionary_promote_v1_focused_diff.py`、`KnowledgeBasePage.tsx`。避免在 promote 尚未迁移 embedding 路径时静默丢弃向量。
- C 两条路由使用原 schema：GET /subtitle/knowledge/items 保留 literal item_type/status、trim q/domain ILIKE、默认/上下界 limit+offset、排序、未知 item 参数忽略、非 array aliases/sources 转 []、原 DTO 不暴露 embedding/hash/normalized_term。DELETE /subtitle/knowledge/items/{id} 保留原显式设置写 gate、400/404/409及单条 DELETE；原 FK ON DELETE SET NULL 保留 agent run 和 term-match/任务历史，不实现手工连带删除。
- 隔离 PG18 使用原 Rust 全 schema（term_matches 以原 legacy auto_migrate DDL 补入 test fixture），实际 Rust/C API 与 standalone、gate=true/false 四组各 24 个 list/status 场景通过，匿名/错误HMAC、重复/并发 deletion 一成功一404、已删除重试、FK保留与无状态副作用、gate冲突及空列表均通过。Debug 构建通过。框架 query/UUID错误正文、非 canonical UUID 与全部超长/重复查询仍待完整对齐，contract_status 保持 inventory_only；knowledge create/rebuild/import/promote 均未改。

### 本次迁移记录：字幕词典查找与事务计数
- 编码前逐项对照 Rust `subtitle_dictionary_v1.rs::{Lookup,normalize_term,lookup,Entry::value,ENTRY_SELECT,router}`，原 `legacy_service_v1.rs::guard`、`legacy_contracts.rs::service_router`、`parity.rs::V1_ADAPTERS`、`error.rs::AppError`、原 sources/entries FK/schema、`python_rust_subtitle_render_diff.py` 及 `dictionary_import_v1_focused_diff.py` 查找与计数 fixture，以及 `DictionaryPage.tsx::runLookup`。
- C POST /subtitle/dictionaries/lookup 按 Rust 保留默认 exact=true/target_lang=zh/limit=8/min_quality=0 与数值 clamp，不受设置写 gate 约束（原查找本来就持久化计数）。ICU Unicode whitespace collapse、root lowercase（含多字符 lowercase 和 final sigma）、分隔符 _ - : / |、原 exact/fuzzy ILIKE pattern、enabled source/entry、language/domain fallback、排序与 limit。先读取原 DTO，再在同一事务逐个增 usage_count、last_lookup_at/updated_at 并提交，错误全 rollback，重复 lookup 再计数，无伪造 cache。
- `subtitle_dictionary_lookup_differential.py`：实测相同隔离 PG18 下真实 Rust/C API 与 standalone 各 25 组 lookup（Unicode 中文空白、土耳其 İ、希腊末位 sigma、分隔符、语言/域、禁用、clamp、空/无命中、malformed/重复字段）；每次比较 pre-increment DTO、完整计数状态、unauth/wrong HMAC 无写入、gate=false 仍可查找、4 并发查找无丢计数、第二命中计数溢出令整个事务回滚。Debug 构建通过。C 响应仍受既有 4 MiB HTTP 上限保护（超大则回滚），typed JSON 错误正文/所有 Unicode 版本边界与全部并发竞态未完全覆盖，保持 inventory_only；不包含 import/promote。

### 本次迁移记录：字幕词典更新与删除
- 编码前逐项核对 Rust `subtitle_dictionary_v1.rs::{allow_write,SourceUpdate,put_source,delete_source,EntryUpdate,put_entry,delete_entry,Source,Entry::value}` 及 router、`legacy_service_v1.rs::guard`、`legacy_contracts.rs::service_router`、`error.rs::AppError`、`migrations/vr_schema/auto_migrate.py` 的 sources/entries/import_batches 级联约束、原 `python_rust_subtitle_render_diff.py` 更新/禁用/删除 fixture、`contract_orchestrator_v6.py`、`DictionaryPage.tsx` 前端。
- C 在原两种 HTTP 鉴权后接入 PUT/DELETE sources/{id} 与 entries/{id}。保留 `VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=true|1` 显式写 gate、Option null/空对象无写入、优先级 [-1000,1000]、Unicode trim、未知字段忽略、类型/重复已知字段拒绝、业务 400/404/409 detail、原 source 更新 RETURNING、entry 更新后同事务读取并提交，删除依原 PG FK cascade，不额外更改 entry_count/usage_count。共用原读投影，未复制 schema 或增加配置。
- `subtitle_dictionary_write_differential.py`：单个隔离 PG18 原 schema，Rust/C 真 API+standalone 每种入口 25 组更新/拒绝/重复删除/删除后读取状态请求，逐步对比 response 和完整表快照（updated_at 按同一 mutation/未变边界归一），默认禁用写 gate、匿名与错误 HMAC 均拒绝且 DB 不变；Debug 构建通过。未迁移 create/import/lookup/promote；尚未覆盖所有 MIME/非 canonical UUID/typed extractor 文本形状与全部并发竞态，故 inventory_only。

### 本次迁移记录：字幕词典只读管理
- 编码前对照 Rust `subtitle_dictionary_v1.rs::{Source,Entry,Entry::value,source_value,sources,entries,presets,router}`、原 bootstrap SQL 的 `translation_dictionary_sources/entries`、`legacy_contracts.rs::service_router`、`legacy_service_v1.rs::{Boundary,guard}`、`parity.rs::V1_ADAPTERS`、原 `python_rust_subtitle_render_diff.py` dictionary fixture、`contract_orchestrator_v6.py` gateway 及 `src/web/src/pages/DictionaryPage.tsx` 的请求。GET 不触发写权限 gate、不更新使用量，复用原参数绑定查询、优先级/更新时间、source_id、语言、enabled、domain、关键词、limit/offset，保留 arbitrary JSON metadata/tags/aliases/examples 及翻译字符串原值；剔除 Unicode 空白和非字符串翻译，与 Rust 相同。
- C 新增 `subtitle_dictionary.c`，在 public API auth 及原 standalone HMAC guard 后同一 handler 分派三条 GET：sources、entries、import-presets。隔离 PG18 全 schema，真实 Rust/C 各启动随机本机 API/standalone，23 种正常请求两种入口均同响应（时间格式按同一 instant 比较）、四种非法查询状态码、无认证/错误 HMAC、查询前后 entries 行完全一致；Debug 构建通过。未迁移写入、导入、lookup、promote；保留 inventory_only，尚未精确匹配 Axum query error 的 text/plain，未覆盖全部重复/超长 query 与 UUID 非 canonical 形式。

### 本次迁移记录：B 站认证设置 GET/PUT

- 对照 `rust/src/bilibili_account_v1.rs::{stored,secret,cookie_parts,normalize_cookie,auth_view,safe_secret,update_record,get_auth,put_auth,router}`、`providers.rs::decode_secret`、`secret_compat.rs::decode`、原 app_settings schema/统一设置迁移、`legacy_service_v1.rs::{Boundary,guard,router}`、`error.rs`、`rust/tests/bilibili_account_v1_isolated.py` 和 `SettingsPublishPage.tsx` Cookie 保存/清除/只显示 flags 的入口。保留 no-op update 也增长 version、保留旧字段/非 object 重置、Cookie 重复字段最后值、空 Cookie 清除三个字段、单字段单独更新、已有 dbplain/Fernet 兼容及解密失败拒绝写入。
- C `bilibili_auth.c` 仅返回三个 boolean flags，重用已认证的 `vr_secret_compat_decode`、原 advisory lock 与 SQL 原子更新，不接入真实平台账号验证、网络或投稿。
- 实际双运行时隔离 PG18 `bilibili_auth_differential.py` PASS 两入口：无凭证/错误 HMAC、默认/更新/回滚、Cookie CRLF 清理、重复 token、fallback、清除、非 object、无效控制字符/超长/类型、明文/dbplain/Fernet （合成随机密钥及错误密钥）及原始值/version 比较。422 响应文本/媒体类型仍未精确对齐；route status implemented、inventory_only。并补齐模板设置 validation precedence 与 U+0000 key fail-closed，原模板差分重跑两入口均通过。

### 本次迁移记录：B 站投稿模板设置 GET/PUT

- 对照 `rust/src/bilibili_settings_v1.rs::{baseline,normalize,view,read,write,router}`、`settings.rs::effective`、`legacy_contracts.rs::service_router`、`legacy_service_v1.rs::{Boundary,guard,router}`、`main.rs::Service`、原 `app_settings` schema/统一设置迁移、`error.rs`、`rust/tests/bilibili_settings_v1_isolated.py`、`contract_orchestrator_v6.py`、`SettingsPublishPage.tsx` / `ModelProvidersWorkspace.tsx`。注意投稿模板允许空标签，与真正投稿验证不同；Rust 的更新 DTO 拒绝额外 version/force 字段，C 保留 422 状态，未补造新版本协议。
- C `bilibili_settings.c` 复刻默认模板、旧占位 tags 隐藏、Unicode trim/字符数量、别名优先级/移除、标签去重限制、版权和 flags 校验、任意扩展 meta 字段；保持原 `app_settings('bilibili.publish')` 行、advisory transaction lock、空更新版本不增长、非 object 冲突、公有 API 及独立服务 HMAC 两条入口；不触发真实投稿。
- `bilibili_settings_differential.py` 使用实际 Rust/C 双运行时、隔离 PG18 全 schema、独立随机端口和存储，比较默认、已有/未知设置、旧模板、别名、Unicode、重复标签、非对象、空更新、错误/授权和数据库 JSON/version。两类入口均通过，422 文本/内容类型仍有差异，未标记 contract_verified。无生产读写或平台请求。

### 本次迁移记录：原片摘要与媒体 probe 租约控制

- 对照 Rust `storage.rs::AssetRegistry::{resolve_existing,sha256,register}`（1 MiB 分块及对象引用/GC fence）、`ingest.rs::{download_youtube,find_finished_video,source_duration_ms,duration_ms_from_probe}`、`media/ffmpeg.rs::probe_video`（kill_on_drop、30 s 超时）、`download_runtime.rs` 完成候选/后端选择、`executor.rs::drive_stage/worker_loop_inner` 的 5 s 暂停/30 s 续租，以及 `scheduler.rs::{heartbeat,suspend_claim,defer_claim}` 的 attempt 与租约围栏；复核原 source recovery 测试、C 手动调用与 `DashboardPage.tsx/useTaskRealtime.ts` 下载进度。保持 99/100 提交语义与现有 HTTP DTO。
- C `safe_read.c` 在保持 fd/pread、原 SHA256、字节数、offset 的前提下增加分块 guard；`download_reuse.c` scoped Worker 从领取后到 hash、ffprobe 捕获/退出等待检查持久暂停及续租。probe 使用原安全 fd、16 KiB 输出、30 s 限时、独立子进程组；与旧 manual/no-pause 入口区分。非阻塞 poll 避免 stdout 无数据或提前关闭时卡住。candidate probe 的租约错误不能被吞成无效媒体；根候选和 backend 前后探测均在 Worker lease 下。不改变历史原片、原 receipt、proof、GC 与完成事务的最后 fence。
- 验收：assert-enabled 2 MiB+19 字节 SHA 测试验证已知摘要、完整大小、fd offset 不变、chunk guard 中止保留 error/未写结果；隔离 PG18 实际 Rust/C source recovery 全套通过，新增真实阻塞 ffprobe 暂停（Rust root、C tick/root/backend/提前关闭 stdout 后等待），均返还 attempt，不写原片；四项旧 download 回归、13 类 metadata 差分及阻塞/续租/GC 竞争、13 类 cover 差分及 3 类竞争、Debug CMake、217 route audit 全部通过。
- 一次不可中断的文件系统 read 仍可能延迟 cooperative guard；通用 Worker、typed IO/network deferral、完整 Rust/C 契约尚未迁完，路由计数保持 95 implemented/7 partial/115 not_started/0 contract_verified。

### 本次迁移记录：metadata-only 子进程控制与身份校验

- 改动前逐项对照 `rust/src/youtube_meta.rs::{read_downloaded_info,parse_downloaded_info,recover_downloaded_info,extract_info,meta_view,persist_downloaded_info}`（64 MiB stdout、90 秒读、独立 30 秒退出、kill_on_drop、metadata-only optional failure、serde_json duplicate-last）；`youtube_settings_v1.rs::{runtime,prepare_cookie_copy}`、`download_runtime.rs::{original_transport_args,original_extractor_args}`、`ingest.rs::download_youtube` 原 proof/资产提交顺序、`executor.rs::worker_loop_inner` 与 `scheduler.rs::{heartbeat,suspend_claim,defer_claim}` 的 5s 暂停/30s 续租/返还 attempt、`src/web/src/api/tasks.ts` metadata DTO；对应 C `youtube_sources.c::run_source_process/vr_youtube_extract_metadata_json`、`youtube_meta.c::vr_youtube_downloaded_info_prepare`、`download_reuse.c`、已有 downloader/cover worker supervisor，及原 `downloaded_metadata_differential.py` / `youtube_metadata.py` 测试。
- scope 明确的 C recovery Worker 在 metadata-only 子进程启动、stdout 捕获和进程退出等待期间检查持久暂停、续租、独立 90s/30s 限时；按块限定 drain 防止连续 stdout 饿死检查。独立 POSIX 子进程组在超限、暂停、lease 丢失或失败时被回收（即使子孙保留 stdout）；暂停/失权不是普通 optional metadata 缺失，不写原片或元数据，暂停退款；普通 extractor 失败仍可保留 verified raw/旧 metadata。其它无租约 resolver/scan/API 使用原 wrapper，不接入 worker lease；提取 ID 校验使用与 Rust 一致的 duplicate-last canonical 视图，返回的原字节不改。没有调整 schema、生产服务或 HTTP 同步 action 的 Worker 所有权。
- 在隔离 PG18 与实际 Rust/C worker、离线可控 yt-dlp 上扩展 `downloaded_metadata_differential.py`：13 类 Rust/C metadata 差分（新增 fallback duplicate-last ID 正反两例）通过；原 Rust/C 阻塞 stdout 中暂停返还 attempt、C 子进程组清理及 stdout 已关闭后的退出等待暂停均通过；实际观察 30s lease 更新后撤销 token，旧 worker 停止且旧 raw/metadata 无变更，进程组无存活子进程。原 stale-token、错误 ID 侧车竞争、metadata GC fence、Debug 构建/断言、217 路由 audit、原 metadata GET/POST 与四项下载回归通过；最终 downloaded_cover_differential.py 13 类差分及 3 类竞争、source_recovery_differential.py 完整全链路均重跑通过，隔离测试容器已清理。普通 checkpoint hash/probe 的持续续租、typed I/O/network 分类与通用 Worker 循环仍待迁移。两条下载 API 保持 partial/inventory_only，不部署。

### 本次迁移记录：下载封面准备与原片事务

- 改动前核对 `rust/src/youtube_meta.rs::{pick_thumbnail_url,thumbnail_url,PreparedCover,prepare_downloaded_cover,persist_downloaded_cover,original_thumbnail_selection_and_allowed_redirect_hosts}`：area + preference×10 饱和运算、首个最高分、src/thumbnail/Unicode trim 回退；HTTP(S) 四个允许域及其子域、五次重定向、30 秒、1–50 MiB 含流式上限、设置代理与 UA、FFmpeg 1146×717 scale/crop、60 秒、SHA/随机 key、同 task SHA 去重、object/ref/asset 与 Drop 回滚。对照 `youtube_settings_v1.rs::runtime`、`ingest.rs::download_youtube` 的原片 proof 顺序、原片已存在的 early return、可选封面错误与 raw/sidecar transaction、`storage.rs::resolve_existing`、`executor.rs::worker_loop_inner` 的 5s 暂停/30s 心跳和 `scheduler.rs::{heartbeat,suspend_claim,transition}`、`legacy_contracts.rs::converted`、原 `assets/storage_objects/storage_object_refs`、`src/web/src/api/tasks.ts` 的 cover_asset DTO；对照 C `youtube_meta.c` 的已验证 JSON、`settings_youtube.c` 的 runtime 输入、`download_reuse.c` 的 proof/lease/GC 事务、`youtube_sources.c` supervisor、安全文件与 `task_upload.c` FFmpeg 基础层。
- C `download-recovery-run` 在 raw proof 匹配后才选择并准备封面，缺失/损坏 sidecar 的 metadata-only fallback 同样可产生封面。每次 URL/重定向校验，使用原代理、UA、限额及转码参数；C 额外禁止 URL 凭据和 FFmpeg 网络/任意媒体清单解复用，仅允许列出的图像格式，有意比 Rust 的通用 FFmpeg 输入更严格。HTTP 和转码中每 5 秒检查暂停、30 秒续租；失败可保留原片和已有 cover，暂停返还 attempt。仅在最终 raw/metadata/proof/lease/GC 事务内链接经验证 inode，不覆盖已有文件；按任务+SHA 去重，写 live storage object/task ref/cover_image asset，提交失败或重复清理私有临时目录和未提交链接。旧原片已存在时不重新获取 cover。
- 差分测试 `downloaded_cover_differential.py` 通过本机不转发 HTTP 代理和真实 FFmpeg 图像，原 Rust trial-worker/C recovery-run，隔离 PG18 全 schema：13 类真实 Rust/C 差分（评分与首个并列、fallback、metadata-only 恢复、相对重定向、越权跳转、不允许最高分 host、重定向上限、HTTP 拒绝、流式超限、坏图、按 SHA 去重、原片存在、raw 错哈希）；比较请求序列/UA、JPEG 实际字节 SHA/尺寸、DB object/ref/asset、旧封面和重放。额外 C 三类竞争（lease 撤销、HTTP 阻塞中暂停返还 attempt、旧 raw 文件重新出现导致事务回滚及删除未提交 cover 链接）全部通过。Debug CMake、断言 test、217 路由 audit、原 metadata 11 类差分与 metadata 竞争、download_reuse/lease/attempt/task_youtube_download 回归通过；最终 source_recovery_differential.py 全链路重跑通过，测试容器清理。不放宽生产域名或调用真实外网。该范围不包括新普通 workflow 的封面生成或同步 HTTP action 完整 Worker 化。两条下载 API 仍为 partial/inventory_only，0 full contract_verified，未部署生产。

### 本次迁移记录：下载 sidecar 元数据恢复与持久化

- 改动前逐项对照 `rust/src/youtube_meta.rs::{meta_view,read_downloaded_info,parse_downloaded_info,recover_downloaded_info,extract_info,persist_downloaded_info,latest_info,read_metadata,prepare_downloaded_cover,persist_downloaded_cover}`、`ingest.rs::download_youtube` 的 99 进度、原片 proof、metadata/cover 与资产提交顺序、`scheduler.rs` lease/settlement、原 `youtube_video_meta/assets/storage_objects/storage_object_refs` schema、`rust/tests/legacy_missing_actions_v1_isolated.py` 和 `src/web/src/api/tasks.ts` 的 metadata/asset DTO；对照 C 已有 `youtube_meta.c::metadata_view/vr_task_youtube_metadata_fetch`、`youtube_sources.c::vr_youtube_extract_metadata_json`（metadata-only）、`vr_json_write_canonical`、`safe_read.c::vr_storage_write_atomic` 与 `download_reuse.c` 的 proof/GC/lease 事务。
- `download-recovery-run` 中对已下载的 staged video 读取同目录 `source.info.json`：保持原文件字节及 SHA256/size；合法 JSON 中原视频 ID 或 metadata view 不匹配则拒绝，不静默重取；缺失/空/截断时仅 `--skip-download --dump-single-json`，可选 metadata 上游失败仍保留媒体和已有元数据。使用原 JSON duplicate-last 语义、Unicode trim、完整 description 持久化（API view 仍截断 30,000 字符）、uploader/channel 回退 256 字符、upload_date 32 字符、非负时长整数截断。仅在最终持原 proof/lease/GC 事务且 raw 哈希匹配时原子修复及 read-back、写 `youtube_video_meta`、原 staged sidecar storage object/task reference 与 metadata_json asset；错误哈希、旧 token、metadata GC 或已有有效侧车变化不写 raw/metadata receipt，重复不增资产。与 Rust 相比推迟 fallback 文件落盘到最终 fenced 事务，有意不覆盖后出现的有效侧车。
- 新增 `downloaded_metadata_differential.py`：独立原 PG18 schema、实际 Rust trial-worker/C recovery-run、离线 metadata-only 子进程和真实媒体，11 类差分（有效、缺失、截断、空、上游失败、错误 fallback ID、错误本地 ID、重复 ID、无效标题、raw 错哈希、原片已存在），比较原完整数据库字段、API view、sidecar SHA/size、引用、历史记录及重放；额外 C 验证 metadata 读取时 lease 被撤销、有效错误 ID 文件竞争和 GC fence。测试还发现旧 C GET metadata 的 task source_url 结果已释放仍被使用，改为保持结果生命周期并复用与 Rust 一致的 metadata_view；原 `youtube_metadata.py` GET/POST 与四项下载回归通过。最终 `source_recovery_differential.py` 完整回归、Debug CMake 构建及断言测试均通过，隔离测试容器已清理。封面选取、下载安全/图片转码、封面资产持久化、metadata-only 子进程周期性暂停与完整 Worker 循环仍待实现；下载路由继续 partial/inventory_only，不部署生产。

### 本次迁移记录：原片恢复 Worker 的实际 downloader 执行

- 逐项核对原 `rust/src/ingest.rs::{SourceRecovery,find_finished_video,download_youtube}`、`download_runtime.rs::{run,run_attempt,Backend::fallback,FailureKind,DiagnosticTail,record,active_progress}`、`executor.rs::worker_loop_inner`、`scheduler.rs::{claim_scoped,heartbeat,settle_locked,fail,suspend_claim,defer_claim}`、`youtube_meta.rs::{read_downloaded_info,parse_downloaded_info,recover_downloaded_info,prepare_downloaded_cover,persist_downloaded_info,persist_downloaded_cover,meta_view}`、原 `source_recovery_v1_isolated.py` / 下载 fallback 测试以及前端下载进度和队列暂停 DTO。对照 C `youtube_sources.c` 的 backend 目录与进度 supervisor、`download_progress.c`、`worker_failure.c`、`download_reuse.c`、`youtube_meta.c` 和安全存储基础层。
- 新增明确指定 task/workflow 的 `download-recovery-run`：同一次 native lease 执行原路径和 generation 根 checkpoint 重用、四种独立 backend 目录扫描/恢复、C yt-dlp fallback 及 ffprobe；缺失时只写 `v2/raw/{task}/recovery-{workflow}/{backend}/source.ext`，不覆盖历史文件。领取后、传输前及最终提交均复查原 proof、task/workflow/job/generation、活跃 token、GC/发布 fence；对子进程每 5 秒检查持久暂停、30 秒续租，强制停止进程组并返还暂停的 attempt。修复原 C stalled 分类未进入同 backend 重试的问题；旧同步/检查点命令保留既有语义。
- 真实下载结果再由安全文件描述符 SHA256/size/ffprobe 验证，错哈希、有效但错误视频 ID 的 info.json 拒绝恢复，旧原片重新出现/lease 失效/GC 或发布历史变化不覆盖。保持原 raw asset ID、历史成功 receipt、99 进度与 download-only 结算；已完成 backend checkpoint 重用不重复传输。现阶段只校验本地 sidecar 的身份和 metadata view，metadata-only fallback/原 sidecar 与封面持久化、完整长期 hash/probe heartbeat、真实 ENOSPC/upstream typed deferral 与全队列 Worker 循环仍待迁移。
- 在隔离 PostgreSQL 18 全 schema、真实小视频、离线 yt-dlp 代用品下跑实际 Rust `trial-worker` 与 C 入口差分（fallback 两次子进程但只领取一次、正确/不同原片 SHA、错误 video ID、固定分类的下载失败、重试状态、恢复目录重用、并发 lease、发布/GC fencing、暂停终止、原片重现/lease 失效/GC 中途变化）。以上扩展的 `source_recovery_differential.py` 两轮通过；最终 Debug CMake/断言、原 `download_reuse.py` / `download_lease.py` / `download_attempt.py` / `task_youtube_download.py` 全部通过。新增慢速 `download_stall.py` 实际等待 120 秒，确认旧无进度子进程被回收、同 backend 启动第二次下载且只消耗同一 native attempt；测试夹具清理也通过。无真实外网下载/投稿或生产数据库、部署操作。两条下载 API 仍 partial/inventory_only。

### 本次迁移记录：下载 Worker 失败重试、暂停和熔断

- 开始前逐项核对 `rust/src/main.rs::Command::{Worker,TrialWorker}`、`executor.rs::{worker_loop_inner,manual_download,trial_worker,infrastructure_reason}`、`scheduler.rs::{queue_paused_tx,record_queue_failure,repeated_error_state,fail,suspend_claim,defer_claim,claim_scoped,heartbeat,event}`、`domain.rs::{WorkItem,Stage,StageOutcome}`、`error.rs::AppError`、`ingest.rs::download_youtube` 的既有/恢复 checkpoint 分支、`download_runtime.rs::record`、`rust/tests/{queue_claim_limits.rs,source_recovery_v1_isolated.py}`；对应 C `worker_failure.c` 已有远程 render 的错误指纹记录、`download_progress.c` claim/heartbeat、`download_reuse.c` 原片恢复、`task_youtube_download.c` 同步请求结算、`pipeline_runs` / `operation_inbox` 兼容视图及前端 `RenderQueuePage.tsx` 自动暂停提示。
- C 共享原有错误指纹规范化（Unicode 空白、SHA256）和 300 秒窗口、不同 task 去重、256 条样本上限；在原 admission advisory lock、task/workflow/job 行锁、generation 与活跃 token 下实现 `vr_download_worker_fail/defer`，与 Rust 对齐重试间隔、耗尽 attempt 的 workflow/task 失败码、第三个不同 task 同错自动暂停并返还当次 attempt、手动全局暂停立即返还、两种已知 download infrastructure reason 退避 60 秒。旧同步 HTTP terminal failure 没有切到此策略，远程 Render failure 仍保持原行为。
- 新增明确指定 task/workflow 的 `download-recovery-tick`，仅在已有恢复检查点时领取一次真正 Worker attempt；成功仍走原片无覆盖恢复结算，错误哈希以原 Rust 错误文本/99 进度/事件和指数退避处理；在检查点处理边界观察全局暂停，保留文件和历史回执。尚不在此入口启动新网络下载、全局循环、完整 metadata/cover、任意错误类型归类或连续 heartbeat/即时中断（耗时验证仍严格校验 lease 后才写入）；未取得 proof 或没有可识别的 checkpoint 不领取。基础设施 defer primitive 已验证，实际下载运行时对 typed error 的接入仍待完成。
- 隔离 PostgreSQL 18 载入原 bootstrap 和全部迁移：真实 Rust `trial-worker` 与 C tick 对比任务/工作流/job、事件、进度、30/60/240 秒退避、retry exhaustion、同 task 去重、三个不同 task 同错熔断及返还 attempt；真实 probe 中途暂停（Rust 可中断，C 在 probe 边界停止）均返还且不写原片；直接 C lease 测试覆盖旧 token/generation、60 秒 infrastructure defer 与无效 reason。原全部恢复 admission/checkpoint 差分、Debug CMake/断言、`download_reuse.py`、`download_lease.py`、`task_youtube_download.py` 和完整隔离 `render_worker.py`（原远程失败、熔断、Rust/legacy worker）回归通过。无 schema/config 变更、无生产 DB 操作、无部署。两条下载 API 仍 partial/inventory_only。

### 本次迁移记录：C 原片恢复检查点（限定 Worker 执行入口）

- 原 Rust 逐项复核：`main.rs::Command::Worker`、`executor.rs::{execute,worker_loop_inner}`、`scheduler.rs::{claim_scoped,heartbeat,transition,settle_locked,fail}`、`ingest.rs::{SourceRecovery,find_finished_video,download_youtube}`、`download_runtime.rs::record`、`storage.rs::collect_workdirs`、原 source_recovery_v1_isolated.py。对照 C 原 `download_progress.c`、`download_reuse.c`、`download_recovery.c`、`task_youtube_download.c`、`safe_read.c` 以及上一节恢复 admission 的旧路径、前端下载 DTO 和数据库兼容视图。
- 新增 `download-recovery-checkpoint TASK_ID WORKFLOW_ID`：针对明确选定的恢复 generation，重读原 asset proof、URL 视频 ID、SHA256/大小与 ffprobe，复用原手动下载 claim 的全局暂停、并发限制、admission advisory lock、真实 lease token 与 attempt；只处理已恢复原片或恢复目录内唯一规范 source.mp4/mkv/webm/mov 检查点。发生竞争、proof 变化、GC、发布历史或 lease 丢失时拒绝覆盖；持任务/工作流/job/object 锁，通过已校验文件描述符原子硬链接、保留旧 asset ID，更新 duration、进度、storage reference、job/workflow/task、原 `workflow.source_recovered` event，绝不进入字幕/配音/投稿。原 staged link 保留以便崩溃后复核。
- 验证：全量 Debug CMake、下载进度断言单测、隔离 pg18 的 `source_recovery_differential.py`（13 个 admission 拦截、跨语言 concurrent admission、实际 Rust Worker 与 C 检查点的 receipt/状态/进度/时长差分、正确与错误哈希、原片已恢复、缺失/多格式/符号链接、proof 改变、全局暂停、活跃/过期 lease、4 个 C Worker 并发、GC 删除中拒绝恢复）通过；原 `download_reuse.py`、`download_lease.py`、`task_youtube_download.py` 回归通过，测试容器清除。
- 作用域边界：本入口不扫描全队列，不启动 yt-dlp，不尝试迁移 metadata/cover、副作用、格式搜索完整语义、原 Worker 失败重试/熔断/暂停中断；未领取的无效检查点交原 Rust 工作流处理，领取后失败的 lease 由原超时回收路径处理。尚不可替换 Rust Worker。下载 API 路由保持 partial、inventory_only。

### 本次迁移记录：原片缺失恢复 admission（C 入口 / Rust 执行）

- 改动前逐项对照 `rust/src/legacy_missing_actions_v1.rs::{enqueue_youtube_download,native_youtube_download,valid_media,latest_asset}`、`rust/src/scheduler.rs::{recover_missing_download,insert_job,event}` 及 Download 成功分支、`rust/src/ingest.rs::{SourceRecovery::from_asset,download_youtube}` 的 proof 重读、校验、独立恢复目录与原片硬链接恢复、`rust/src/task_ownership.rs::BLOCKERS`、`rust/src/storage.rs::{checked_key,resolve_existing,publication_cleanup_blocked}`、原 `pipeline_runs` / `operation_inbox` 兼容视图、`storage_objects` / `storage_workdirs` / reference schema、`rust/tests/source_recovery_v1_isolated.py` 及前端原下载动作/进度 DTO。C 原 `task_youtube_download.c` 同步/异步入口、现有 ownership guard 和 recent recovery cleanup guard 也逐项复核。
- 新增 `services/download_recovery.c`，复用同一任务行锁和完整 ownership/publication/cleanup guard，只在历史成功 receipt、task-owned v2/raw asset、原 key、SHA256、size 与确实缺失的安全存储路径形成证明且无活动 GC 时，写恢复专用 generation、4 次限额、原 proof、禁止发布/配音的配置、live object pin、task 状态及 workflow event。同步入口返回原 409 结构化 in-progress，异步返回原 queued DTO；重复/并发不创建额外代次。不重放历史成功回执，不修改原 asset，仍由已有 Rust Worker 执行真实恢复。
- 完整 Debug CMake 和断言进度单测通过。新增 `backend/c/tests/source_recovery_differential.py`，独立 pg18 应用原 bootstrap 与全部 43 个迁移，启动相同 Rust 基线与 C API，核对 13 个拒绝恢复边界、两个入口的 DTO、proof/4 次限额、live pin、历史数据、并发只入队一次；实际 Rust Worker 消费 C proof，正确字节恢复到原 key、错误 hash 拒绝、原有成功 receipt 和 asset 保留且无生产投稿。现有 recent resume、enqueue 和 sync download 三项回归均通过。临时容器已移除，生产数据库和服务未使用/修改。
- 此次补足 admission 缺口，不把 Rust 执行当作 C 迁移完成。C 原生异步 Worker 与恢复执行/lease/settlement 仍待迁移；两条下载 route 保持 partial、inventory_only。

### 本次迁移记录：发布平台开关 GET/PUT

- 迁移前完整读取 `rust/src/publish_platforms.rs` 的四平台校验、`normalized`、`sau_configured`、`social_enabled`、`enabled`、`read`、`update` 及注册路由；同时对照 `rust/src/settings.rs::effective`、`rust/src/config.rs` 的 SAU 四条件、`rust/src/error.rs::AppError::into_response`、原 `app_settings` schema、`rust/tests/{sau_publish_isolated.sh,contract_parity_64.py}` 与前端 `SettingsPublishPage.tsx`、`SettingsAutoPage.tsx`、`api/publish.ts` 调用。其余调用 `enabled/social_enabled` 的 Rust 投稿执行链仍未迁移，本次仅实现设置路由。
- C 新增 `services/publish_platforms.c`，保留原 canonical `publish.platforms` 行、四平台默认值与布尔类型检查、隐藏未经 SAU opt-in 的社交平台、拒绝非法平台与未经许可启用、advisory transaction lock、version 与 updated_at；不新增 schema、配置或平台发布能力。
- 完整 C Debug 构建通过。新增 `backend/c/tests/publish_platforms_differential.py`，用 Link 上独立运行的原 Rust API（a829cd4，确认当前 Rust 源树无差异）和 C API，共享一次性独立 pg18 容器并逐用例重置数据。测试通过：无行默认、非对象及异常类型旧值、SAU 开/关、业务错误 DTO、未认证请求、重复更新与版本、并发启用两平台、错误 payload 状态码。每个场景比较返回值及实际持久化状态，未使用生产数据库或发送投稿。无效 JSON 提取器的具体文本/通用 HTTP 边界尚未差分，因此两个路由为 implemented、contract_status 继续 inventory_only。

### 本次迁移记录：同步 YouTube 下载 action 的缓存响应

- 开始改动前复核了 `rust/src/legacy_missing_actions_v1.rs::native_youtube_download` 与 router、`rust/src/ingest.rs::download_youtube`、`rust/src/executor.rs::manual_download`、`rust/src/download_runtime.rs` 下载执行与资产恢复逻辑、`rust/src/youtube_meta.rs::{fetch_metadata,meta_view}`、`rust/src/youtube_settings_v1.rs` runtime 配置和旧 Python ledger fence；同时对照相关 Rust 隔离测试与 `src/web/src/api/tasks.ts` DTO。完整调用链在上一条 YouTube 下载迁移记录中列出。
- C 现在接通原 `POST /tasks/{task_id}/actions/youtube_download` 路由。有效 `video_raw` 已存在时，先沿用原 metadata 校验/缓存/yt-dlp metadata-only 提取，再验证原片与可选 cover 文件，并返回 `metadata`、`metadata_asset`、`video_asset`、`cover_asset` DTO；asset 字段逐项匹配 Rust 的 `legacy_asset`。保留历史 Python 操作 lease、活动下载和终态任务的冲突边界。该历史检查点成功回执但文件缺失时仅返回 recovery conflict；最新记录已补 C source-recovery proof admission，执行仍由 Rust Worker 负责。
- `download_progress.c` 提供与 Rust scoped claim 对应的 C 手动下载 job claim 和 lease heartbeat：共享 claim advisory lock、全局暂停、设置的下载并发上限、当前 workflow generation/stage、attempt budget、Rust task ownership 和 canceled fence；claim 事务写入 `job.claimed` event 的 lease token、host 与 boot id。进度 reporter 继续只接受 bounded protocol lines，DB 写回仍按 job lease token fencing。
- `youtube_sources.c` 新增 yt-dlp 单次视频传输执行器：沿用 Rust 的 transport/extractor/cookie/proxy 和 progress-template 参数，隔离子进程组，限制输出行与诊断缓存，周期续租并按 stalled/slow 阈值终止，错误只写固定分类。真实 C 子进程和隔离 PostgreSQL 集成用例验证 claim、progress protocol、lease-fenced DB telemetry 与落盘。
- 在该检查点，下载执行器还只是单次 attempt 原语；当时尚未接入 HTTP action，fallback、输出文件校验、资产登记和 workflow settle 也未迁移，因此 raw 缺失时返回 501。该阶段状态已由下方“同步 YouTube 下载执行与结算”记录推进。
- 在该检查点，C 单线程 HTTP action 没有调用 attempt 原语；`task_youtube_download.py` 与 `download_attempt.py` 只覆盖缓存 DTO、lease 和单次进程调用。之后已补 fallback、媒体探测、成功/失败结算；完整 Rust↔C 差分仍未完成，两条 YouTube 下载路由仍是 `partial`。没有新增 schema、第三方源码或配置格式。
- `backend/c/tests/task_youtube_download.py` 在该检查点验证 DTO、metadata 持久化/复用、cover 有效与缺失、Python lease、运行中/丢失回执、终态、错误 URL 和 Python-owned task；本轮进一步增加了真实 C HTTP 下载、成功/失败 workflow settle 断言。`download_lease.py` 验证 claim、attempt/event、global pause、并发上限、lease expiry 与 canceled fence；`download_attempt.py` 后续扩展到 fallback、媒体校验和 lease 写回。测试仍不是完整 Rust↔C 差分。

### 本次迁移记录：同步 YouTube 下载执行与结算

- 修改前完整阅读了 `rust/src/legacy_missing_actions_v1.rs::{native_youtube_download,enqueue_youtube_download,router}`、`rust/src/download_runtime.rs::{Backend::fallback,run,run_attempt}`、`rust/src/ingest.rs::{youtube_video_id,download_youtube,find_finished_video}`、`rust/src/executor.rs::Executor::manual_download`、`rust/src/scheduler.rs::{restart_at_inner,insert_job,fail}`、`rust/src/youtube_settings_v1.rs` 的 runtime 配置读取，以及 `rust/src/youtube_meta.rs::{fetch_metadata,meta_view}`；对照 `rust/tests/{legacy_missing_actions_v1_isolated.py,source_recovery_v1_isolated.py}` 和 `src/web/src/api/tasks.ts` / `TasksPage.tsx` 的调用、DTO 和错误状态。
- C 改动位于 `src/services/{youtube_sources,task_youtube_download,download_reuse}.c`、`src/infra/storage/safe_read.c` 及对应 `include/videoroll/` 接口。manual action 现在创建 download-only generation、执行 lease-fenced claim、运行 yt-dlp fallback、验证最终文件并在事务内登记 storage object/reference、`video_raw` asset、task 状态、job/workflow receipt 与 events；然后走原 DTO/metadata 缓存路径。安全目录创建沿 storage root 逐段使用 `mkdirat/openat` 和 `O_NOFOLLOW`。没有更改 schema、配置名或配置格式。
- 外部运行时仍为项目既有 yt-dlp、ffprobe，检测到兼容版本和可用 `aria2c` 时沿用 Rust 的 parallel backend；不复制第三方源码或新增库。持久化使用已有 libpq 层，摘要使用现有 OpenSSL EVP 存储层。
- 验证：CMake 完整构建通过；`vr_download_progress_test` 通过；隔离 PostgreSQL 克隆上的 `download_lease.py`、`download_attempt.py`、`task_youtube_download.py` 均通过。fake yt-dlp 触发 native→TV/Android/Web format fallback；HTTP 集成用例验证下载后 raw 文件内容、ffprobe duration、metadata/asset DTO、task/job/workflow 成功结算、抽取器失败时的 502 与 failed settlement、以及重复请求缓存。该用例不是完整 Rust↔C 响应差分。
- 未覆盖真实网络下载、生产 aria2/yt-dlp 版本组合、下载最终失败后的独立 API/settlement 故障注入，以及 Rust missing-result source-recovery proof。`youtube_download_enqueue` 仍只迁移 admission，执行仍属于 Rust Worker。两条 route 继续标 `partial`，`contract_status` 不变为 `contract_verified`。

### 本次迁移记录：YouTube 手动下载入队 admission

- 修改前完整阅读 `rust/src/legacy_missing_actions_v1.rs::{enqueue_youtube_download,native_youtube_download,router}`、`rust/src/scheduler.rs::{restart_at,restart_at_inner,insert_job}`、`rust/src/ingest.rs::{youtube_video_id,download_youtube}`、`rust/src/executor.rs::manual_download`、`rust/src/youtube_meta.rs::{fetch_metadata,meta_view}` 和 `rust/src/error.rs::AppError::into_response`；对照 `rust/tests/{source_recovery_v1_isolated.py,legacy_missing_actions_v1_isolated.py}` 中入队、重放、旧 Python lease、文件缺失、失败/未知回执和原 DTO 断言，以及前端 `src/web/src/api/tasks.ts` / `TasksPage.tsx` 调用。
- C 新增 `services/task_youtube_download.c` 与 HTTP handler。它保留 YouTube/终态筛选、原 `youtube-download:{task_id}` Python ledger fence、pending/running/awaiting 的幂等 queued、成功 raw 文件存在时的 completed、unknown/失败回执冲突、workflow 状态 fencing、publication fence，以及新 generation 的原配置合并、download-only flags、4 次 bounded retry、operation key、任务 error 清理与 workflow event。
- 目前 C 只接管 admission 和已存在 raw 文件的检查；yt-dlp 下载进程、进度与失败重试仍由 Rust Worker 执行。C 还没有实现 Rust `recover_missing_download` 的 source-recovery proof 流程，因此“已有 succeeded receipt 但文件丢失”继续 fail closed 并要求 reconcile。没有新增 schema 或第三方依赖；该 API 路由标为 `partial`，不能把 durable enqueue 当作完整媒体下载迁移。
- `backend/c/tests/task_youtube_download_enqueue.py` 在隔离 PostgreSQL 与真实 C HTTP 下通过，覆盖六路并发仅创建一个 generation、配置与 4 次 retry、重复请求、非 YouTube/FAILED/Python-owned task、历史 Python lease、existing active job、verified cached raw、缺失 raw、unknown 和 failed receipt。CMake 构建通过。未启动 Rust Worker，也未做完整 Rust↔C 响应差分；后续要迁移 C 下载执行器和文件/metadata/cover settlement 后才能移除该 partial 状态。

### 本次迁移记录：近期失败任务恢复

- 修改前完整对照 `rust/src/task_manual.rs` 的 `BulkQuery`、`resume_recent`、`resume_recent_one` 和路由；`rust/src/scheduler.rs` 的批量恢复 guard、`restart_recent`、`restart_at_inner`；`rust/src/domain.rs::Stage`、`rust/src/subtitle_resume_v1.rs::{asset_digest,prepare}`、`rust/src/subtitle_jobs_create_v1.rs::{config,create}`、`rust/src/media/ffmpeg.rs::latest_asset_key`、`rust/src/task_ownership.rs` blockers、`rust/src/storage.rs::publication_cleanup_blocked`、`rust/src/maintenance_publish_timeout_v1.rs::publication_fence`，以及相关 schema 和完整 `rust/tests/bulk_resume_v1_isolated.py`。同时核对 C 的 subtitle admission/resume、task ownership、publish reconciliation 和 task-control 锁实现。
- C 新增 `services/task_resume_recent.c` 和 HTTP 入口，保留默认/最大窗口与批量上限、最近失败任务排序、Rust-owned 和未知许可证筛除、逐任务结果计数。原生 workflow 只允许 download/subtitle/render/dubbing 可恢复 stage，按任务快照和账本 `NOWAIT` 锁 fencing，拒绝活动租约、未结发布/清理等 blocker，并以新 generation、operation inbox key 和 workflow event 接续。旧任务路径复用 C subtitle resume admission，校验原始请求、raw asset 实际 SHA-256 和历史 checkpoint；YouTube 按 raw 文件是否存在选择 download/subtitle，local 缺少字幕历史时跳过。没有改 schema、配置格式或第三方依赖。
- `backend/c/tests/task_resume_recent.py` 在隔离 PostgreSQL 和真实 HTTP 下通过，覆盖原生失败 stage、YouTube 下载/字幕分支、旧请求与 checkpoint 保留、未知许可证/local/publish 拒绝、窗口和上限、重复请求及并发 generation fence；同一隔离环境下 subtitle jobs 与 task create 回归通过。CMake 构建和 route audit 通过。该测试不是完整 Rust↔C 响应差分，因此路由标为 `implemented`、`contract_status=inventory_only`。

### 本次迁移记录：任务创建

- 修改前完整对照 `rust/src/legacy_contracts.rs::{CreateTask,create_task,read_task}`、`rust/src/scheduler.rs::{create_youtube_source_task,create_youtube_source_task_inner}`、`rust/src/ingest.rs::{validate_youtube_url,youtube_video_id}`、`rust/src/database.rs::task`、`rust/src/error.rs::AppError::into_response`、原 `tasks`/`ingested_videos` schema 和唯一键，以及 `rust/tests/{production_schema_rehearsal.py,canonical_tables_v1_focused.py}`、`src/web/src/pages/TaskNewPage.tsx` 的请求。
- C 在 `services/task_create.c` 接受原 local/YouTube 请求字段，保留 license/proof 校验、priority clamp、Unicode `created_by` 长度、local 空 source URL 规则及 `TaskRead` DTO。local Task 与 runtime ownership 标记同一事务写入；YouTube 使用现有 `ingested_videos(platform,source_id)` 唯一键和 advisory lock，canonicalize URL，拒绝指向 Python 所有任务的重复 source，并且仅新任务写 proof。读取响应使用无读时补偿的可见任务 view。
- C 将既有 YouTube ingest task 创建函数暴露为共享服务并补上 priority 参数；`/youtube/ingest` 仍传 0，`POST /tasks` 传入 clamp 后的值。复用 libcurl、ICU、libpq 和现有 schema，没有新增配置或依赖。
- `cmake --build backend/c/.deps/cmake-build --target videoroll-c -j2` 和 route audit 通过。`backend/c/tests/task_create.py` 在隔离 PostgreSQL/真实 HTTP 上验证 local/YouTube DTO 与写入、边界 validation、source dedupe、并发创建、Python-owned duplicate conflict，并回归 `/youtube/ingest` priority 0 与 dedupe。没有做完整 Rust↔C 请求响应差分；该路由为 `implemented`、`contract_status=inventory_only`。

### 本次迁移记录：批量 stop/resume

- 修改前完整对照 `rust/src/legacy_contracts.rs::{bulk_change,stop_all,resume_stopped}`、路由注册，`rust/src/scheduler.rs::{bulk_task_control,STOPPABLE,FAILED_LIVE,lock_control_ledgers,stop_task_locked,resume_task_locked,task_control_fence,control_flow,stop_historical_runs}`、`rust/src/task_ownership.rs::BLOCKERS`、`rust/src/error.rs::AppError::into_response`，以及完整 `rust/tests/task_controls_v1_isolated.py`。
- C 两条入口共享单任务 controls 的事务服务。批量选择按 task UUID 排序并一次锁住候选 task，最多读取 1001 行以复现 1000 上限；账本使用同一组 `SHARE ROW EXCLUSIVE NOWAIT` 锁。任务级业务冲突跳过并继续，数据库错误回滚整个批次；FAILED 只纳入仍有 queued/running subtitle/render 或 current native reversible job 的任务。响应保留 `matched_count` 和 `changed_count`。
- 不新增 schema、配置或第三方依赖。两条路由标为 `implemented`，`contract_status` 仍为 `inventory_only`；没有把编译通过当作完整 Rust↔C 契约差分。
- `cmake --build backend/c/.deps/cmake-build --target videoroll-c -j2` 通过。`backend/c/tests/task_bulk_control.py` 使用隔离 PostgreSQL 克隆与真实 HTTP 验证 FAILED-live 入选、冲突跳过、历史 Hatchet outbox、native 同代恢复、1000 上限、单事务回滚和 NOWAIT 锁冲突；同一构建下 `task_control.py` 与 `task_upload.py` 回归也通过。

### 本次迁移记录：单任务 stop/resume

- 修改前完整对照 `rust/src/legacy_contracts.rs::{stop_task,resume_task,read_visible_task}`、`rust/src/scheduler.rs::{stop_task_compat,resume_task_compat,stop_task_locked,resume_task_locked,task_control_fence,control_flow,stop_remote_render,stop_historical_runs}`，以及 `rust/src/task_ownership.rs::BLOCKERS`、`rust/src/error.rs::AppError::into_response`、`rust/tests/task_controls_v1_isolated.py` 和 `src/web/src/api/tasks.ts`、`src/web/src/pages/TasksPage.tsx` 的调用。
- C 在 `src/services/task_control.c` 复现 task 行锁与账本 `NOWAIT` 锁、未结投稿/external workflow fence、Python 历史 Hatchet cancel intent/outbox、native current-generation job 验证、远程 render 暂停、subtitle lease 清理、workflow event 以及 FAILED 阶段恢复映射。任务响应通过无读时补偿的 compatibility view 返回，避免改变 Rust `read_visible_task` 的 side effect 边界。
- `task_publish_reconcile.c` 现在通过共享 helper 读取同一份 Rust BLOCKERS predicate，保留其 `task_publishing` 特例。没有新增 schema、配置或第三方依赖。
- `cmake --build backend/c/.deps/cmake-build --target videoroll-c -j2` 通过。隔离 PostgreSQL/真实 HTTP 用例 `backend/c/tests/task_control.py` 通过，覆盖 Python 静止任务停止/恢复、native workflow 同代暂停恢复、FAILED checkpoint 映射、未结发布拦截、404、历史 Hatchet outbox，以及既有 GET task 发布状态协调回归。没有做完整 Rust↔C 请求响应差分，两条路由标为 `implemented`，`contract_status` 仍为 `inventory_only`。

### 本次迁移记录：任务封面与本地视频上传

- 修改前完整对照 `rust/src/assets.rs::upload_video_form`、`rust/src/legacy_cover_v1.rs::{upload,detect,canonicalize}`、`rust/src/legacy_contracts.rs` 的任务所有权与路由注册、`rust/src/storage.rs` 的存储 key/对象引用规则、`rust/src/error.rs::AppError::into_response`、相关 PostgreSQL schema，以及 `src/web/src/api/tasks.ts` 的调用和响应 DTO。
- C 在 `src/services/task_upload.c` 增加 multipart 分块解析和文件直写：视频保留 local V2 任务门槛、mp4/webm/mkv/mov 扩展名校验、80 GiB 限额、非空/ffprobe 视频与时长验证、CREATED→INGESTED 状态推进和 201 DTO；封面依据 JPEG/PNG/WebP 文件签名识别，保留 50 MiB 上传上限、ffprobe 尺寸/像素/codec 检查、FFmpeg 单帧规范化和 200 DTO。两者继续写入现有 `assets`、`storage_objects`、`storage_object_refs` 表，并沿用 2 天保留时间和 Rust-owned 任务边界。
- HTTP 层使用 libwebsockets body callback 流式接收，不受一般 JSON 请求体 2 MiB 缓冲限制；临时文件在任务存储目录内通过 no-follow 打开、锁定并安全清理。ffmpeg/ffprobe 通过既有 `VIDEOROLL_V2_FFMPEG`、`VIDEOROLL_V2_FFPROBE` 配置调用；没有新增第三方源码、schema 或配置格式。
- `cmake --build backend/c/.deps/cmake-build --target videoroll-c -j2` 通过。`backend/c/tests/task_upload.py` 对隔离 PostgreSQL 和真实 HTTP multipart 请求通过，覆盖视频落盘/hash/任务状态、封面规范化与 hash、非 local 任务、错误扩展名、multipart 字段名、无效图片和非 Rust 任务。没有做完整 Rust↔C 请求响应差分，两条上传路由标为 `implemented`，`contract_status` 仍为 `inventory_only`。

### 本次迁移记录：任务最终视频加入 playout

- 修改前完整对照 `rust/src/legacy_missing_actions_v1.rs::add_asset_to_playout`、`rust/src/playout.rs` 的候选资产、文件名清理/冲突分配、历史 Python link 复用、文件传输、校验与登记流程；读取 `rust/src/storage.rs` 的 key/文件/对象引用逻辑、`rust/src/legacy_contracts.rs::read_task`、`rust/src/error.rs::AppError::into_response`、原表及引用表迁移、`VIDEOROLL_V2_PLAYOUT_ROOT` 配置和前端 `src/web/src/api/tasks.ts::addToPlayout` 调用。
- C 在 `src/services/task_playout.c` 实现任务归属与 `video_final` 校验、Python 历史 link 兼容、稳定安全文件名和三阶段冲突分配、目录描述符 no-follow 校验、硬链接/原子复制、SHA-256 验证、原 `playout_asset_links` 写入、`storage_objects` 与 `storage_object_refs` 登记，并生成原 V1 DTO。HTTP POST 路由接入现有配置；没有改 schema、配置格式或引入新依赖。
- 新增 `backend/c/tests/task_playout.py`，在隔离 PostgreSQL 和存储目录覆盖响应字段、同文件系统硬链接、跨文件系统原子复制、幂等重放、同名冲突、Python 历史记录兼容、资产归属/类型错误及对象引用。CMake 构建和该集成用例通过。没有做 Rust↔C 全量请求响应差分，契约状态仍为 `inventory_only`。

### 本次迁移记录：任务资产下载/播放流和 dubbing history

- 修改前完整对照 `rust/src/legacy_contracts.rs` 中 `task_assets`、`asset_for_task`、路由注册和可见任务校验；完整读取 `rust/src/assets.rs` 的 `parse_range` 与 `download`、`rust/src/storage.rs` 的 `checked_key`/`resolve_existing`、`rust/src/database.rs::asset`、`rust/src/error.rs::AppError::into_response`。Dubbing history 同时完整对照 `rust/src/legacy_contracts.rs::dubbing_jobs` 与 C 的 `vr_task_dubbing_jobs_json`。
- C 的下载和播放流路由现在共享 task+asset 归属检查、no-follow 安全打开、单段和 suffix Range、MIME 映射及 `private, no-store` 响应头。修正 `dubbing_history` 路由名与 C 分发条件不一致的问题，并补上 C SQL 的 `aligned_srt_key` JSON 路径闭合引号；否则该 handler 会因 SQL 语法错误返回 500。
- 没有新增第三方库、schema 或配置项。新增的 HTTP 行为复用了 `vr_storage_open_file` 和现有 libwebsockets 文件流；两条 asset 路由更新为 `implemented`，仍保留 `inventory_only` 契约状态。`POST /remote/auto/youtube` 的 C 状态同步为 `partial`，与生成的 C 路由表一致。
- CMake 构建通过；隔离 PostgreSQL 下 `backend/c/tests/render_worker.py` 通过 native、Python 和 local worker 场景，并覆盖 task asset Range/MIME/cache、asset 不存在、未授权和 dubbing history 空列表。该测试没有做 Rust↔C 全量响应差分，所以没有把任何路由标为 `contract_verified`。

### 本次迁移记录：原生视频资产删除

- 修改前完整阅读 `rust/src/legacy_asset_delete_v1.rs` 的删除事务，并核对 `rust/src/storage.rs::AssetRegistry::checked_key`、原始路由注册、playout 表迁移、对象引用表和 C 的 PostgreSQL 事务接口。Rust 语义是元数据事务加延迟 GC 请求，不调用文件删除。
- 新增 C 删除服务：先锁任务及资产行，只允许 `runtime_owner='rust'`、`kind='video_final'` 且 `storage_key` 位于 `v2/`；对活动工作流、未确定的平台发布、仍被旧 render execution 引用的资产 fail closed。事务内删除 playout links、对应 subtitles 和 asset；仅在没有其他 asset 共用 key 时释放 task/workflow/playout refs 并将对象 `retain_until` 设为当前时间。物理文件继续保留。
- 没有改数据库 schema、配置或第三方依赖。隔离 PostgreSQL 的 worker 回归脚本覆盖删除成功、对象引用和 subtitles/playout 清理、物理文件保留、错误资产类型和活动工作流冲突。构建与完整 `render_worker.py` 均通过；route 仍为 `inventory_only`，未标记行为差分验证。

### 本次迁移记录：任务读取时投稿状态协调

- 已完整对照 `rust/src/legacy_contracts.rs` 中 `V1Task`、任务视图、状态校验、标题回填、`list_tasks`、`get_task`、`read_visible_task`；完整读取 `rust/src/publish_legacy_reconcile.rs` 和 `rust/src/task_ownership.rs` 的 blockers 查询，并检查 `rust/tests/legacy_publish_reconcile_isolated.py`、相关 schema bootstrap 与迁移 SQL。
- C 在 `src/services/task_publish_reconcile.c` 实现只读触发的保守补偿：只处理本次分页或详情中的任务，只在独立发布回执已确认且所有权、活动任务、账本和锁围栏允许时把任务状态改为 `published`；`SKIP LOCKED`/`NOWAIT` 冲突安全跳过，不重放发布任务、operation 或 outbox 账本。`src/services/task_read.c` 在修复后按原分页顺序刷新原页，状态筛选只移除被修复后不再匹配的项，不补取下一页。
- 改动集中在 `src/services/task_publish_reconcile.c`、`include/videoroll/task_publish_reconcile.h`、`src/services/task_read.c`、`src/infra/db/postgres.c`、`include/videoroll/error.h` 和 CMake 源文件清单；仅复用现有 libpq/项目接口，没有新增第三方依赖，也没有改 schema 或配置格式。
- 已通过 `cmake --build backend/c/.deps/cmake-build --target videoroll-c -j2`。隔离 PostgreSQL 用例 `python3 backend/c/tests/task_publish_reconcile.py` 通过，覆盖列表/详情补偿、分页和状态筛选、回执与所有权围栏、并发冲突以及不重放发布/账本。该用例不是完整的 Rust↔C 请求响应差分验收，因此两条路由的 `contract_status` 仍为 `inventory_only`；真实平台投稿副作用也不在本用例范围内。

### 本次迁移记录：字幕 job 显式 after_render admission

- 改动前完整对照了 `rust/src/subtitle_jobs_create_v1.rs` 的请求解析、profile 推断、任务锁和创建/复用顺序；`rust/src/subtitle_resume_v1.rs`、`subtitle_retranslate_v1.rs`；`rust/src/task_manual.rs` 的 `SubtitleAction`、`subtitle_config`、`manual_subtitle`、`resume_subtitle`；`rust/src/scheduler.rs::restart_at_inner`；以及 `rust/src/social_publish.rs::{validate_after_render,mixed_enabled,explicit_input,explicit_render_inputs,explicit_after_render}`、`rust/src/sau_publish_native_v1.rs::normalize_meta`、`rust/src/publish_meta.rs::normalized`。同时检查了相关 C admission/数据库代码和既有 `backend/c/tests/subtitle_jobs.py`。
- C 的 `subtitle_request.c` 现在逐项校验显式目标、账号 UUID、平台 metadata/options、Bilibili metadata 与 SAU title/tag，并拒绝 review bypass、forced retry、fresh batch、P2 parts 和未请求平台配置；`subtitle_jobs.c` 要求 native-only outbox、mixed publish、native SAU 三个开关精确为 `true`，读取并校验当前 raw video 后把 key/SHA-256、发布 payload、`auto_publish` 和平台列表写入已有 workflow configuration。Python 活跃 subtitle job 检查仍先于 raw asset 和 C ownership 检查。手动 action 的 `resume: null` 也改为与 Rust bool 字段一致地拒绝。
- 业务逻辑使用现有 C JSON、libpq、存储和 ICU 接口，没有新增依赖、schema 或配置格式。`backend/c/src/services/publish_meta.c` 提供不写库的 metadata validator；`subtitle_resume.c` 暴露同一 asset SHA 校验供 admission 复用。执行器仍由 Rust subtitle/render worker 处理，所以 `/subtitle/jobs` 继续标为 `partial`，没有提前更新路由状态。
- `cmake --build backend/c/.deps/cmake-build --target videoroll-c -j2` 通过。隔离 PostgreSQL（测试基表加 `rust/migrations/*.sql`）下 `python3 backend/c/tests/subtitle_jobs.py` 通过，覆盖 API/subtitle-service 认证、普通及自动 profile、Python active-job 复用、resume digest、selective retranslation、manual action、显式 after_render 配置与 replay；并确认 admission 未写 `publish_batches` 或 `publish_jobs`。这不是 Rust↔C 完整差分，也没有启动 subtitle executor 或真实 Bilibili/SAU 外部发布，契约状态继续为 `inventory_only`。

## 迁移顺序

### 0. 收尾剩余 7 条部分实现路由

优先把已经开始的路径做完整，避免在不完整的任务/租约状态上继续叠加功能：

- `POST /tasks/{task_id}/actions/subtitle`、`subtitle_resume`、`subtitle_retranslate` 以及 `POST /subtitle/jobs`：补完剩余 admission 分支和服务角色行为；明确现有 Rust 字幕执行器仍负责哪些执行阶段。
- `POST /remote/auto/youtube`：入口鉴权、请求 ledger 和任务/workflow 创建已接通，媒体执行仍交给 `rust-v2`，保持 `partial` 直到 C 侧执行边界明确。
- `POST /tasks/{task_id}/actions/youtube_download` 和 `/actions/youtube_download_enqueue`：同步 action 已迁移 C 下载执行、租约进度和成功 workflow settle；enqueue 仍只接 admission 且由 Rust Worker 执行。两条路由维持 `partial`，直到缺失结果恢复、失败路径和完整 Rust↔C 行为差分验收完成。

任务列表和详情的读取时投稿状态协调、任务封面/本地视频上传、单任务 stop/resume 已迁移并登记为 `implemented`。上面剩余路由完成代码后仍需逐项差分测试，才能更新为 `contract_verified`。

### 1. 恢复任务创建、状态控制和动作 admission

先移植任务生命周期基础，再移植依赖它的下载、字幕、配音和投稿入口：

- 其余任务动作，包括 YouTube 下载的传输/执行闭环、dubbing、publish/publish-all、auto-publish、auto-dubbing、auto-subtitle-handoff 和 auto-YouTube 启动
- 任务创建、单任务和批量 stop/resume、近期失败任务恢复已实现；其余 workflow/source evidence 仍需按 route inventory 逐项迁移

每个动作需保留原任务所有权、状态转换、幂等键、workflow/inbox 账本、锁顺序、租约以及已有副作用的重试保护。不能只返回成功或只创建一条队列记录。

### 2. 补齐任务资产和媒体交付

资产删除、下载、播放流、加入 playout、封面上传、本地视频上传、任务创建、单任务和批量 stop/resume 已登记为 `implemented`。后续任务动作仍需保留生命周期写入与既有 action ledger 的事务顺序。

沿用已有文件键、数据库资产记录、Range/流式响应和任务归属规则；通过目录描述符和安全路径检查保护存储根，失败时按 Rust 原有事务和清理顺序回收临时文件。

### 3. 补齐 YouTube 下载及兼容代理

已有 9 条 `youtube_ingest` 路由已登记为实现，但 orchestrator 的手动下载、下载入队、自动启动和 `/youtube/{service_path:path}` 代理仍未完成。迁移下载状态、设置/cookie读取、yt-dlp/aria2c 调用、元数据/封面资产、进度回退和失败恢复时，先对照 Rust 完整调用链与现有 Python行为说明，不能以 ingest 路由已完成代替完整下载能力。

### 4. 补齐投稿链和平台服务

依次移植 orchestrator 发布动作和底层服务：

- `bilibili_publisher` 剩余 9 条：分区建议、分区列表、授权/设置、投稿、任务状态和发布设置。
- orchestrator 发布动作、批量发布和 `append_p2`，连同 Bilibili/YouTube 兼容代理。
- `social_publisher` 9 条账户、登录会话、检查和发布端点；保留 SAU/外部浏览器进程的原有执行边界。

外部投稿必须保留原平台请求、回执、账户凭据版本、幂等和未知结果围栏。遇到网络超时等不确定结果时，不可假定投稿失败后自动重发。

### 5. 迁移 Subtitle 服务 API

除现有少数字幕任务路径外，52 条服务路由仍未开始，覆盖 ASR/自动 profile、词典、知识库、Embedding、模型文件、翻译 Provider、任务队列、质量与翻译上下文。按依赖分批迁移设置/Provider、数据目录管理、知识检索和模型服务端点；Whisper/OpenVINO、FFmpeg 等推理或媒体执行边界按原服务约定调用，不把模型本身塞入 C API 进程。

同时补齐 `/subtitle/{service_path:path}` 兼容代理。每批需记录数据落在哪些既有 PostgreSQL 表、文件目录和外部运行时，不能私自用新格式替换历史配置或资产。

### 6. 补齐剩余基础与运维端点

处理 egress fetch、desktop grant、maintenance cleanup、system resources、WebSocket realtime，以及 Bilibili/Subtitle/YouTube 动态代理中尚未实现的路由。URL fetch、清理和授权端点需要分别保留原 SSRF、文件引用、身份和过期时间检查。

### 7. 迁移 HTTP 路由以外的后台能力

217 条 route inventory 只列 HTTP/WebSocket 接口，不含所有 worker、周期任务、命令行入口和内部执行逻辑。它们也属于后端迁移范围，不能因为 route audit 全绿就判定 Rust 后端已迁完。先从 `rust/src/main.rs`、两个独立二进制和部署角色脚本建立命令/进程对照，再迁移：

- durable workflow 调度与 stage executor：领取、租约续期、attempt budget、恢复、fence、事件账本和 Worker Gateway 协议。
- control-plane dispatcher/outbox：`outbox_dispatcher`、render receipt、publish batch event、SAU intent，以及每个发布/渲染子系统的 tick/reconcile 工作者。
- 业务后台执行：YouTube Home/source scan、字幕同步、P2 append、历史 P2 render、发布超时、SAU browser worker、subtitle/ASR/translation/dubbing/RAG/agent 工具链。
- 维护与存储：login-limit 清理、上传回收、workdir/终态资源清理、pending-delete、GC、storage integrity audit；保留原有 opt-in、分页、租约和引用保护。
- 独立运行角色：API、内部 service、worker、egress、SAU、ASR broker 和 `native-inference`。逐个落实 C 的启动命令、配置、健康/就绪语义、退出处理和部署文件；当前 C 路由覆盖率不代表这些进程已迁移。

Rust 的 `native-inference` crate 也在仓库内，当前使用 OpenVINO/ONNX Runtime、tokenizer 等绑定。应先确认实际生产调用和模型/硬件矩阵，再决定用可兼容的 C/C++ 上游推理库替换，或为它定义受控的外部运行时接口；不能把它未经审查地算作已迁移依赖。

### 8. 全量行为差分与完成门槛

按路由清单逐一比较 Rust handler 和 C handler 的请求字段、默认值、校验、响应字段与状态码、认证/授权、数据库事务和 SQL 顺序、文件读写、外部副作用、错误分支及恢复行为。使用隔离 PostgreSQL、独立存储根和可控的外部服务替身验证；真实平台/GPU验证单独标记，不能用模拟测试冒充。

完成标准同时包括：217 条 HTTP/WebSocket 路由逐项核验、所有 CLI/worker/周期任务/独立服务已盘点并迁移或有明确的外部运行时替代方案、配置与 PostgreSQL schema/数据格式兼容、关键恢复与并发路径已对照验证。仅在 C 行为完整后把 `c_migration_status` 从 `not_started`/`partial` 推进到 `implemented`；只有契约差分证据通过后才将 `contract_status` 推进到 `contract_verified`。没有证据的路径继续保留原状态，不根据编译通过、路由命中或覆盖率数字宣称兼容。

## 每个迁移单元的必读与验收记录

开始修改一个功能前，先完整读取该功能相关的 Rust 路由注册和 handler、所有直接调用的业务函数、数据库访问/迁移、配置与默认值、文件/外部进程边界、现有测试，以及调用该 API 的前端代码（若有）。记录实际读取的文件和函数，再对照目前 C 的路由注册、服务、基础设施接口和测试。只看函数名或单个 handler 不足以开始迁移。

每个功能完成时记录：原行为来源、C 文件改动、使用的库/外部运行时、请求/响应差分、隔离数据库及文件测试结果、未覆盖场景，以及路由状态变更理由。

### 非激活字典分隔文件解析 core（CSV/ECDICT/TSV/tab）

- 先对照 `rust/src/subtitle_dictionary_parse_v1.rs::parse_delimited/row_to_draft/split_items/compact/get/base/nonempty/parse` 的 csv 1.4.0 ByteRecord 弹性行、BOM、UTF-8 lossy、CRLF、双引号及头列识别/zip last duplicate；沿用前次 `subtitle_dictionary_import_v1` 上传/持久化边界，未接通 multipart、归档、SQL、route 或真实文件。C 逐行扫描原始字节，保留带引号的分隔符/换行、原生 ICU 空白/小写、24 项 compact、原始元数据与词条质量加分（C locale 十进制 f64 正值谓词）；仅输出 Draft，未进行持久化阶段二次 normalize/compact。
- 新增 4096 columns/record 上限，超限整次拒绝；维持已有 2MiB input、8MiB output/charged、16,384 drafts、8KiB defaults 上限。CSV/TSV 以受限内存逐行处理，不是 Rust 512MiB 流式上传替代；仍明确拒绝 TMX/TBX 和未知格式，不会静默跳过未支持格式。ICU 与 Rust Unicode 版本和 libc/serde 极端浮点解码仍属边界差异；无真实推理、DB、网络或路由激活。原文件直接提取 Rust oracle 使用锁定 csv 1.4.0、serde / serde_json，覆盖随机畸形引号/换行、BOM/非法 UTF8/NUL、重复头/短列、数值/JSON 数组/分隔符、旧 CEDICT/JSONL 回归与资源拒绝。830 组实际 source-extracted Rust/C Draft 字段差分全部通过（676 新分隔文件 + 154 旧格式），Debug -j1 完整构建、下载单测、217 route audit 及 diff-check 通过，覆盖不等于实际 HTTP/数据库导入验收。

### 非激活字典 XML 解析 core（TMX/TBX）

- 先读 `rust/src/subtitle_dictionary_parse_v1.rs::xml_lang/text_of/parse_xml/parse`、上次完整上传及持久化链路。Link 缺 libxml2-dev 但已有原生 Expat 2.9.0 开发包，使用 namespace-aware parser，不执行外部实体/文件访问；显式拒绝所有 DTD（包括外部子集及内部定义），禁止参数实体，外部实体回调返回失败，不支持 DTD/自定义实体。允许标准 XML 预定义/数字字符引用，原 Rust UTF8 输入、元素/语言本地名、嵌套 descendants、text_of 子文本聚合、语言优先级、每语言 compact 8/12、quality 0.8/0.82、tags 与原 Defaults 字段保持。
- 本地 bounded core 保持 2MiB input、8MiB charged/output、16,384 drafts，新增深度128、65,536 events、16MiB traversal work 限额；XML 格式错误整体拒绝，错误文本与 roxmltree 不同，不声称原 Rust 64MiB XML 文件或 512MiB multipart 流式上传等价。Expat 与 roxmltree 解析标准异常边界可能不同。无 multipart/归档、持久化、DB、路由、生产操作。使用实际原 Rust `roxmltree=0.20.0` 提取 oracle，1001 组 Draft 内容/错误分类差分（新增 171 XML，830 旧格式）全部通过，包括 namespace、lang 首属性、大小写、混合文本、CDATA、comment、PI、字符引用、嵌套、资源限制；恶意 DTD 独立 C-only 拒绝用例，不比较特定 XML 错误文本。全部十个格式现有受限 Draft 解析，未知仍拒绝；仍不可激活 HTTP import，必须完整审查流式、归档与事务处理。

### 非激活字典导入配置 contract

- 先对照 `rust/src/subtitle_dictionary_import_v1.rs::{safe_filename,slug,get,parse_bool,parse_i64,ImportConfig::from_fields,receive,persist,import_dictionary}`、原 schema/前端和 focused import integration。C `vr_dictionary_import_config_core` 原始字段/defaults、Linux Path stem/extension 与独立 Windows basename 安全清理、Unicode whitespace/name/slug ASCII 映射、随机 12 hex fallback、preset 优先级/max_entries/full_import、i64 溢出/priority clamp、bool/error 顺序；URL 仅元数据不请求。输出原 config 的 JSON 加 safe_filename，仅供后续内部导入调用。受限 string-valued JSON 表单容器 2MiB/128 fields/8KiB 各字段和 filename，显式拒绝 NUL（避免后续 libpq C-string 截断）、非 UTF8、非字符串；未接通 multipart/实际存储/SQL/API。
- 实际 Rust 原配置源码 oracle 保留函数体，序列化仅增加测试 wrapper，uuid=1.29.3 随机 slug 比 shape；284 组配置、文件名、preset、边界、非法值、duplicate last、随机组合差分完全一致（另 C-only 资源/NUL 拒绝），1001 组旧 parser、完整 Debug -j1、下载单测、217 route audit、diff check 通过。下一阶段需实际隔离 PG 事务差分与文件持久化边界再启用 HTTP。

### 字典导入事务 core（partial，HTTP 未激活）

- 重新对照 `rust/src/subtitle_dictionary_import_v1.rs::receive/persist/import_dictionary`, `subtitle_dictionary_parse_v1.rs::{normalize,compact}`, `rust/tests/dictionary_import_v1_focused_diff.py`、`bootstrap_legacy_for_integration.sql` 三张原表及唯一索引，`src/web/src/pages/DictionaryPage.tsx::importDictionary` FormData/返回计数。原 receive 先持久原始文件（非 zip 解包）再 config/SQL，后续失败仍保留 archive；C 内部 helper 仅接受已经由可信调用方持久归档的原 bytes/path，计算 SHA256/bytes，**不**访问/创建/删除路径，不把该参数作为公开请求字段。HTTP upload/归档权限和路径完整性尚未接通，路由清单仍未开始；事务 core 是 partial 实现，不准用于生产。
- 与 Rust 保持同一原表、写 gate、单事务 source slug upsert / batch running / replace delete / 每 Draft upsert 原唯一键 / source entry_count / batch succeeded stats / commit 后才返回 receipt；原 parsed-before-max、二次 compact/normalize/trim、usage/id/created_at 保留与 replace 重建、未提交失败全回滚，文件留存（含不确定 COMMIT）。C 在事务前完成有界解析，保持最终结果而非事务等待时间等价。受限输入/输出和 draft 上限沿用；新增事务 3s 单语句 timeout、30s monotonic deadline（语句检查，不能保证网络黑洞下 libpq 即时返回）；NUL PostgreSQL 文本显式拒绝而非截断。无 HTTP reactor 调度/取消，下一步必须经离线 multipart/安全 archive 与 off-loop 独立受限 lane 评审。
- 实际 Rust API multipart 与 C 测试专用事务入口使用同一独立 PG18 fixture 和原 migrations；C CLI 需独立 DB 随机 marker，仅处置测试预归档原始文件，未声称双 API 上传或 C HMAC 验证。测试真实数据库完整 source/entry/batch/state 和 archive checksum、gate、SQL trigger + deferred COMMIT rollback、跨 runtime 同 slug 并发等。22 组实际 Rust API/C 事务差分及混合并发/禁用 gate 通过；另有所有 10 格式的 1001 源码 parser 和 284 配置差分单独回归。

## C 代码和依赖放置

- 项目自有业务逻辑放在 `backend/c/src/services/`，公开模块接口放在 `backend/c/include/videoroll/`。
- libpq、OpenSSL、libcurl、JSON 解析、存储和网络适配继续放在 `src/infra/{db,crypto,json,net,storage}/`；HTTP 与 libwebsockets 只留在 `src/http/`。
- 当前构建声明系统依赖：PostgreSQL/libpq、libcurl、OpenSSL Crypto、libwebsockets、ICU4C、Expat（libexpat1-dev）和 pthreads；JSON 使用已固定版本及许可证的 `backend/c/third_party/yyjson/`。
- 其余上游代码不复制进 `src/`。yt-dlp、FFmpeg/ffprobe、SAU、YouDub、ffplayout 和 ASR/Embedding 模型按既有进程或服务协议接入；C 负责调用、数据校验、持久化和兼容边界。
- 复用既有 PostgreSQL schema 和配置名，不在服务启动时自动执行迁移。Rust 与 C 不得同时消费同一持久队列。

## 下一步

下一项可以补齐下载失败/不确定结果恢复与 C-owned enqueue execution boundary，再逐项完成下载 API 对 Rust 的请求、状态码、响应 DTO 和数据库副作用差分。每项仍需按既定要求完整阅读 Rust 调用链后再迁移和验证，route audit 计数不能替代行为差分验收。
