# Rust 原生本地推理适配器（可选）

独立 Rust crate，与主程序的长度前缀 JSON 协议兼容。Worker 保留现有租约、检查点、GPU 互斥、子进程池与字幕质量控制。原生适配器缓存每个会话的模型并使用相同的设备锁；支持 OpenVINO Whisper、原 Silero V6 ONNX、OpenVINO IR Embedding 和设备枚举。已退役 CTranslate2/Faster-Whisper 和非 OpenVINO SentenceTransformer 本地后端，不再提供 Python 回退。远程接口保持支持。

- OpenVINO / GenAI 2026.4.1：Intel 官方 GenAI Ubuntu24 x86_64 原生归档，解压到 `/opt/videoroll/runtime/openvino-2026.4.1`；官方 SHA-256 `b8ba7b6e5ae7899e63e5e3c7f9d022ad8a4207247521e46c507f6f3ef23ea2c5`。
- ORT 1.30.0 / Silero V6：独立目录 `/opt/videoroll/runtime/silero-v6-ort-1.30.0`，包含 `libonnxruntime.so`（指向 1.30.0）、`libonnxruntime_providers_shared.so` 和 `silero_vad_v6.onnx`；权重和原生库可从已验证的原 faster-whisper/onnxruntime 分发包提取，无需运行 Python。VAD 分段算法依据现有 faster-whisper (MIT) 行为和 Silero VAD (MIT)。
- 编译：`cargo build --release --locked --manifest-path rust/native-inference/Cargo.toml`，将 `videoroll-native-inference` 安装为 root-owned 0755 `/opt/videoroll/bin/videoroll-native-inference`。
- 启用：`VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE=/opt/videoroll/bin/videoroll-native-inference`。原生运行库路径通过 `VIDEOROLL_V2_OPENVINO_RUNTIME` 和 `VIDEOROLL_V2_SILERO_RUNTIME` 可显式指定。未设 native 路径时本地推理不可用。新原生后端加入 ASR 指纹，避免混用旧后端的部分检查点。
- 本地测试：`cargo test --locked --manifest-path rust/native-inference/Cargo.toml`。真实硬件及不同语言、长音频、断点恢复需要单独对比。

## link 实机初验（2026-11-28）

- 同一 7.04 秒合成英语语音，A380/Whisper Large V3 FP16：旧 Python 27.160 s、Rust 单次 28.178 s，峰值独立显存 3822.4 / 3822.3 MiB；识别文本一致。常驻 Rust 第二次调用 1.790 s，返回与旧适配器 JSON 一致。首个常驻请求包含生产 GPU 锁等待，不计为纯推理耗时。
- 7.04 秒和含 3 秒静音的 17.08 秒样本，ASR VAD 与 timing VAD 共四组时间区间完全一致。
- CPU BAAI/bge-small-zh-v1.5，512 维，测试句向量逐元素相等（余弦 1.0）。当前生产配置 Qwen3-Embedding-8B 未在本地模型目录发现、RAG 禁用；不声称已验收该模型。
- 以上仅是有限输入的等价性初验，不代表多语言、长视频或全部模型的完整质量测试。根据后续用户决定，其他本地引擎已退役。

## A380 INT8 Encoder 批处理实测（2026-12-10）

OpenVINO 2026.4.1、Whisper Large-v3 INT8，真实 GPU.0 编译和推理，隔离生产 Worker；每批预热一次、计时三次取中位数，独立的固定种子合成 Mel 输入，Batch 1 分别计算每个样本作为基线。显存统计包含设备基线约 443 MiB，非纯模型占用。

| Batch | 单批秒数 | 音频片段/秒 | 峰值本地显存 GiB | 最大绝对差/RMSE |
|---|---:|---:|---:|---:|
| 1 | 0.22288 | 4.4867 | 1.105 | 0 / 0 |
| 2 | 0.40977 | 4.8808 | 1.152 | 0 / 0 |
| 4 | 0.75680 | 5.2854 | 1.245 | 0 / 0 |
| 8 | 2.03918 | 3.9231 | 1.431 | 0 / 0 |

复现脚本：`scripts/native/benchmark_openvino_encoder.py`。Batch 4 在此次样本上比单批提高约 17.8% Encoder 吞吐量；Batch 8 降低约 12.6%。这不是端到端 ASR 测试，不能据此宣称完整 ASR 加速，也不意味着生产 WhisperPipeline 支持批量 Decoder。Decoder 的状态管理与共享权重仍须单独实现并验证。

新增的原生诊断返回 `vad_ms`、`model_load_ms`、`inference_ms`，Broker 补充 `broker_queue_wait_ms`。启用识别 VAD 时，用同一组 Silero 概率生成识别和时间轴修正两套分段规则。禁用 VAD 或旧原生程序缺少 timing_vad 时，保持原有独立 timing 请求回退。

可选编译缓存环境变量：`VIDEOROLL_V2_LOCAL_INFERENCE_CACHE_DIR`，由 Broker 传递给原生适配器并用于 OpenVINO `CACHE_DIR`，建议放在数据盘。i915 显存水位保护在既有 ASR/渲染槽位约束之上收紧准入，不能读取设备数据时保持原有槽位限制。

## 2026-12-10 第二轮实机验证

- 30 秒真实英语样本，A380 INT8，首次缓存编译加载 40.2717 秒，独立进程缓存命中加载 18.8335 秒，下降约 53.2%；缓存约 1.5 GiB。随后 Rust 原生适配器读取同一缓存成功，60 秒样本返回 13 段，加载 17.941 秒。link 已启用 `/DATA/videoroll/data/openvino-cache-2026.4.1`。
- 可选 C++ 详细指标桥接 `src/whisper_metrics.cpp` / `src/whisper_metrics.rs` 保持官方 GenAI 生成逻辑，通过版本化窄 C ABI 读取原始 encoder、decoder、特征提取、时间戳处理计数和耗时；不暴露 C++ 对象布局，不修改 Rust 调度职责。60 秒英语同样本与旧 C API 适配器相比，13 个 segments 的文本/时间戳及 timing_vad 完全一致。桥接实测：加载 14.745 秒，推理 13.498 秒，Encoder 1.328 秒/4 次，Decoder 8.194 秒/233 次，特征提取 0.350 秒/4 次。单样本验证不代表所有语言和参数。
- 桥接编译（针对安装的 2026.4.1 SDK）：`R=/opt/videoroll/runtime/openvino-2026.4.1; L="$R/runtime/lib/intel64"; g++ -std=c++17 -O2 -shared -fPIC -I"$R/runtime/include" rust/native-inference/src/whisper_metrics.cpp -L"$L" -Wl,-rpath,"$L" -Wl,-rpath-link,"$R/runtime/3rdparty/tbb/lib" -lopenvino_genai -lopenvino -o libvideoroll-whisper-metrics.so`。部署库至 root-owned 固定绝对路径，并通过 `VIDEOROLL_V2_LOCAL_INFERENCE_METRICS_BRIDGE` 显式启用；未配置时保留原 C API 路径。启用必须同时更新父程序和原生适配器，且重新启动 Worker。
- `scripts/native/benchmark_openvino_stateful.py`：Encoder 单份 CompiledModel、2 个 InferRequest，双输入中位 430.876 ms，峰值显存 1.483 GiB，最大输出差 0。stateful Decoder 128 个状态变量，合成 hidden states、固定 teacher-forced token，结果如下。显存含约 0.8 GiB 设备基线。

| Decoder Batch | tokens/s | 中位单步 ms | 峰值显存 GiB | 最大 logits 差 | Argmax 一致率 |
|---|---:|---:|---:|---:|---:|
| 1 | 19.651 | 37.109 | 2.435 | 0 | 100% |
| 2 | 38.878 | 39.658 | 3.156 | 0.035232 | 94.44% |
| 4 | 61.096 | 56.722 | 4.591 | 0.030340 | 91.67% |

这仅验证编译模型请求池与 KV state 批量运行可行性，并非端到端转录正确性。生产仍使用 GenAI WhisperPipeline；在实现 EOS、时间戳约束、变长序列状态管理及多语言真实输出等价测试前，不启用自研批量 Decoder。

调度改进：ASR 准入独立 1800 秒预算，超时按基础设施延期而非消耗业务重试；每次推理重新获得原有执行预算。ASR 请求 FIFO、阶段需求票据及渲染等待票据用于保护窗口间隙，避免额外长渲染抢占；已有编码不被中断。已取得的设备 lane 记录保守预留值（INT8 2400 MiB、FP16 4400 MiB、渲染 1100 MiB、基线 896 MiB、余量 256 MiB），并与实测显存水位共同判断，不是 GPU allocator 硬限制。生产 A380 采用 i915 采集服务的 root-owned per-PCI 计数，Worker 不需提升权限。队列 API 及 UI 另行展示实时 ASR 资源等待，不将历史 GPU 错误误报为当前异常。
