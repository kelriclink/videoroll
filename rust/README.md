# Rust 后端与本地推理

Rust API 和 Worker 用 PostgreSQL 保存业务状态、租约和投递记录，不依赖 Celery、Hatchet 或 Redis 调度。模型和浏览器引擎独立运行。参见[系统架构](../docs/ARCHITECTURE.md)、[数据库初始化](../migrations/README.md)、[部署与回滚](../deploy/rust-native/README.md)。

## 构建与检查

在仓库根目录使用支持 Rust 2024 的工具链；Debian 构建机安装 `libssl-dev`。以下命令不启动服务：

```bash
cargo build --locked --release --bins --manifest-path rust/Cargo.toml
cargo test --locked --offline --lib --manifest-path rust/Cargo.toml
python3 rust/scripts/audit_contract_matrix.py --check
```

离线测试需先缓存依赖。主包生成 `videoroll-v2`（API、Worker、内部服务及运维命令）、`videoroll-egress` 和 `videoroll-sau`。旧接口范围见[契约矩阵](docs/CONTRACT_MATRIX.md)及[差异审计](docs/PARITY_AUDIT.md)，不要手工改生成结果。

## 可选：OpenVINO 本地推理

独立适配器通过长度前缀 JSON 提供 Whisper、Silero V6 VAD、OpenVINO IR 向量模型和设备枚举。Worker 负责租约、检查点、设备互斥、子进程池和字幕质检，适配器按会话缓存模型。未配置适配器时这条本地路径不可用，**不会回退到 Python**；远程接口和独立 CUDA 运行时另行配置。

1. 安装 Intel OpenVINO GenAI 2026.4.1（Ubuntu 24 x86_64）至 `/opt/videoroll/runtime/openvino-2026.4.1`。该归档的 SHA-256 为 `b8ba7b6e5ae7899e63e5e3c7f9d022ad8a4207247521e46c507f6f3ef23ea2c5`，先核验再解压。
2. 在 `/opt/videoroll/runtime/silero-v6-ort-1.30.0` 放置已校验的 `libonnxruntime.so`（指向 1.30.0）、`libonnxruntime_providers_shared.so` 和 `silero_vad_v6.onnx`。可从已验证的 ONNX Runtime 和 faster-whisper 分发包提取，无需运行 Python。
3. 从仓库根目录测试和构建。主发布脚本不打包此程序；另将产物安装至下述绝对路径，所有者 root、权限 `0755`。

```bash
cargo test --locked --manifest-path rust/native-inference/Cargo.toml
cargo build --release --locked --manifest-path rust/native-inference/Cargo.toml
```

4. 在[服务环境](../deploy/rust-native/videoroll.env.example)中配置程序、运行库及实际模型目录，重启相关角色：

```ini
VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE=/opt/videoroll/bin/videoroll-native-inference
VIDEOROLL_V2_OPENVINO_RUNTIME=/opt/videoroll/runtime/openvino-2026.4.1
VIDEOROLL_V2_SILERO_RUNTIME=/opt/videoroll/runtime/silero-v6-ort-1.30.0
SUBTITLE_WHISPER_MODEL_DIR=/DATA/videoroll/data/models/whisper
SUBTITLE_RAG_EMBEDDING_MODEL_DIR=/DATA/videoroll/data/models/embeddings
```

各角色的 `VIDEOROLL_V2_LOCAL_INFERENCE_GPU_LOCK` 必须指向同一本地文件系统上的同一基路径，运行中禁止删除锁。每设备默认一个槽位，显存压力测试通过后才增加。i915 水位只能收紧准入，采样不可用时仍按槽位限制；不要给 Worker 提权。可把 `VIDEOROLL_V2_LOCAL_INFERENCE_CACHE_DIR` 放在可写数据盘以复用编译缓存。

## 推理验收与诊断

- 用实际设备对比多语言、长音频、静音、分段时间戳、向量维度和断点恢复。后端参与 ASR 指纹，不混用旧检查点。生产用 GenAI WhisperPipeline，不能用合成 Encoder 或批量 Decoder 基准代替整段转录验收。
- 分开查看 `broker_queue_wait_ms`、`vad_ms`、`model_load_ms`、`inference_ms`。ASR 准入等待超时按基础设施延期，不扣业务重试。缺少 `timing_vad` 时可单独请求时间轴分段。
- 可选详细指标桥接：按下列命令用匹配的 SDK 构建。将库安装到 root 持有的固定绝对路径，设置 `VIDEOROLL_V2_LOCAL_INFERENCE_METRICS_BRIDGE` 指向它；同步升级父程序和适配器，再重启 Worker。未设置时使用原 C API。

```bash
R=/opt/videoroll/runtime/openvino-2026.4.1
L="$R/runtime/lib/intel64"
g++ -std=c++17 -O2 -shared -fPIC -I"$R/runtime/include" \
  rust/native-inference/src/whisper_metrics.cpp -L"$L" -Wl,-rpath,"$L" \
  -Wl,-rpath-link,"$R/runtime/3rdparty/tbb/lib" -lopenvino_genai -lopenvino \
  -o libvideoroll-whisper-metrics.so
```
