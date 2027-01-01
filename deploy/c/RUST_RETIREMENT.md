# Rust 生产运行时退役边界（2027-01-01）

## 结论与非目标

**C 是唯一生产后端/队列消费者实现；`rust/src` 已 superseded。** 旧源码只保留为历史协议、差分 oracle、设计参考及经审核的回滚材料。不能因此声称所有历史 handler 已完全等价：本次候选 `contract-audit --json` 为 `legacy_routes=217, implemented=176, partial=40, verified=0, service_adapters=74`。注册状态不等于真实全量验收，本次不将 partial 改成 implemented，不伪造 verified。

不删除历史发布目录、SQLx 迁移、测试 oracle 或正在使用的工具；不改前端/SAU-native；不重启服务、改数据库、重排队列或触发真实投稿。线上 `config/rust.env` 的名称是兼容配置名，并不证明运行 Rust 服务。

## 1. native-inference：部分已迁 C，embedding 明确保留

| 能力 | 生产调用路径 | 处置 |
| --- | --- | --- |
| OpenVINO ASR | C 字幕执行器 → `vr_asr_native_path()` → 同目录 `videoroll-c-inference`（可用 `VIDEOROLL_C_INFERENCE` 覆盖） | 已迁 C；不读取 legacy helper 变量 |
| Silero VAD | 同一 C 推理程序 + ONNX Runtime C ABI | 已迁 C |
| 设备枚举 | `vr_local_inference_devices()` 的 devices 分支 → C 推理程序 | 已迁 C；没有 Rust 回退 |
| CUDA ASR | C 字幕执行器 → 既有 `cuda_asr.py` 桥接 | 保留既有 Python/CUDA 路径；不是 Rust helper |
| 本地向量 embedding | C `local_embedding_execution.c` → `vr_embedding_inference_request()` → 可选兼容适配器 | **保留 Rust helper，但仅用于 embedding** |
| 翻译/队列/租约 | 既有 C 服务、HTTP provider 与数据库状态机 | 不切换、不重启、不修改 |

embedding 适配器位于 `rust/native-inference`，**不是 `rust/src` 服务树**。它使用 HuggingFace Rust `tokenizers::Tokenizer` 解释任意已支持 `tokenizer.json`，按模型配置截断，组装 OpenVINO 输入张量，执行 attention-mask mean pooling 和 f32 L2 归一化。C helper 目前只分派 `devices`、`vad`、`asr`，没有 tokenizer/embedding 实现。OpenVINO 提供 C API，但并不自动提供等价的 HuggingFace tokenizer；仓促替代会改变向量空间、召回和知识库结果。因此本轮不能安全等价迁移，也不能直接删除该程序。后续退役前须覆盖 BGE 小模型/M3 的多语 token ID、特殊 token、截断、mask、pooling、数值误差及已有向量召回一致性。

配置独立为 `VIDEOROLL_C_EMBEDDING_INFERENCE`：未设置时兼容旧 `VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE`；显式空值或相对路径禁用（不会回退到旧值）。两者都不参与 ASR/VAD/设备枚举路径选择。C 侧入口只接收 `kind=embedding`，拒绝 ASR/VAD/devices，继续保留绝对/可信 root 路径、最小环境、离线模式、分帧上限、截止时间/取消、GPU 锁、进程回收和 quarantine。

## 2. 历史 release 引用清单

2027-01-01 只读扫描 `config/rust.env`、`config/videoroll.env`、配置目录、systemd 及仓库 deploy：

| 引用 | 处置与理由 |
| --- | --- |
| `config/rust.env` 的 `VIDEOROLL_V2_LOCAL_INFERENCE_NATIVE` → `releases/rust-a829cd4/bin/videoroll-native-inference` | 迁移计划改为已验证的 `/opt/videoroll/bin/videoroll-native-inference`，并补新 embedding 专用变量。旧键保留为滚动兼容别名，不删除功能 |
| 同文件 `VIDEOROLL_V2_LOCAL_INFERENCE_METRICS_BRIDGE` → `releases/rust-a829cd4/bin/libvideoroll-whisper-metrics.so` | 迁移计划改为 `/opt/videoroll/bin/libvideoroll-whisper-metrics.so`。这是 C++ WhisperPipeline 的窄 C ABI bridge，**不是 Rust 动态库**；官方 GenAI C API 缺完整 metrics，C 推理直接 dlopen 此库，故保留 |
| `config/videoroll.env` | 未发现 Rust release 引用；`/opt/social-auto-upload-rust` 是本轮排除的 SAU 安装名，不擅改 |
| 配置历史备份 `rust.env.bak-pre-c-cutover-20261231-090929` | 同两条历史路径，只是备份；不改恢复点，不被活跃单元加载 |
| 旧 `videoroll-rust-access-api.service` / `videoroll-rust-worker.service` | `ExecStart` 仍记载 `current/bin/videoroll-v2`，现场 inactive/dead 且 disabled；`current` 指向 `native-frontend`，其中仍保留旧二进制。因此不是当前生产依赖，但手动启动仍有风险。先保留供运维审核归档；如需进一步 mask 必须由整合者审批，不在线改 systemd，也不因前端目录名而删除其内容 |
| `deploy/rust-native/{run-role,stage-release,preflight}.sh` | 已默认拒绝运行，显式 `VIDEOROLL_ALLOW_LEGACY_RUST=1` 才恢复历史入口；preflight 加入 C 角色冲突检查，禁止无意复活 Rust 消费者 |
| `deploy/rust-native` 的 systemd/Web/静态资产和文档中的 Rust release root | 明确标为历史/回滚资产；Web 与独立 GPU/Index-Echo 等不因目录名删除。前端不在本轮范围 |
| `deploy/c/paths.env.example` 的 `VIDEOROLL_RELEASE_ROOT` | 改为注释，注明仅供显式 Rust 回滚；C 本身不读取此键。监测旧 worker 单元名的兼容项只探测状态，不启动 Rust |
| `rust/src`、`rust/migrations`、C tests/tools 中 oracle/契约引用 | 前者为 superseded 参考源码；迁移 SQL 仍是必须保留的数据契约；测试引用是构建/验收依赖，不是生产 exec/runtime 依赖 |

C 生产源码中未发现执行 `videoroll-v2`、`rust/target` 或历史 Rust release 路径。协议头 `x-videoroll-v2-internal-token` 和 health 的历史 service 名是兼容 wire 字段，不改名破坏调用方。

## 3. 配置迁移：只生成计划，写入由整合者另行执行

[迁移工具](retire-rust-paths.py) 默认只读，不 source 环境文件、不打印其他环境值、不安装二进制、不重启服务。只管理上述两项已知文件和新的 embedding 键；自定义路径不猜测、不替换。它要求 root 持有、0600 的普通 env 文件及可信祖先目录，拒绝符号链接、重复键、shell 展开和父路径穿越；核对旧/新文件 root 所有权、可执行性及 SHA-256 等字节后才给计划。

```sh
python3 -B deploy/c/retire-rust-paths.py /opt/videoroll/config/rust.env
# 审核完整 C 候选与配置计划后，获准的整合者才执行：
python3 -B deploy/c/retire-rust-paths.py /opt/videoroll/config/rust.env --write
```

`--write` 创建独占的 `.pre-c-rust-retirement` 私有备份，拒绝覆盖已有恢复点，并在同目录 fsync + 原子替换。并发运维修改会使检查失败；仍应在受控的单操作者配置窗口执行。旧 alias 与新键均指向中性路径，故可先更新配置，再部署 C；在候选尚未部署前，旧 C 会继续读取 alias。**现有进程的环境不随文件变化**：不允许据此删除旧目录；后续由整合者统一安排安全重启，并核查 `/proc/<pid>/environ` 的这三个非秘密键、`/proc/<pid>/maps` 及在途子进程后，才能宣布线上路径已解除依赖。

本轮没有对线上配置使用 `--write`，因此线上旧路径依赖仍明确存在；交付的是已验证的迁移步骤，不冒称线上已清零。

### 现场等字节证据

历史 release 与中性安装副本分别相等：

```text
videoroll-native-inference:
cedd4a905726e8fe31b7f663750227229dd0e5a4415902da946267cb3f973437
libvideoroll-whisper-metrics.so:
1d08507198e9e9337736f5d6ef09fb15c454b7f04a98e4598f8b32b0fbd9ab7d
```

## 4. 验证证据和限制

- 独立完整构建：`cmake -S backend/c -B /4t/vr-mig-rust-build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DVR_WITH_BACKEND_LIBRARIES=ON -DVR_WITH_ASR_PROVIDER_TESTS=ON -DVR_WITH_WHISPER_ZIP_FIXTURE_TEST=ON`；随后 `cmake --build /4t/vr-mig-rust-build --parallel 4` 成功。既有其他文件有 warning；不是零 warning 声明。
- `ctest --test-dir /4t/vr-mig-rust-build --output-on-failure`：13/13 通过。新增测试覆盖专用 embedding 配置优先级/显式禁用、ASR 路径隔离、非 embedding 请求拒绝、迁移等字节/幂等/秘密保留/拒绝重复键和 shell 文本/并发修改/私有独占备份，以及历史脚本默认退役和 C 活跃时回滚拒绝。
- `python3 -B backend/c/tests/c_inference.py /4t/vr-mig-rust-build/videoroll-c-inference` 成功：真实 Silero 语音/静音/FLAC，OpenVINO 设备 `CPU, GPU.0, GPU.1`；Whisper 使用 ABI fixture 验证选项、模型复用、计时和诊断。**不是新做了真实模型 ASR 或真实 embedding 向量一致性验收。** 本轮不更换任何内核/模型。
- 只读 `systemctl list-units --all 'videoroll*'` / `systemctl show`：现场 11 个 C 角色 active/running（含 API 的 6 服务 + 5 消费者）；旧 Rust API/worker inactive/dead。C 执行文件为 `/opt/videoroll/bin/videoroll-c`，配置仍读取兼容名 `config/rust.env`。本轮不启停服务，不连接生产数据库写入。
- 现场 dry-run 恰好输出 helper 中性路径、embedding 新键、metrics 中性路径三条计划；没有泄露其他配置或触碰配置内容。运维仍须完成应用/安全重启/运行进程复验，才能归档旧发布目录。
