# VideoRoll 完整功能手册

基线：2026-12-02 / main `ccfd926`。本文按业务域描述当前主线实现，并标出依赖条件和风险边界。它不是 217 条旧 API 的逐条验收证明；该层面的历史矩阵见 [CONTRACT_MATRIX](../rust/docs/CONTRACT_MATRIX.md)。默认值不是实际部署配置。

## 1. 工作台与任务管理

- Dashboard：任务状态、阶段、近期结果、运维数据和资源监测。
- 任务列表、视频列表、新建任务、详情页：查看原片、元数据、字幕、渲染产物、配音任务、稿件回执；允许按阶段手动执行、停止、恢复、重译、重新渲染、投稿等受控操作。
- 批量操作：失败恢复、停止、任务接管；根据任务与作业状态处理，不无条件重建所有产物。
- Workflow Center / 处理队列：全局处理状态、分阶段等待与执行、下载并发、配音运行状态及暂停恢复。技术详情保留底层作业和错误。
- WebSocket 增量更新；刷新后以 PostgreSQL 状态为准。

代码：`src/web/src/pages/{DashboardPage,TasksPage,TaskDetailPage,VideosPage,WorkflowCenterPage,RenderQueuePage}.tsx`；`rust/src/{api,task_manual,task_ownership,scheduler,realtime}.rs`。

## 2. 视频接入和自动模式

| 功能 | 行为 |
|---|---|
| 手动接入 | YouTube URL 或本地上传；生成任务和媒体记录 |
| 订阅来源 | 频道、播放列表等来源 CRUD，定时扫描、单源或手动扫描、增量去重 |
| 首页扫描 | YouTube 首页推荐发现、设置与运行状态 |
| 自动模式 | 接入后按保存的配置完成下载、字幕、渲染、审核、可选配音及投稿 |
| 下载 | 独立 yt-dlp；代理/Cookie 设置、并发、元数据、封面、下载状态；可选 aria2c 路径依配置与运行时能力 |
| Remote API | Token 管理、外部接入及授权的任务操作 |

手动扫描不被定时扫描开关禁用。下载器识别不可访问/会员专享等错误，避免无效回退。元数据 sidecar 损坏时尝试安全恢复，不把未取得内容当作已下载。自动模式必须明确配置有效平台授权及投稿开关。

代码：`ingest.rs`、`download_runtime.rs`、`youtube_meta.rs`、`sources.rs`、`youtube_*_v1.rs`、`remote_auto_youtube_v1.rs`、`remote_api_settings_v1.rs`。详见 [Remote API](REMOTE_API.md)。

## 3. ASR、字幕和模型管理

- 本地 Whisper：Rust 原生 OpenVINO 推理适配器、Silero VAD、设备与模型管理；需要匹配的 OpenVINO 运行库及模型文件。
- 外部 ASR：Whisper-compatible 及代码支持的云端提供方（包括 Groq/Cloudflare）；实际可用性依赖模型、网络及账号配置。
- 音频提取、窗口/分段识别、重叠处理、时间戳与字幕置信度、无语音情形处理；通过检查点尽量避免重跑已完成段。
- 字幕结果、质量诊断、翻译上下文查看/编辑、手动重译、继续任务。
- SRT / ASS 选择、主辅字幕样式与字号，渲染阶段动态 ASS；软字幕 MKV 或硬字幕输出。
- 模型提供方增删改、远程模型目录/模型测试、本地模型下载/上传/解包与设备设置。密钥应遮蔽。
- 旧 faster-whisper/CTranslate2、SentenceTransformer 本地 Python 推理路线已退役，不能把旧设置列表当作现行推荐路径。

代码：`local_inference.rs`、`rust/native-inference/`、`media/asr*.rs`、`subtitles.rs`、`subtitle_asr*_v1.rs`、`subtitle_models_v1.rs`、`subtitle_model_*_v1.rs`。

## 4. AI 翻译、研究与知识库

翻译流程：转写字幕 → 场景/视频摘要与术语研究 → 结构化翻译计划 → 按编号批量翻译 → 术语/数字/缺行等校验 → 定向重试修复 → 中文字幕。

| 子系统 | 功能 |
|---|---|
| 模型管理 | 自定义模型提供方及模型选择、OpenAI 兼容请求、专用 Index-Translate 适配；推理参数、预算、超时与重试 |
| 并行翻译 | 场景/字幕批次并行、可配批量大小与并行度、摘要模型、短场景合并、自动缩批与恢复、共享记忆与检查点 |
| Translation Plan | 强制、优先和上下文术语约束；术语适用范围、别名及证据 |
| Translation Memory | 同任务上下文复用、人物/术语/歧义和滚动摘要、动态预算；跨任务使用须遵守可信/审核边界 |
| 词典 | 增删改查、质量与提升、CSV/TSV/常用词典格式导入 |
| 知识库 | 文档及术语知识项写入、检索、删除、批量导入、向量重建与模型诊断 |
| RAG / Embedding | PostgreSQL + pgvector、模型和维度过滤、向量相似检索、本地 OpenVINO 或远程 Embedding；索引条件不足时精确检索 |
| Agent | 工具化研究、Wikipedia/搜索/网页抓取、Skills、工具白名单、预算、并发、trace、超时与取消 |
| 质量/成本 | 译文校验、失败 block 定向修复、模型调用日志、Token 与错误/费用统计（无提供方数据时不虚构） |

翻译设置源码默认批量 50、并行度 4，支持摘要、自动缩批/恢复、短场景合并、共享记忆与断点配置（`rust/src/translate_defaults_v1.json`）。实际运行由保存的模型和任务设置决定。没有模型支持时，不能承诺超长上下文可用。

代码：`media/{asr,translation_context,translation_quality,translation_trace,index_translate}.rs`、`providers.rs`、`rag*.rs`、`agent*.rs`、`subtitle_dictionary*_v1.rs`、`subtitle_knowledge*_v1.rs`、`subtitle_embedding*_v1.rs`、`ai_usage.rs`。

## 5. 中文配音（P2）

当前推荐方案是 YouDub + VoxCPM2 + Demucs。Rust 管理任务、准入、租约、阶段、进度和交接，模型及音频处理仍由第三方运行时执行。

1. 获取原始媒体与 VideoRoll 已有中文译稿。
2. Demucs 分离原声与伴奏，使用原始语音/上下文作为配音条件。
3. VoxCPM2 生成语音片段；动态批量通道释放、片段重试及分块持久化。
4. 对齐到字幕时间轴；缓存拉伸片段、并行计算、流式拼接、混音及生成音频。
5. 将音频和产物交接 Rust 本地/远程统一渲染流程生成 P2，不重复由 YouDub 编码成品视频。
6. P2 可在 P1 渲染/投稿期间推进；最终合并发布或安全追加到原稿件。

配音管理支持开关、运行状态、任务列表、日志/进度、重试及服务控制。GPU 分离与语音合成、CPU 对齐混音采用可选三阶段并行模式，长短视频保留准入策略；不是强制抢占。详见 [阶段调度](youdub-phase-scheduling.md) 和 [优化记录](OPTIMIZATIONS.md#配音吞吐与音频对齐)。

Index-Echo 9B 是历史试验路线，非当前推荐默认；仓库保留相关实现不代表同时启用。配音质量依赖模型、字幕、源音频、片段时间及混音，需听检。

代码：`media/dubbing.rs`、`media/dubbing_handoff.rs`、`youdub_control_v1.rs`、`historical_p2_*.rs`、`scripts/native/{youdub_bridge,voxcpm_batch}.py`、`vendor/youdub_webui/`。

## 6. 渲染与远程 Worker

- FFmpeg 统一编码与封装：H.264、HEVC、AV1；根据实际渲染配置选择编码器、码率/质量、字幕模式。
- 通过 Intel VAAPI 执行硬件渲染，检测支持情况并使用安全回退；ASS 事件/叠加优化、竖屏字幕相对横向分辨率适配、长字幕及主辅字幕处理。
- 软字幕输出采用 MKV 等适当容器；兼容的音频路径直接复制，必要时转码；P2 使用混音后的音频。
- 渲染管理页：本地与远程 Worker、设备、注册邀请、独立凭证、队列、作业、取消/重排、日志、实时进度/速度等已实现指标。
- 远程 Worker：注册、作业领取、心跳、租约、Range 下载、受控产物上传、完成及断点恢复。真实节点需验证协议、网络和 GPU。
- 输出资产带源任务与作业关联；失效租约不能提交新结果。

代码：`media/{ffmpeg,render_optimization}.rs`、`remote_render/`、`render_*_v1.rs`、`render_events.rs`、`native/windows-render-worker/`。

## 7. 审核与 Bilibili 投稿

- Cookie/账号管理及登录授权；持久化配置与账号校验，按授权条件执行。
- 发布草稿：标题、简介、标签、封面、版权类型、分区、话题/活动、默认模板与自动配置；简介可添加项目地址。
- 自动内容摘要/标签、规则与 AI 审核；支持长字幕审核而非只处理前段；审核未通过不得绕过。
- 活动发现：按账号缓存共享目录、分页扫描、预解析真实 mission_id 与规则、AI 筛选后再次核验话题/活动、版权与转载许可；没有合法匹配时使用普通话题保守回退，不伪造 mission_id。
- B 站 UPOS 分块上传、批次协调、持久回执、幂等保护；不确定的真实发布结果保持对账/人工处理，不重复发布。
- P1 中文字幕与 P2 中文配音可以合并，也可 P1 成功后追加 P2；共同前缀可配置（例如【熟肉/中配】）。编辑原稿件时保留稿件信息及 P1，不重新创建重复稿件。
- 保留硬字幕并独立同步 B 站原生简体中文字幕；设置可开关，按 cid 记录；同步失败不撤销成功稿件。

代码：`bilibili*.rs`、`bili_{activity,collection,p2,subtitles}.rs`、`publish*.rs`、`historical_p2_append.rs`。第三方接口和账号资格随平台变化，真实回执为最终事实。

## 8. 社交发布、播控与网关

- SAU：Rust 管理账号、浏览器登录会话、检查、投稿、调度和持久回执；使用 social-auto-upload / Playwright 进行浏览器操作（抖音、小红书、快手等对应可用适配器）。账号需独立真实验收。
- 浏览器网关：受限授权与 noVNC 转发；不直接公开内部服务。
- ffplayout：成品媒体导入、媒体库和播控页面，节目单行为由实际部署的 ffplayout 与代理接口决定；保护仍在使用的媒体。
- Egress：统一外网出口/代理与 URL 安全控制。
- 管理员、会话认证、可信反代、内部 Token、Remote API Token、桌面授权和 Worker 独立凭证；不在公共响应泄露密钥。

代码：`sau_*_v1.rs`、`social_*.rs`、`playout.rs`、`browser_gateway_v1.rs`、`egress_gateway_v1.rs`、`auth.rs`、`desktop_grants_v1.rs`。

## 9. 持久调度、故障恢复和资源清理

- PostgreSQL 工作流/阶段作业队列；领取、租约、心跳、generation 与 fence，事务提交状态及事件；Outbox 消费与幂等回执由 Rust 管理。
- 保留旧业务表与 API 语义，历史 Task、SubtitleJob、DubbingJob、PublishBatch 和资产通过迁移/接管兼容；执行账本中的 `vr2_*` 表仍存在，并非全部删掉。
- 全局暂停：页面按钮写入数据库执行门控；阻止新领取，与已运行任务的安全边界协调，不等于强杀所有外部进程。
- 自动暂停：300 秒内同阶段、归一化后相同错误的三个不同任务触发；同一任务重复重试不累计，错误指纹为哈希，最多保留 256 条未触发样本；持久暂停后只能手动恢复，不自动解除。保留未知投稿的保护逻辑。
- 基础设施不可用检测、延后重试、GPU 就绪检查、任务与阶段断点恢复；根据可逆性区分媒体重试和不可逆平台操作。
- 存储：原片/中间文件/字幕/渲染/配音产物及引用管理；终态延迟清理、历史目录兼容、租约与路径验证；保留未完成/未知发布、在播媒体和可恢复资产。
- 运维：队列健康、作业阶段日志、等待/执行状态与耗时、AI 使用量、系统/GPU 资源、告警与只读完整性巡检。

代码：`scheduler.rs`、`executor.rs`、`outbox_dispatcher.rs`、`storage.rs`、`assets.rs`、`storage_integrity.rs`、`maintenance_*_v1.rs`、`telemetry.rs`、`operations_v1.rs`、`alerts.rs`。

## 10. 设置与运行条件

| 设置页面 | 主要内容 |
|---|---|
| 自动模式 | 自动处理、字幕/渲染、配音、投稿策略及输出选择 |
| YouTube | 来源/首页扫描、代理、Cookie、下载并发及兼容选项 |
| ASR | 本地/远端引擎、模型、设备与测试 |
| 翻译 / 知识库 / 字典 | 模型、摘要、并行、RAG、Agent、Embedding、术语与知识管理 |
| YouDub | 配音任务及服务、模型/执行参数和进度 |
| 投稿 / 审核 | 账号、模板、P1/P2、独立字幕、活动及审核规则 |
| 存储 | 保留策略及资源管理 |
| API / Worker | Token、连接地址、注册及执行控制 |
| 处理队列 / 运维 | 暂停恢复、并发、队列状态及诊断 |

功能存在不等于在任意机器上可用。实际运行前按 [Rust 部署说明](../deploy/rust-native/README.md) 核对 PostgreSQL、模型、GPU、第三方依赖、Cookie、授权、存储和 HTTPS。未提供实际生产配置、物理 GPU benchmark 或平台账号验收结果时，不宣称这些测试已通过。
