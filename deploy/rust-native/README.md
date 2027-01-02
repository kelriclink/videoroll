# Rust 独立部署与回滚

> **已退役 / superseded：下文为纯历史参考，不是生产发布路径。** C 是唯一生产后端/队列消费者，使用 [C 部署](../c/README.md)。Rust 运行件（`run-role.sh`、`stage-release.sh`、`build-web.sh`、`rust@` 单元模板与 `rust/` 源码）已全部删除，下文提及它们的段落仅作历史记录。本目录保留的活资产：Nginx/静态 Web 配置、GPU/nvidia 预检、Index-Echo 配置与 env 样例、`preflight.sh`/`wait-ready.sh`。推理适配器（`videoroll-native-inference` 二进制）的保留边界见[退役记录](../c/RUST_RETIREMENT.md)。

**同一个库只能由一套调度系统接管。** 构建、隔离验证不需要生产凭据。首次切换前不得让新服务连接仍有旧消费者的数据库或存储目录。

## 1. 构建并组装候选版本

使用干净提交，确认 `vendor/youdub_webui` 随源码检出。启用社交投稿时另用 `git submodule status --recursive` 核对 `social-auto-upload` 子模块。准备 Node 22、npm、支持 Rust 2024 的工具链、OpenSSL 3 开发库（Debian：`libssl-dev`）、Nginx 和匹配的 MIME 表。在仓库根目录执行，按主机调整 Nginx 路径：

```bash
set -eu
(cd src/web && npm ci)
bash deploy/rust-native/build-web.sh
cargo build --release --locked --bins --manifest-path rust/Cargo.toml
out="$PWD/release-$(git rev-parse HEAD)"
bash deploy/rust-native/stage-release.sh "$out" "${CARGO_TARGET_DIR:-rust/target}/release" /usr/sbin/nginx /etc/nginx/mime.types
(cd "$out" && sha256sum -c SHA256SUMS)
```

[组装脚本](stage-release.sh)要求输出为不存在的绝对路径，只生成候选目录，不安装、启动或改库。核对 `SOURCE_REVISION`，整体交付桥接脚本及同目录依赖，不能只更新 YouDub 而遗漏 `cuda_asr.py`、`gpu_cooperative.py` 等。模型和[原生推理适配器](../../rust/README.md)需另装。

在隔离构建机验证（Docker、Python、Nginx、已缓存的 Cargo 依赖和脚本指定的历史参考源码；使用默认 Cargo 输出目录）：

```bash
VIDEOROLL_V2_TEST_NATIVE_DEPLOYMENT_ONLY=true bash rust/scripts/smoke-isolated.sh
```

测试用临时 PostgreSQL、七个 Rust 角色和 Nginx 检查协议、页面、授权与预检，不安装生产单元，不验证真实投稿、模型或 GPU。

## 2. 准备目标主机

- 建立 `videoroll` 用户和组，授予存储根目录读写权、程序和运行库读取执行权。部署 `libcrypto.so.3`、FFmpeg、FFprobe、aria2c、curl。将核验发行 SHA-256 的 `yt-dlp_linux` 安装到 `/opt/videoroll/bin/yt-dlp`（root、`0755`），确保服务 PATH 可找到 `/usr/local/bin/deno`。升级前以服务用户验证候选程序的 `--version` 和公开视频 `--simulate`，确认使用 Deno 后再原子替换。
- 将候选放到 `/opt/videoroll-rust/releases/<revision>`，再次校验清单。保留旧版本和配置；停服切换时再将 `/opt/videoroll-rust/current` 指向审核通过的版本。
- 从[模板](videoroll.env.example)创建 `/opt/videoroll-rust/config/videoroll.env`（root、`0600`），升级时逐项合并，不覆盖原配置。填写 `DATABASE_URL`、`VIDEOROLL_V2_STORAGE_ROOT`、`VIDEOROLL_V2_INTERNAL_TOKEN` 和 `INTERNAL_API_SECRET`。历史 Fernet 密钥通过 `VIDEOROLL_FERNET_KEY_PATH` 指向原普通文件的绝对路径（服务用户持有、`0600`、非符号链接），不得重写历史密文。
- 将 [Nginx 配置](nginx.conf)放到 `/opt/videoroll-rust/config/nginx.conf`。将 [systemd](systemd/) 下的 `videoroll-rust.target`、预检、Web、角色模板和 Worker 的 `10-dependencies.conf` 按相对层级安装到 `/etc/systemd/system/`，执行 `systemctl daemon-reload`，此时不要启动。GPU 单元按需安装，不覆盖旧 target。

## 3. 首次切换与日常启动

1. 暂停新旧任务生产者、消费者和远程执行器，人工排查容器及手工进程。记录未完成外部操作，备份数据库、媒体、配音状态、原程序和配置，确认恢复方案可用。
2. 指向候选版本，核对 `VIDEOROLL_V2_STANDALONE=true` 和 `VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=true`。独占接管时必须设置 `VIDEOROLL_V2_ALLOW_V1_PROVIDER_WRITES=true`、`VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=true`，缺失时预检拒绝启动，设置保存会返回 409。不要连带开启扫描、投稿、清理、测试回环或远程渲染权限。
3. 按[数据库手册](../../migrations/README.md)显式迁移、核查并接管历史任务及投递。使用同一服务配置和身份运行 `videoroll-v2 standalone-preflight`，确认版本、校验和、所有权、旧工作流、投递、未知投稿、存储与密钥检查通过。只读预检无法证明平台回执或外部进程状态。
4. 通过后由运维执行 `systemctl start videoroll-rust.target`。日常启动的[预检脚本](preflight.sh)只识别已知旧单元，使用 `--startup` 隔离 Rust 未知投稿，旧所有权或未解决的旧投递仍阻断启动。**不可用该模式代替首次验收。**

## 4. 验收与回滚

[角色脚本](run-role.sh)固定监听回环。Worker 无监听端口，须等下列内部服务全部就绪才领取；Web 等 API 就绪。

| 服务 | 回环端口 | 检查 |
|---|---|---|
| API | 18080 | `/ready` |
| Bilibili、字幕、YouTube | 18082、18083、18084 | `/health` |
| Egress、SAU | 18086、18087 | `/health` |
| Nginx | 13001 | 页面和认证接口 |

```bash
systemctl status videoroll-rust.target videoroll-rust@worker.service
curl -fsS http://127.0.0.1:18080/ready
for port in 18082 18083 18084 18086 18087; do curl -fsS "http://127.0.0.1:$port/health" || break; done
```

- 外层单独配置 TLS 和访问控制，仅信任受控代理。旧 `/api/*` 映射至 `/api/v1/*`，`/api/v1/*` 和 `/render-workers/v1/*` 保留原 URI。禁止对公网直接开放内部服务、noVNC 或实验 `/api/v2/*`。
- 登录后查看 `/api/v1/system/overview` 的租约、队列和 GPU 等待，以及 `/api/v1/system/resources` 的资源采样；采样未知不等于空闲。用缺少必填字段的无效请求确认模型、字幕设置进入参数校验而非返回写入门禁 409。经授权逐项验收真实模型、GPU 和平台流程，再按需放开自动化。
- **回滚**：先停生产者，再停 Rust target 和远程执行器。核对平台已接收操作、投递账本与租约；不明回执先查平台。按已验证的数据库恢复或逆向切换方案恢复匹配的程序、配置和媒体，确认唯一消费者后再启动。不能仅切换 `current` 或直接重启旧队列。

## 可选组件

### Intel VAAPI 与 NVIDIA CUDA

- Intel：设置 `INTEL_GPU_RENDER_DEVICE`（如 `/dev/dri/renderD128`）。确认主机有 `render`、`video` 组，安装 [Worker GPU 权限配置](systemd/videoroll-rust@worker.service.d/20-gpu-access.conf)。以服务用户执行 `vainfo --display drm --device /dev/dri/renderD128`，确认 FFmpeg 提供 `ass`、`overlay_vaapi` 和目标 VAAPI 编码器。默认尊重渲染配置；仅需自动选卡时设 `VIDEOROLL_V2_RENDER_GPU_AUTO=true`。
- 仅 NVIDIA 主机：安装[初始化脚本](nvidia-device-preinit.sh)到 `/usr/local/libexec/videoroll/nvidia-device-preinit.sh`（`0755`），将同名 `.service`、`.timer` 装到 `/etc/systemd/system/`（`0644`）。执行 `systemctl daemon-reload`、`systemctl enable nvidia-device-preinit.service` 和 `systemctl enable --now nvidia-device-preinit.timer`。每 60 秒补建缺失节点，不重置驱动。
- CUDA 探测默认以 `videoroll` 使用 `/DATA/youdub-runtime/venv/bin/python`，可用 systemd 覆盖 `VIDEOROLL_GPU_PROBE_USER`、`VIDEOROLL_GPU_PROBE_PYTHON`。查看 `/run/videoroll-gpu-readiness.json`；有活动计算时不另建上下文，超过 5 分钟未探测视为未知。暂不可用（退出码 46）保留断点、退还尝试次数，60 秒后重调度；已暂停队列须人工恢复。

### 浏览器、播放与配音

- SAU 独立配置 Python/Playwright、CLI、X11、noVNC、websockify 和 Cookie 目录，各角色共用同一 SAU 存储根。保留限定授权范围的 `auth_request`。ffplayout 维持回环 8787 反代及既有媒体导入路径。
- YouDub 独立配置 Python、桥接、模型和运行目录，不与活跃旧运行时共用。启用 Index-Echo 前按[模板](index-echo.env.example)完成真实语音到语音验收，保留历史任务所需的 YouDub 环境。
- 有排队或执行中的配音任务时不能切换 YouDub 语音模型，须等任务完成。通过 `PUT /api/v1/settings/dubbing/provider` 提交 `{"provider":"voxcpm2"}` 或 `{"provider":"moss-tts"}`。重试沿用任务固定的模型和指纹，未指定模型的旧任务使用 VoxCPM2。
- MOSS-TTS-v1.5：用 `MOSS_TTS_MODEL_DIR`、`MOSS_TTS_CODEC_DIR` 指定模型和音频分词器，核对配置、索引和全部权重分片。默认批量 16（范围 1–32），独占显卡才考虑 32；模型 FP16、分词器 FP32。冷加载至少需 24,000 MiB 可用显存，驻留执行至少保留 5,000 MiB。保留与 CUDA ASR、Demucs 的互斥锁；显存不足先卸载分词器再缩批。`MOSS_CODEC_RESIDENCY=adaptive` 可改为 `window` 保守运行。
- 可用 `moss_fp16_cache.py` 离线构建派生权重，`MOSS_TTS_FP16_CACHE_DIR` 指定目录，`MOSS_TTS_FP16_CACHE=0` 禁用。运行时不生成缓存，校验失败回退原权重。上线前用真实任务验证 ASR、Demucs、配音和渲染的联合调度。
