# VideoRoll

VideoRoll 是面向已获授权视频的自动化处理、字幕翻译、中文配音、多平台投稿及播控系统。通过统一 Web 界面管理从视频接入到发布、资源回收的完整工作流，也支持逐阶段人工控制。

**当前文档基线：2026-12-02，main `ccfd926`。** 当前主线采用 Rust 原生业务控制、PostgreSQL 持久化队列和原有 React 界面；Python VideoRoll、Celery、Hatchet 不再是该运行架构的必需调度组件。第三方 Python 推理与浏览器引擎仍按需要保留。

> 仅处理自有版权、已获得授权或明确允许再分发的内容。遵守来源及目标平台的使用规则，不绕过访问或版权限制。

## 核心功能

| 模块 | 能力 |
|---|---|
| 视频接入 | YouTube URL、频道/播放列表订阅、首页推荐扫描、自动模式、本地上传、Remote API；独立 yt-dlp 下载 |
| 字幕识别 | Rust 原生 OpenVINO Whisper / Silero VAD、外部 Whisper 兼容及云端提供方；分段识别、检查点及质量诊断 |
| 翻译 | 模型提供方管理、Index-Translate、OpenAI 兼容接口、视频与场景摘要、并行翻译、术语和数字校验、断点续译 |
| RAG / Agent | 词典、知识库、pgvector、Embedding、术语研究、网页/搜索/Wikipedia 工具、结构化 Translation Plan 与 Translation Memory |
| 中文配音 | YouDub（VoxCPM2 + Demucs），直接使用 VideoRoll 中文译稿，音频分离、语音生成、对齐混音、分阶段持久恢复；独立配音队列 |
| 视频渲染 | SRT / ASS、动态 ASS、横竖屏排版、硬字幕、软字幕 MKV、H.264/HEVC/AV1、Intel VAAPI 与远程 Render Worker |
| B 站投稿 | 账号与 Cookie 管理、封面/标题/简介/分区、AI 审核及活动匹配、双 P 合并与 P2 追加、独立原生字幕同步 |
| 其他平台 | Rust 管理 SAU 登录、账号检查和投稿任务，保留 social-auto-upload 浏览器引擎，支持其对应平台 |
| 播控 | 集成 ffplayout，成品媒体导入及播控管理 |
| 运维 | PostgreSQL 队列健康、阶段状态、进度与耗时、资源/GPU、AI 用量、告警、手动暂停和重复错误自动暂停、重试与恢复 |

完整功能与实现边界：[功能手册](docs/FEATURES.md)。近期技术改造与性能优化：[优化记录](docs/OPTIMIZATIONS.md)。

## 工作流

```text
YouTube / 本地上传 / Remote API
                 |
          Rust 接入与持久调度
                 |
              下载/导入
                 |
          ASR → RAG/翻译 → 字幕
                 |
           +-----+----------------------+
           |                            |
       P1 字幕渲染              YouDub 中文配音（可选）
           |                 分离 → TTS → 对齐/混音
           |                            |
           |                        P2 渲染
           +-------------+--------------+
                         |
                 审核与投稿协调
             P1/P2 合并或先 P1 后追加 P2
                         |
               独立字幕同步 / 资源回收
```

P1 与 P2 可独立推进，P2 配音使用已有中文译稿，不要求先完成 P1 投稿；是否合并取决于稿件状态和配置。外部投稿回执不确定时不盲目重发。单个阶段失败不等同于整条流水线必须重做。

## 当前架构

| 层 | 组件 |
|---|---|
| API、业务与调度 | Rust 2024、Axum、Tokio、SQLx |
| 持久化 | PostgreSQL、pgvector、任务/工作流/作业/回执、租约与幂等操作 |
| 前端 | React 18、TypeScript、Vite、Nginx；WebSocket 实时更新 |
| 下载与媒体 | yt-dlp、FFmpeg/FFprobe、可选 aria2c、VAAPI |
| 本地推理 | Rust 原生 OpenVINO 适配器、Whisper、Silero VAD、向量推理 |
| 第三方运行时 | YouDub、VoxCPM2、Demucs、SAU/Playwright、ffplayout |
| 运维 | Linux systemd 原生部署、反向代理 HTTPS、远程渲染协议 |

PostgreSQL 是业务状态与恢复依据；沿用旧版业务表，并通过 Rust 工作流账本管理执行。Web 网关维持既有 /api 与 Worker 接口兼容路径，内部 API 不直接暴露公网。旧 Python/Compose 源码与文档保留用于历史对照，并不表示需要同时运行两套业务消费者。

## 开发与部署

```bash
git clone --recurse-submodules https://github.com/kelriclink/videoroll.git
cd videoroll
# Rust 后端检查与编译
cargo check --manifest-path rust/Cargo.toml --locked
cargo build --manifest-path rust/Cargo.toml --release --locked --bins
# Web 前端（Node 22）
cd src/web
npm ci
npm run build
```

部署需要独立 PostgreSQL 及按功能配置的 pgvector、FFmpeg、下载器、模型与浏览器依赖。请阅读 [Rust 原生部署说明](deploy/rust-native/README.md) 及 [环境模板](deploy/rust-native/videoroll.env.example)，按实际部署核对服务端口、数据目录、权限和 GPU；示例配置不等同于生产实值。数据库迁移、历史所有权接管和正式启动应单独审核，禁止两套业务消费者并行处理同一批任务。

首次登录后，在设置中配置 YouTube 来源与下载、自动模式、ASR、翻译及 RAG、配音、投稿与审核、存储、Remote API。真实平台发布需要有效授权与相应开关。请勿提交 Cookie、API Key、生产配置或模型权重。

## 验证

```bash
cargo test --manifest-path rust/Cargo.toml --locked
cd src/web
npm run lint
npm run test
```

另有隔离数据库和模拟平台验收：`bash rust/scripts/smoke-isolated.sh`（从仓库根目录执行）。隔离测试通过不代表真实 GPU、外部模型或第三方账号投稿已经验收。GitHub Actions 当前保留手动构建及检查入口。

## 文档

- [文档索引](docs/README.md)
- [完整功能手册](docs/FEATURES.md)
- [优化与改造记录](docs/OPTIMIZATIONS.md)
- [Rust 部署](deploy/rust-native/README.md)
- [配音阶段调度](docs/youdub-phase-scheduling.md)
- [Remote API](docs/REMOTE_API.md)
- [第三方参考项目](docs/REFERENCES.md)

旧版设计和分阶段迁移审计见 [Rust 历史记录](rust/README.md) 与 `rust/docs/`，不得直接将早期迁移进度当作当前主线状态。
