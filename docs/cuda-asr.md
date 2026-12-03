# CUDA Whisper ASR V2

VideoRoll 的本地 ASR 默认使用 Faster-Whisper + CTranslate2 CUDA。Rust 是业务控制面：任务调度、显存准入、120 秒窗口、5 秒重叠、检查点、跨窗口时间轴、字幕拼接和质量审核。Python 子进程只负责一个常驻模型实例内的 CUDA 推理。

## 推理能力

- `BatchedInferencePipeline`：窗口内批量解码，默认 Batch 4；根据空闲显存自适应使用 1/2/4/8，CUDA OOM 时逐级降批重试。
- Faster-Whisper Silero VAD：CUDA 路径独立使用自己的 VAD 阈值、最短语音、最短静音和 speech padding，不读取 OpenVINO VAD 设置。
- `clip_timestamps`：把 VAD 语音片段交给批量管线，并保留每段原始窗口偏移；Rust 再叠加视频窗口偏移。
- `chunk_length=30`：显式固定特征块长度；VAD 输出片段限制在 29 秒以内，避免 Faster-Whisper 对超过 30 秒片段的截断。
- 词级时间戳始终开启，且显式设置 `without_timestamps=False`。
- Hotwords、Initial Prompt、语言检测阈值与检测片段数均由 ASR 设置控制。
- 低置信度片段按 log-probability、no-speech probability 和 compression ratio 联合筛选，只对合并后的异常区间做一次较高 Beam 二次识别。
- 静音幻觉保护默认 2 秒。Faster-Whisper 1.2.1 批量管线不执行该算法；异常区间改用同一 CUDA 常驻模型的 `WhisperModel.transcribe` 原生顺序解码，启用温度回退 0/0.2/0.4/0.6、词级对齐和 `hallucination_silence_threshold`。原生长音频解码不会因单个区间超过 30 秒而直接截断；只有质量分数提高且覆盖全部原异常片段才接受替换，保留正常相邻字幕。

## 运行时与监控

运行环境固定为 Python 3.12、`faster-whisper==1.2.1`、`ctranslate2==4.6.0`，使用独立 venv，不污染 YouDub 环境。默认模型 `large-v3`、FP16、Beam 1；`large-v3-turbo` 和 `int8_float16` 可选，但必须通过同一音频、同一语言与同一质量基准做对照后才能作为生产默认。

CTranslate2 设置 `max_queued_batches=2`、`num_workers=1`，并监控 active/queued batches、workers、实际 Batch、OOM 回退、RTF、VAD 片段数、词时间戳覆盖率和语言置信度。模型在子进程中常驻，默认空闲 300 秒后回收。

V100 32GB 的协作准入采用 30 GiB 预算包络：ASR 6 GiB、Demucs 8 GiB、VoxCPM2 12 GiB、系统预留 4 GiB。并行模式仍需满足共享 GPU 锁、独立 ASR lane 和实时空闲显存检查；静态预算不是 CUDA allocator 硬配额。冷模型加载要求至少 10 GiB 空闲显存。非白名单模型/精度/Beam/窗口继续走独占准入。

## CUDA 原生能力审计（本地 faster-whisper 1.2.1 / CTranslate2 4.6.0）

- 本机 V100 实测 `get_supported_compute_types("cuda", 0)` 返回 float16、int8_float16、int8、int8_float32、float32；无 BF16。保持 FP16 默认，量化精度须通过同源音频质量与联合负载验收。
- `WhisperModel.transcribe` 支持原生多温度回退、静音幻觉处理、长区间顺序解码；批量模式固定关闭跨片段上下文且只使用首个温度，因此不能简单传参模拟这些能力。
- `multilingual=True` 支持逐片段语言检测，可作为混合语言视频的可选模式；不应强制改变显式指定的语言。已接入设置，默认关闭，仅自动语言模式生效。
- `repetition_penalty`、`no_repeat_ngram_size`、`patience` 可用于异常解码的对照实验；重复惩罚（1–1.5）和 N-gram（0–10）已接入设置，默认 1/0 不改变原行为；patience 暂时维持上游默认。真实口语可能本身重复。
- CTranslate2 的 `encode`、`generate`、`align` 和 `detect_language` 支持复用同一编码特征。当前上游管线内部已利用部分复用，但首次批量识别与第二次顺序识别仍重复编码；新增实验性 Encoder 复用重试：在同一批次中复用已编码的 GPU StorageView 进行更高 Beam 解码，只接受改善低置信度输出的候选；仍保留后续顺序回退。CT2 不暴露 StorageView 批次切片接口，所以当前重复解码整个批次而不是仅部分样本。默认关闭；新候选版本支持共享 GPU 准入，限制 Batch≤4、Beam≤3，额外重试前检查 8 GiB 空闲显存。
- `generate(asynchronous=True)`、`inter_threads` 支持并行解码与多 worker；单张 V100 的两个独立音频特征输入已验证双 worker 异步解码，尚未接入生产 broker 的跨视频请求聚合；须测量联合负载后再启用。批量管线实例有可变时间戳状态，不应直接跨线程共享。
- `unload_model` / `load_model` 已接入可选空闲卸载秒数（0 关闭；15–300 秒）。Rust 在模型空闲且 GPU 锁可用时请求 CT2 把权重移到 CPU，下次推理通过显存准入后重新加载。最终空闲回收仍由 Rust 管理。默认关闭，避免未经联合负载验证的频繁内存迁移。FlashAttention 2、张量并行不纳入当前单张 Volta GPU 的实施范围。
- 当前仍使用上游 Silero VAD（不是把所有 VAD 运算宣称为 CUDA），CUDA 专属设置控制语音区间提取。Rust 负责全视频检查点，不依赖 OpenVINO ASR。

## 检查点边界与已知限制

Rust 保留 120 秒窗口级检查点，窗口成功后原子写入字幕、词时间戳和 VAD span。新增批次日志（默认开启）：在实际 CT2 batch forward 完成后，把输出与 last_speech_timestamp 原子写入 Rust 工作区的 WAV 同名 sidecar，按 PCM 哈希、模型文件标识、运行配置、clip 元数据、批次形状及对齐状态校验。恢复时跳过匹配的已完成 GPU batch；改变 Batch 边界时可能重算。Rust 完成权威窗口检查点后删除 sidecar。进程重启测试验证 3/3 批次命中且完整 segment JSON 哈希一致。仍需重做特征预处理及语言检测，低置信度顺序二次识别不单独持久化，尚未把每批结果通过 IPC 流式回传 Rust。

## 2026-12-03 V100 实测记录

120 秒现有中文音频（11 个 VAD clip，43.136 秒有效语音），模型常驻后单次解码，Beam 1，关闭可选低置信度重试；显存为 nvidia-smi 采样的测试进程峰值，不含其他生产进程。

| Batch | FP16 耗时 / 显存 | INT8-FP16 耗时 / 显存 |
| --- | --- | --- |
| 1 | 3.763 s / 4388 MiB | 4.355 s / 2404 MiB |
| 2 | 3.071 s / 4612 MiB | 3.626 s / 2660 MiB |
| 4 | 2.611 s / 5092 MiB | 2.981 s / 3204 MiB |
| 8 | 2.477 s / 6020 MiB | 2.759 s / 4260 MiB |

FP16 四组文本哈希一致；INT8-FP16 四组哈希不同，且均慢于 FP16。未提供人工标注，不能声称 WER/CER 相同。保留 FP16/Batch 4 默认。真实进程退出重启：首次 6.025 s（含冷启动）、3 批写入；再次 3.720 s（含冷启动）、3 批命中/0 写入、完整字幕哈希一致。
Encoder 复用实验强制候选选择，3 批/11 片段实际二次解码 1.412 s，0 候选通过质量替换门槛；只证明执行路径可用，不证明低置信度质量收益。
CT2 主动卸载前 4132 MiB，卸载后 324 MiB，重新加载后 3940 MiB；卸载 1.805 s，重新加载 0.509 s。两个独立音频输入的 CT2 双 worker 顺序解码 0.484 s / 异步解码 0.356 s，token 一致；合并两输入编码解码 0.476 s，token 一致。仅底层小样本实验，不等于跨视频调度已接入或联合负载收益。Turbo 模型下载至隐藏 staging 目录，在 model.bin 阶段 240 秒超时，未替换生产模型；待完整下载后继续。仍需多语言带标注样本、并行 Demucs/VoxCPM2 负载及生产端到端验收。

## Production profile (2026-12-03)

The production `subtitle.asr` AppSetting enables the following tested options:

- `cuda_batch_checkpoint_enabled=true` — persist completed CT2 batches.
- `cuda_multilingual=true` — per-segment language detection when the job language is automatic.
- `cuda_encoder_retry_enabled=true` — reuse encoded GPU features for low-confidence re-decode; production cc4066d currently disables overlapping CUDA ASR admission while this is active; the next candidate removes this exclusion under bounded admission.
- `cuda_idle_unload_seconds=60` — move idle model weights to CPU after 60 seconds; the Rust CUDA child remains eligible for reuse until its 300-second idle eviction.
- `cuda_repetition_penalty=1.05` and `cuda_no_repeat_ngram_size=4` are enabled conservatively to discourage repeated decode loops; these are behavior-changing controls and should be reviewed against annotated speech samples.
- `cuda_compute_type=float16`, `cuda_batch_size=4`, `cuda_auto_batch=true` remain the production baseline.

Production release bridge verification on V100:

- 30-second smoke sample: 4.785 s, language `zh`, 3 segments, one durable CT2 batch write, 100% word timestamp coverage.
- 120-second sample with the low-confidence detector forced for exercising the experimental path: 7.386 s, 14 segments, 3/3 batches used Encoder reuse, 11 candidate segments re-decoded, zero candidates passed the replacement quality gate, 100% word timestamp coverage. The experiment confirms execution and conservative fallback, not a measured accuracy improvement.
- GPU memory returned to 0 MiB for the test process after each bridge exited.

Production repetition controls are enabled conservatively (`cuda_repetition_penalty=1.05`, `cuda_no_repeat_ngram_size=4`). Cross-video request aggregation and asynchronous broker scheduling are not enabled in production; only the lower-level CTranslate2 feasibility test has passed.

## Runtime paths

- Python: `/DATA/videoroll-cuda-asr/venv/bin/python`
- Bridge: `/opt/videoroll/current/scripts/native/cuda_asr.py`
- Model root: `SUBTITLE_WHISPER_MODEL_DIR`，默认 `/models/whisper`
- GPU lock: `VIDEOROLL_V2_YOUDUB_RUNTIME/.videoroll-native-gpu.lock`
- Library root: `VIDEOROLL_V2_CUDA_LIBRARY_ROOT`，包含 cuBLAS、cuDNN、CUDA runtime 和 nvJitLink 动态库


## GPU 调度与端到端瓶颈优化（开发候选版本，尚未部署）

- CPU 音频读取及 Silero VAD 在 GPU fence 外执行；无语音时直接返回。诊断增加 audio_load_ms、vad_ms、gpu_wait_ms、model_load_ms、inference_ms，以及 Rust broker_queue_wait_ms。
- large-v3 FP16 Beam 1 + Encoder 复用允许共享准入。限制 Batch≤4、复用及顺序重试 Beam≤3，额外重试前检查 8 GiB 空闲显存；低余量保留首轮结果。静态预算和采样不能代替硬配额。检查点区分实际复用 Beam，并提升运行版本。
- Rust 空闲卸载遇到其他任务持锁时每 5 秒重新尝试，直到 300 秒（或配置的）子进程回收期限；新请求使旧空闲计时失效。
- V100 验收：故意持有 GPU 独占锁时，60 秒静音音频 789ms 返回（GPU wait/model/inference 均为 0）；120 秒语音强制触发复用，共享准入等待 32ms，冷加载 13.591s，推理 7.328s，3 批/11 候选，无 OOM，词级覆盖率 100%。卸载测试确认共享锁存在时返回 deferred；持续重试仍需生产长负载观察。
- 下载：120 秒未增加至少 64 KiB 的有效进度、或 180 秒窗口平均低于 32 KiB/s 且已知剩余大于 1 MiB，重启独立进程组并保留部分文件；先同后端续传一次，再按既有回退策略处理。仅在已报告传输进度时启用；未完成的下载估算按大小以最多 5 分钟的 aging 惩罚排序，未知大小按 256 MiB 估算。不同后端仍不混用部分文件。
- Demucs：已有检查点由 600 秒改为默认 180 秒（可用原环境变量覆盖），10 秒交叠不变；单 CPU 线程预读下一块，GPU 仍顺序处理窗口，保留双模型并行。PCM 指纹忽略 WAV 容器元数据变化，检查点 schema 更新，旧 schema 或旧分块参数的未完成检查点可能需要重算。CPU 故障注入、损坏重算、PCM 指纹测试通过，不宣称实际分离耗时已降低。
- B 站原生字幕：独立同步账本首次尝试延迟 120 秒，已有 CID/分 P 校验、退避和独立状态保留；平台 404 原因尚未完全确认。
- 尚未实现真正跨视频 CT2 动态批处理。当前上游 Batch 内部有 per-request 语言/时间轴/对齐状态，不能直接拼接不同视频或共享整个 BatchedInferencePipeline。需要支持按请求隔离特征、对齐状态、检查点、取消与输出拆分后再接入 broker。
