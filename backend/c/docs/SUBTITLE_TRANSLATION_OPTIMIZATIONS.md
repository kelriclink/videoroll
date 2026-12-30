# 字幕与翻译：隐藏优化迁移核对

基线 `126c0b67`。共 **45** 项：已迁移 **43**，本次补上 **1**，保留差异 **1**。扫描 30 个 `rust/src/subtitle*.rs`（知识库实际为 import/read/rebuild/write 四个，含额外 remote_models）及 7 个 media 模块；检查点另追至调用方 media/asr。按可独立验证的行为计数，不按常量、路由别名或重复调用计数。

位置简记：Rust 默认 `rust/src/subtitle_<名称>_v1.rs`，`m/` 表示 `rust/src/media/*.rs`；C 默认 `backend/c/src/services/*.c`，以基线行号或符号定位。状态指服务算法，不表示所有编译开关、凭据或私有写通道都已开放。最后一列是 Rust → C 的静态工作量、上限或跳过条件，`同` 指两端相同；只有第 7 项是本次修改前后实测，不把代码上限当作吞吐量。

| # | Rust 位置 | C 对应 | 状态 | 工作量 / 短路证据 |
|---:|---|---|---|---|
|1|jobs_create:378–394|subtitle_jobs:665–669|已迁移|优先复用活跃旧任务，命中时两端新增 job 均为 0；各取首行|
|2|resume:40–60,155–180|subtitle_resume:22–39,155–168|已迁移|按输入和指定产物筛选，最新 1 个候选→1；核验长度与 SHA，拒绝错配复用|
|3|resume:103–141|subtitle_resume:59–130|已迁移|非空且最多 10 万条→同，验证时间和快照摘要，避免重跑已有阶段|
|4|retranslate:24–60|subtitle_retranslate:19–21,113–133|已迁移|8 MiB、5000 条，排序去重后至多 500 条→同，重复索引不重复翻译|
|5|queue:129,236,435–456|subtitle_queue:585–654|已迁移|任务视图与独立作业视图分别 LIMIT，保留活租约优先，不把多作业重复投到任务视图|
|6|queue:457–488|subtitle_queue:655–675|已迁移|选中作业的时间事件批量汇总→同一 SQL 内分组统计，非每项一次往返|
|7|remaining:106–155,207–226|subtitle_agents:17–61 HYDRATE|本次补上|缺失 ID 集合→单次分组；原 C 8 次顺扫→3 次，摘要及完整步骤页 0 次（见下）|
|8|remaining:52–75|subtitle_agents:79–116|已迁移|先按 task 分组再分页，两端最多 50 组，offset 至多 10 万|
|9|management:139–143,334|subtitle_auto_profile:407|已迁移|同一 auto_profile 键的并发读改写→事务锁串行，每次仅一个写者|
|10|management:544–685|subtitle_context_memory:79–144,194|已迁移|折叠空白后按 Unicode 标量截断，摘要 500→500，角色 240→240|
|11|context_write:20–80, affected_indices|subtitle_context_delta:103–122,219–247；subtitle_reports:520–540|已迁移|排序合并变更键；无变化时两端读取 segments 资产 0 次，变化时只取最新 1 份|
|12|dictionary:151–156,264–274|subtitle_dictionary:114–130|已迁移|按优先级排序后 LIMIT；来源和条目均只返回请求页，不在客户端全量切片|
|13|dictionary:359–384|subtitle_dictionary:375–402|已迁移|按质量等条件先筛选，按匹配和优先级取前 K 后才计使用量，K≤50|
|14|dictionary:562–563|subtitle_dictionary:525|已迁移|提升条目只取质量和置信度较大值并截至 [0,1]，常数次比较→同|
|15|dictionary_parse:45–53|dictionary_import_core:88–103,514|已迁移|完整折叠小写键去重后才截至 240 标量；CSV 列表最多 24 项，不按短前缀误合并|
|16|dictionary_import:21–22,272 起|dictionary_import_core:1856–1952,2256|已迁移|512 MiB 上传边读边散列→同，C 分块写入并跳过不可能是边界的字节段；非小文件内存入口|
|17|dictionary_import:221–248,479–508|dictionary_import_core:944–959,1057–1097|已迁移|普通导入上限 100 万→同；超出只计 skipped，不再执行 upsert，full 模式不套默认限额|
|18|knowledge_read:66–73|subtitle_knowledge:59|已迁移|按更新时间在 SQL 端 LIMIT/OFFSET→同，不拉全表后切页|
|19|knowledge_import:14–15,281|subtitle_knowledge_import_rows:11；subtitle_knowledge_execution:157–188|已迁移|最多 2000 行，错误样本最多 50→同；空行跳过推理|
|20|knowledge_write:170–180|subtitle_knowledge_term:334–341|已迁移|语言、域、规范词键事务锁，查重 LIMIT 1 FOR UPDATE→同；并发写同词复用行|
|21|knowledge_rebuild:66–105|subtitle_knowledge_execution:218–226,268|已迁移|未验证优先，再按最早验证时间取 K→同；空文本 0 次推理，不宣称按哈希跳过未变项|
|22|embedding:55–69；models:34–60|subtitle_embedding_models:135,inventory,525|已迁移|过滤非候选目录后排序一次→同；C 增加深度与行数预算|
|23|embedding:182–201|subtitle_embedding_runtime:84–116|已迁移|无 pgvector 版本即短路→同，不继续做向量匹配统计|
|24|embedding_infer:44,74|subtitle_diagnostic_execution:178,201–211|已迁移|配置维度最高 4096，调用超时 5–600 秒→同（区别设置写入范围）|
|25|model_download:17–18,225–241|subtitle_model_store:236–237,565,725|已迁移|目标已存在且不强制时 0 次下载；10 万文件 / 512 GiB、单请求 600 秒→同|
|26|model_upload:16；model_zip:12–13,102|subtitle_model_upload_draft:7–10；subtitle_model_store:837–838|已迁移|压缩包 20 GiB、展开 40 GiB、10 万成员→同，限制展开工作量|
|27|model_proxy:45–70|subtitle_model_proxy_execution:33,131|已迁移|无效目标提前返回；探测超时 20 秒→20000 ms|
|28|remote_models:21,186–200|subtitle_remote_models:25,203–217|已迁移|2 MiB，前 500 条按名称去重排序后取 200→同；C 使用有界数组排序|
|29|providers:58；provider_write:76|subtitle_providers:346–353|已迁移|拒绝重复模型 ID，最多 200 个；Rust 集合→C 有界线性查重，最坏 19900 次比较，非同复杂度|
|30|provider_write:185–190；builtin_provider:61|subtitle_providers:472–474,616|已迁移|先配置锁再目录锁，内置翻译锁单键；同键只有一个写者，锁随事务结束释放|
|31|asr_settings:163–188,325|subtitle_asr_settings:157–208,519|已迁移|保留批检查点开关和 1/2/4/8 批宽；语音 padding 0–2000 ms→同，此处仅指配置|
|32|asr_test:153–192|subtitle_asr_success:124–160|已迁移|segments 有效不再拼 words，words 有效不再走 text→同，避免重复构造|
|33|translate_settings:52,152,313–342|subtitle_translate_settings:168–200,266,460–479|已迁移|全词小写去重后取 80 标量，语言 32，指令 2000→同，避免截断 UTF-8|
|34|translate_test:102,140|translate_test:132,165|已迁移|单次诊断输出上限 8192 tokens→同，不沿用过大的提供者上限|
|35|subtitles.rs:155–201|bili_subtitle_wire_adapter_draft:143–163|已迁移|上传副本 ≤180 UTF-16 单元不拆；超限优先标点并按权重分配时长，每段预留 100 ms→同，仅适配器层|
|36|subtitles.rs:321–332|subtitle_ass_layout:229–257|已迁移|按画幅预算字体、边距与双语尺寸→同，字号下限主 12 副 10，无须每字重算布局参数|
|37|m/translation_context:50–53,85–133；m/asr:3915–3924|subtitle_translation_plan:61–100；subtitle_translation_checkpoint:671–680|已迁移|一次排序取 P75/P90；只在末 40% 选切点，短场景装箱不超过批宽 50，并行≤8，旧串行检查点降到 1|
|38|m/translation_context:183–271,527|subtitle_worker_memory:13,113,156–174,244|已迁移|候选 400→同；超过 256 标量或长度比无望则跳过模糊计算，每行前 2、整批去重后前 6，稳定 ID upsert|
|39|m/translation_context:417–438；m/translation_style:3–42|translation_prompt:21,85–90,252；translation_fit:131–184|已迁移|复用静态风格规则；默认 32768 窗口，输出预留至多 8192，预算不足逐层裁剪上下文→同|
|40|m/asr:3931–3938,4073–4088|subtitle_translation_checkpoint:112–136,377–390,512–555；translation_checkpoint:180–209|已迁移|总览 v1、串行 v8、并行 v9；源、参数和上下文指纹匹配时相应批次模型请求 0 次→同，关闭恢复时 C 连文件读取也跳过|
|41|m/index_translate:46–53,103–131,369–398|subtitle_worker_index:70–94,125–135,322–331|已迁移|索引窗口前 30 后 90；Rust 每次拼原文→C 一次建偏移表；缺行单补、失败二分，3000/1000 字符降级|
|42|m/translation_quality:141,220–246|translation_quality:223；translation_glossary:285–293|已迁移|数字缺失最多 12 项，术语/角色取 64/32|
|43|m/youtube_subtitles:65–101,312|subtitle_caption_selection:141–155；subtitle_worker_captions:38–53|已迁移|选择语言时重合奖励最多 2 个，排序后相邻去重|
|44|m/readability:166–236|subtitle_readability:198–210,229–276|已迁移|排版建标量偏移和宽度前缀和，区间宽度 O(1)，超宽提前停止→同|
|45|m/translation_trace:59,89–130,173–182|native_subtitle_lease:241；worker_failure:1079–1083|保留差异|Rust 只收有效 SSE，1 秒或 4096 字节刷一次、总计 16000 标量；C 有租约失效清理，未找到对应流事件生产器，不能将 0 次写入视作提速。需联动模型流式传输、事件事务和租约隔离，超出本次服务范围。|

## 可复核的前后对照

`sh backend/c/tools/build-backend.sh <独立目录>`，再以 `python3 -B backend/c/tests/subtitle_agent_batch_isolated.py <独立目录>/videoroll-c` 运行。用当前测试脚本分别指向 `126c0b67` 和 `595b98b2` 两套程序；本地镜像 `pgvector/pgvector:pg18`，无容器网络、私有 Unix socket、只读服务角色。固定小表关闭索引和位图扫描，用连接退出后 `pg_stat_user_tables.seq_scan` 差值比较，非生产耗时推算。

五个 GET 的响应断言两版都通过。基线列表 4 个缺失、树 3 个、详情 1 个，因此旧版在最终扫描断言报 `AssertionError: 8`；修复版两次均为 `PASS PG18: 5 HTTP projections, 3 event scans`（下降 62.5%）。完整页和摘要均无事件读取；时间相同按 ID 排序，已有步骤不覆盖，非对象事件丢弃。SQL 往返仍是每个 GET 一次，减少的是库内重复扫描。默认构建没有注册 CTest，以上是直接执行的集成测试；其余表项为静态核对，未逐项实测。
