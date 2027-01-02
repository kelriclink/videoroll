# 字幕、翻译、配音与渲染

**先确认由哪个 Worker 领取任务。** 下文先列出 C 端的排查方法，第 1–5 节的具体选择和回退规则以 C 媒体管线为准。
使用 [C 媒体消费者](../deploy/workers/README.md) 时，同一队列只由 C 消费者负责（Rust 消费者已移除）。
该部署方案要求本地执行，不含 Index-Echo；配音默认只处理明确无需配音的作业。
真实 YouDub 还需独立运行环境和显式 `VIDEOROLL_V2_C_DUBBING_SKIP_ONLY=false`，不能只看进程存活。
隔离验证见 [C 后端测试指南](../backend/c/tests/README.md)。

排查成片问题时，先找同一任务、同一工作流的阶段结果和资产键，再检查对应文件。
工作目录里出现字幕、音频或视频，只说明某一步写出了文件，不能证明任务已完成。

| 要确认什么 | 先看哪里 |
| --- | --- |
| 输入是否正确 | `video_raw`、时长、音轨、源视频摘要 |
| 为什么没调用识别或翻译 | `subtitle` 的 `youtube_subtitle`、`subtitle_resume_plan`、`no_speech` |
| 错字来自哪里 | `segments_key` 指向的快照：对照 `source`、`translated`、`render_display` |
| 原声版 P1 是否可用 | `render` 成功结果关联的 `video_final`，不是任意同名文件 |
| 配音版 P2 是否可用 | `dubbing` 的结果、`video_dubbed`；Index-Echo 还要核对质量审核 |

工作流和租约见[架构说明](ARCHITECTURE.md)，功能入口见[功能说明](FEATURES.md)。
环境变量从[原生部署样例](../deploy/rust-native/videoroll.env.example)起步；样例值并非全部是代码默认值。
实际任务还会读取工作流配置、`subtitle.auto_profile`、`subtitle.asr` 和 `subtitle.translate`。
排查已有任务时，优先核对该次运行的选择和已固定的输入，不能只看当前设置页。

## C 字幕 Worker：排查顺序

1. **入口与运行时**：按 [C 部署预检](../deploy/c/README.md)确认 `videoroll-c-inference`、模型目录和设备映射，使用实际服务用户验证。不要把下文 Rust 的推理程序路径直接填给 C。区分平台字幕命中、实际 ASR、无语音与检查点复用。
2. **阶段与进度**：工作台读取 `subtitle_progress` 和 `translation_progress`。重新领取时进度可能回到 5%；翻译批次完成或断点通过验证后才更新计数。`completed/batches` 是批数，`translated/rows` 是句数，`reused` 是复用批数。进度不是调用费用或字幕质量证明。
3. **供应商暂不可用**：普通翻译路径遇到 `429` 时按端点和模型冷却；`502/503/504` 等按端点冷却，多个 Worker 共用。冷却按 `Retry-After` 限制在 60 秒至 24 小时，作业延期，不能据此判定全局暂停。Index 的瞬时错误有独立策略。先看下次可领取时间，不要反复手动重试。
4. **请求与译文质量**：普通翻译的重试预算优先取 `translate_max_retries`，再取 `default_max_retries`，均未设置时兼容供应商的总尝试次数。`0` 表示不额外重试；上下文过长等问题仍可能拆批，拆分不重置重试预算。对照用量记录中的 `transport_success`、`response_valid` 和 `translation_valid`，HTTP 成功不等于译文合格。
5. **恢复与验收**：按[单条恢复流程](../deploy/workers/README.md)核对作业 ID、源文件摘要、字幕快照和检查点指纹。不能仅凭目录里存在旧断点就判断已复用。最终检查字幕资产登记、语言、原译文对齐和后续渲染入队。

实现与回归：[翻译预算](../backend/c/src/services/subtitle_worker_translate.c)、[供应商冷却](../backend/c/src/services/subtitle_external_whisper.c)、[隔离回归](../backend/c/tests/subtitle_retry_isolated.py)。

## 1. 选择字幕来源

YouTube 任务可先通过 yt-dlp 选择字幕轨。`youtube_subtitle_mode` 决定找哪一类轨道：

| 模式 | 选择和后续处理 |
| --- | --- |
| `target`（默认） | 先找目标语言人工字幕，再找该语言自动字幕。命中后关闭再翻译和双语显示。 |
| `auto_source` | 从自动字幕中按原语言、音轨语言等信息选源轨；按任务设置翻译。 |
| `off` | 不取平台字幕。需要重新听写原音时用此模式，并确认没有复用旧字幕快照。 |

平台轨未命中时再检查 ASR 配置。若实际语言不符，先看 `youtube_subtitle.language`、`source` 和 `reason`；
`auto_source` 在缺少原语言标记时仍可能选到其他自动轨，不能仅凭模式认定语言正确。

`no_speech=true` 是字幕阶段的一种有效结果。`no_audio_stream` 表示没有音轨，
`no_credible_segments` 表示没有可信片段。此时不制造空译文；本地渲染可直接引用原片，
配音阶段读取到该结果会跳过 P2。推理进程退出、模型缺失或接口超时则应按失败排查。

## 2. ASR 推理与资源

`auto-local` 当前选择 `cuda-whisper`，同一代任务恢复时优先沿用已记录的 CUDA 模型。
它不会在显存不足时自动改用 OpenVINO。显式 `openvino` 走独立的原生推理路径；
旧引擎名 `faster-whisper` 不能作为显式任务选择。检查 `asr_assignment` 的引擎、模型和代次。

| 路径 | 必查配置与约束 |
| --- | --- |
| CUDA Whisper | `VIDEOROLL_V2_CUDA_ASR_PYTHON`、`VIDEOROLL_V2_CUDA_ASR_BRIDGE` 指向可用解释器和桥接脚本；必要时核对 `VIDEOROLL_V2_CUDA_LIBRARY_ROOT`。 |
| CUDA 模型 | `SUBTITLE_WHISPER_MODEL_DIR` 下应有 CTranslate2 模型目录，含 `model.bin` 和 `config.json`。当前设备索引只接受 `0`，精度为 `float16` 或 `int8_float16`。 |
| 原生推理 | 核对 `VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE`、`VIDEOROLL_V2_OPENVINO_RUNTIME`、`VIDEOROLL_V2_SILERO_RUNTIME` 及相应模型、设备访问权限。 |
| `external-whisper` | 配置 OpenAI 兼容基址，未带 `/audio/transcriptions` 时会补齐。核对模型名、已存凭据或 `SUBTITLE_EXTERNAL_WHISPER_API_KEY`。 |
| 其他云端 | `groq-whisper` 与 `cloudflare-workers-ai` 各用自己的设置；Cloudflare 需账号标识及 `@cf/` 模型。确认允许向外部服务发送音频。 |

本地 ASR 与语音活动检测（VAD）通过 Worker 启动的子进程 broker 通信，无需另开公网端口。
套接字位于 `VIDEOROLL_V2_STORAGE_ROOT` 下的 `.asr-broker-v1/ipc.sock`。存储根必须是绝对路径，
该私有目录须归运行用户所有，组和其他用户不能有访问权限。不要为排障开放目录权限或删除活跃套接字。

**先区分排队与计算。** `ASR GPU admission wait expired` 指等待 GPU 准入超时，
不代表音频已经送入模型。先查并发运行的配音、常驻模型、显存峰值，再调整下列参数：

- `VIDEOROLL_V2_LOCAL_INFERENCE_POOL_SIZE` 控制进程池；`VIDEOROLL_V2_LOCAL_INFERENCE_GPU_SLOTS`
  是设备锁槽位（默认 1，范围 1–8）。增大进程池并不等于获得更多 GPU 容量。
- 共用设备的实例需核对 `VIDEOROLL_V2_LOCAL_INFERENCE_GPU_LOCK` 指向同一锁位置。
  外部 Whisper 的并发单独配置，`SUBTITLE_EXTERNAL_WHISPER_MAX_CONCURRENCY` 默认 1，范围 1–8。
- CUDA ASR 与 YouDub 重叠执行须同时设置 `VIDEOROLL_V2_CUDA_ASR_OVERLAP=1` 和
  `VIDEOROLL_V2_YOUDUB_PIPELINE_PARALLEL=1`，且后端不是 Index-Echo。
  `VIDEOROLL_V2_CUDA_ASR_ADAPTIVE=1` 以重叠模式生效为前提。开关不保证两项推理能同时获准。
- 首次验证先用单任务，记录峰值后再逐项增加并发。显存不足时先减小 `cuda_batch_size`、
  关闭重叠并检查模型驻留；不要同时放宽渲染、ASR 和配音的资源限制。

## 3. 翻译、质量与断点

翻译按场景和批次处理。选择 `openai` 时核对提供方 ID 与模型 ID，确认兼容服务支持所需输出格式。
`index_translate` 使用专用适配器和 `Index-Translate-35B-A3B`，按编号核对译文，
对缺行进行有限修复、拆分与重试。未知提供方会报错，不会静默切换到另一个模型。

- 常用设置：目标语言、双语、批大小、摘要和术语表。任务的 `translate_batch_size` 优先，范围 1–50。
  Index 适配器的 `index_batch_size` 缺省为 12，`index_context_chars` 限制在 1000–6000 字符。
- 上下文超限或频繁缺行时，先缩小批次并精简术语、额外指令与参考资料。查看 `translation_scenes`
  和 `translation_quality_issues`；若只是个别错译，优先按原始分段索引选择性重译，避免重跑识别。
- `source` 是源片段，`translated` 保留主译文和原时间轴；双语时原文在副行。
  `render_display` 经可读性优化后可能拆行，SRT 与 ASS 用于展示，行号不能直接当作原片段索引。
- ASR 分窗、翻译分批保存工作检查点。恢复要匹配输入与配置指纹；源视频、模型、上下文或检索证据
  变化都可能导致重算。`default_resume_checkpoints` 控制翻译检查点复用，不保证复用任意旧结果。
  租约过期或任务代次已变时，旧 Worker 不应再写入检查点。

## 4. RAG 与技能

检索增强翻译（RAG）把相关术语和资料作为参考，不替代翻译模型。验证时选择一段包含已知专名的字幕：

1. 检查目标语言、词条审批状态、任务范围和知识集合。原有知识库先匹配已批准术语，再尝试向量检索；
   原生知识库可用词法匹配和可选嵌入。命中按 ID 去重，并受条数和上下文长度限制。
2. 启用向量检索时核对模型、维度与数据库扩展要求。使用本地嵌入时检查 `SUBTITLE_RAG_EMBEDDING_MODEL_DIR`。
   更换嵌入模型后应重建对应索引，不要混用旧向量。`research_blocking=false` 时，部分向量或嵌入错误
   可保留精确或词法命中；这不表示所有数据库故障都能忽略。
3. 查看字幕快照中的 `rag_evidence_ids`、`rag_digest`，再对照实际译文。证据被检索到不代表模型采纳。
   自动发现术语、联网检索、维基检索和自动学习分别受配置控制；限制工具调用与外部请求预算。

技能目录每个子目录放一个 `skill.json` 或 `SKILL.md`，前者优先，单文件上限 512 KiB。
`VIDEOROLL_AGENT_BUILTIN_SKILLS_DIR` 和 `VIDEOROLL_AGENT_SKILLS_DIR` 可分别指定内置、用户目录；
用户目录缺省为相对路径 `data/agent_skills`，服务运行时宜明确设置绝对路径。
列表按名称忽略大小写去重，内置优先。查不到时核对 `rag_agent_builtin_skills_enabled`、
`rag_agent_user_skills_enabled`、文件格式和读取权限。列表展示的是元数据，不表示研究已启用，
也不能凭 `allowed_tools` 或 `runnable` 断言某工具实际执行过。技能不是可执行脚本插件。

## 5. 原声版 P1 与配音版 P2

### P1 渲染

本地渲染同时开启 `burn_in` 和 `soft_sub` 时硬字幕优先。硬字幕优先使用 ASS，输出 MP4；
仅软字幕时把 SRT 封装到 MKV；两者都不适用时可让 `video_final` 引用源视频，未必有新文件。
若字幕画面异常，先对照 `render_display`，再核对字体覆盖、字号、视频尺寸和实际字幕轨。

`VIDEOROLL_V2_FFMPEG`、`VIDEOROLL_V2_FFPROBE` 应指向 Worker 可执行的版本。
检查所需滤镜、编码器和驱动；使用 Intel VAAPI 时还要检查 `INTEL_GPU_RENDER_DEVICE` 和设备权限。
`VIDEOROLL_V2_RENDER_SLOTS` 为节点准入上限，范围 1–6，代码未配置时取 1，部署样例为 5。
节点上限和每张卡的可用槽位分开计算；硬件编码也可能使用 CPU 合成字幕。
对照 `hardware_admission_wait_seconds`、`transcode_seconds` 与 `device_fallbacks` 判断瓶颈。
启用 `VIDEOROLL_V2_REMOTE_RENDER` 前，另核对远程 Worker 能力、输入传输和成片回传路径。

### YouDub

配置 `VIDEOROLL_V2_YOUDUB_PYTHON`、`VIDEOROLL_V2_YOUDUB_BRIDGE` 和独立可写的
`VIDEOROLL_V2_YOUDUB_RUNTIME`。TTS 可选 `voxcpm2` 或 `moss-tts`；后者还需核对
`MOSS_TTS_MODEL_DIR` 和 `MOSS_TTS_CODEC_DIR`。恢复时沿用已固定的提供方和输入。

1. 检查 `video_raw` 与本次 `subtitle_srt`。有规范译文快照时，用 `translated` 的主行配音，
   不把双语副行或展示拆行读两遍。输入变更后应基于新字幕重新发起配音，不要手改旧任务快照。
2. 新任务固定本地合成配置，YouDub 输出混音、人声和对齐字幕。此时音频完成不等于 P2 完成。
3. 本地合成读取已完成的 P1，复制其视频流并替换音轨，软字幕模式另封装对齐字幕。
   P1 的硬字幕已在画面中，不能靠替换音轨改变。即使 P1 远程渲染，本地仍须能读取其成片。
4. 旧任务可能走远程音频交接或直接返回视频的兼容路径。不要仅根据 `VIDEOROLL_V2_YOUDUB_AUDIO_ONLY`
   判断某个任务走哪条路径。最终核对 `video_dubbed`，不要把原片或混音文件当作 P2 发布。

### Index-Echo

`VIDEOROLL_V2_DUBBING_BACKEND=index-echo` 选择另一套配音后端。为 `VIDEOROLL_V2_INDEX_ECHO_`
前缀下的 `PYTHON`、`SCRIPT`、`UPSTREAM`、`RUNTIME` 指定绝对路径，运行目录不得与 YouDub 共用。
`VIDEOROLL_V2_INDEX_ECHO_URL` 只接受 `127.0.0.1` 上的 HTTP 源，默认端口 8094。
`parallel_echo` 可仅用视频启动；成片仍需核对分段完整性和参考字幕质量审核。
缺少参考字幕时可能标记 `needs_review`，不能仅凭推理成功认定可发布。

## 6. 故障定位与验收

| 现象 | 下一步 |
| --- | --- |
| 有说话声却无字幕 | 确认源文件音轨、语言、VAD 阈值与无语音原因；截取含静音和对白的小样对比，不要直接关闭全部过滤。 |
| 翻译成功但没有双语 | 先排除目标语言平台轨和已恢复的成品字幕，再检查主副行及渲染配置。 |
| `youdub_sqlite_busy` | 这是运行库忙，不代表任务不存在。保留现场，检查并发访问和磁盘延迟；不要删除数据库或重复创建。 |
| `cuda_gpu_not_ready` 或 `waiting_gpu` | 区分设备不可用和正常排队，检查显存、驱动、运行时与占用进程，勿直接移除锁。 |
| 配音停在合成阶段 | 核对 P1 完成回执、共享路径、混音时长、对齐 SRT 和磁盘空间，不要先重做 TTS。 |
| 远程编码已结束但不见成片 | 区分编码、上传、登记与完成确认；核对执行 ID、租约、输出字节数及摘要，保留原输出供核验。 |

验收可用带对白和纯音乐的两段本地样片。对照首尾时间轴、术语、软硬字幕及 P1/P2 音轨，
用 `ffprobe -v error -show_streams -show_format -of json <成片路径>` 检查流和时长。
记录任务 ID、工作流 ID、阶段、错误类别和脱敏日志；不要附带 Cookie、密钥或完整授权 URL。
