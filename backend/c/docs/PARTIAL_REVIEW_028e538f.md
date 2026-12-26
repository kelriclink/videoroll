# 迁移复核（基线 028e538f）

共 33 条原部分实现接口。实现按 HTTP 处理职责计，运行时依赖单列，未提升任何完整契约验收标记。未逐行人工复查全部代码。

GCC 对 520 个 C 文件分批执行语法和受限静态分析，含第三方、草稿和测试。限制分析深度会漏报。十条分析提示中，YouTube 空字段路径已增加保护。其余涉及 JSON、分区文本、技能列表、路由匹配和两个测试程序，未认定为已复现缺陷。

|方法|路由|本轮结论|证据或待验证项|
|---|---|---|---|
|POST|/bilibili/archive/type/recommend|部分实现|分区核心已对照 Rust，仍需接入模型调用和用量记录。|
|POST|/bilibili/publish|部分实现|补齐投稿执行、回执和中断恢复。|
|GET|/bilibili/{service_path:path}|部分实现|逐一验证通配路径下的具体操作、请求体和上游响应。|
|POST|/bilibili/{service_path:path}|部分实现|逐一验证通配路径下的具体操作、请求体和上游响应。|
|PUT|/bilibili/{service_path:path}|部分实现|逐一验证通配路径下的具体操作、请求体和上游响应。|
|POST|/remote/auto/youtube|部分实现|验证远程自动任务从认领到文件落盘和恢复。|
|POST|/settings/publish/social/accounts/{account_id}/check|已实现（条件启用）|C API → C SAU 复用同一任务 ID，需开启 VR_WITH_SAU_CHECK_PROXY。|
|DELETE|/subtitle/{service_path:path}|部分实现|逐一验证通配路径下的具体操作、请求体和上游响应。|
|GET|/subtitle/{service_path:path}|部分实现|逐一验证通配路径下的具体操作、请求体和上游响应。|
|POST|/subtitle/{service_path:path}|部分实现|逐一验证通配路径下的具体操作、请求体和上游响应。|
|PUT|/subtitle/{service_path:path}|部分实现|逐一验证通配路径下的具体操作、请求体和上游响应。|
|POST|/tasks/{task_id}/actions/publish|部分实现|补齐新建社交平台投稿的实际受理。|
|POST|/tasks/{task_id}/actions/publish_all|部分实现|补齐新建混合平台批次和回执汇总。|
|POST|/tasks/{task_id}/actions/publish_review|部分实现|验证审核完成到后续投稿的状态变化。|
|POST|/tasks/{task_id}/actions/youtube_download|部分实现|核对实际下载、源文件恢复和重试。|
|GET|/youtube/{service_path:path}|部分实现|逐一验证通配路径下的具体操作、请求体和上游响应。|
|POST|/accounts/{account_id}/check|已实现（条件启用）|C 行锁与去重入队，合成 CLI 验证 Rust 执行器消费。需显式配置独立检查器。|
|POST|/accounts/{platform}|部分实现|补齐受理并验证并发和失败回滚。|
|DELETE|/login-sessions/{session_id}|已实现（条件启用）|Rust/C 双端验证状态转换、并发与重放，需本地监听及取消开关。|
|POST|/subtitle/asr/cloudflare/test|部分实现|双入口离线模拟通过，真实提供商网络及非标准端点未验收。|
|POST|/subtitle/asr/external/test|部分实现|双入口离线模拟通过，真实提供商网络及非标准端点未验收。|
|POST|/subtitle/asr/groq/test|部分实现|双入口离线模拟通过，真实提供商网络及非标准端点未验收。|
|POST|/subtitle/dictionaries/import|部分实现|验证完整导入、重复记录和事务回滚。|
|POST|/subtitle/dictionaries/promote|部分实现|验证带向量的提升与写入。|
|DELETE|/subtitle/embedding/models/{name}|部分实现|补齐使用中模型保护和删除结果核对。|
|POST|/subtitle/embedding/test|部分实现|远程模拟向量和维度校验通过，本地 OpenVINO 尚未接通。|
|POST|/subtitle/knowledge/import|部分实现|补齐批量写入、去重与向量生成。|
|POST|/subtitle/knowledge/items|部分实现|补齐新增及更新后的向量一致性。|
|POST|/subtitle/knowledge/rebuild-embeddings|部分实现|补齐实际重建和失败恢复。|
|POST|/subtitle/models/download|部分实现|验证下载、解包、安装与中断恢复。|
|POST|/subtitle/models/proxy/test|部分实现|补齐实际代理请求及超时映射。|
|DELETE|/subtitle/models/{name}|部分实现|验证已加载模型保护与删除。|
|POST|/subtitle/translate/test|部分实现|补齐模型调用、用量入账和失败映射。|
