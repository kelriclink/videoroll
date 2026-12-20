# VideoRoll 文档索引

当前主线基线：**2026-12-02，main `ccfd926`**。新的功能手册与优化记录以 Rust 主线代码及 Git 历史为依据，区分已实现、条件启用、待实机验收和历史方案。

## 当前文档

| 文档 | 用途 |
|---|---|
| [项目 README](../README.md) | 项目定位、现行架构、流程与快速开始 |
| [功能手册](FEATURES.md) | 全部主要业务子系统、用户操作、配置及功能边界 |
| [优化记录](OPTIMIZATIONS.md) | Rust 迁移、可靠性、吞吐、媒体质量与近期变更的代码证据 |
| [Rust 转 C 评估](C_PORTING_ANALYSIS.md) | 当前 Rust 规模、兼容性约束、C 库边界与分阶段迁移建议 |
| [C 后端工程](../backend/c/README.md) | C 工程构建、兼容边界与当前逐路由迁移进度 |
| [Rust 原生部署](../deploy/rust-native/README.md) | Rust systemd 角色、环境、组装和切换 |
| [YouDub 阶段调度](youdub-phase-scheduling.md) | 长短视频、GPU/CPU 阶段隔离；后续 CPU 扩展见优化记录 |
| [Remote API](REMOTE_API.md) | 外部接入协议参考 |
| [实时事件](realtime-events.md) | WebSocket 事件协议参考 |
| [Agent Skills](AGENT_SKILLS.md) | Skill 和工具边界 |
| [参考项目](REFERENCES.md) | 第三方依赖与上游 |

## 历史与专项资料

以下文档包含旧 Python/Celery/Hatchet/Compose 架构或阶段性方案，仍可用于接口、数据契约及历史实现对照；部署前必须核对 Rust 当前代码，不得据此直接启动旧服务。

- [原产品规格](PROJECT_SPEC.md)、[原架构](ARCHITECTURE.md)、[原部署](DEPLOYMENT.md)、[Python 原生部署](NATIVE_DEPLOYMENT.md)、[原开发指南](DEVELOPER_GUIDE.md)
- [Rust 迁移历史](../rust/README.md) 与 [逐接口契约矩阵](../rust/docs/CONTRACT_MATRIX.md)
- [B 站活动 AI](BILIBILI_ACTIVITY_AI.md)、[B 站发现](BILIBILI_DISCOVERY.md)、[SAU 社交投稿](social-publisher.md)
- [P2 架构](P2_DUBBING_ARCHITECTURE.md)、[统一 P2 渲染](YOUDUB_UNIFIED_P2_RENDER.md)、[配音架构评审](DUBBING_ARCHITECTURE_REVIEW.md)
- [无语音 ASR 与手动 P1/P2](NO_SPEECH_ASR_AND_MANUAL_P1P2.md)、[Index-Translate](INDEX_TRANSLATE_PROVIDER.md)
- [ASS/VFR 渲染](RENDER_ASS_EVENT_VFR_OVERLAY.md)、[渲染上传恢复](RENDER_OUTPUT_UPLOAD_RESUME.md)、[传输并发](TRANSFER_CONCURRENCY.md)
- [工作流状态对账](PIPELINE_STATUS_RECONCILIATION.md)、[兼容告警](COMPATIBILITY_ALERTS.md)、[安全审计](SECURITY_AUDIT.md)、[Redis AOF 历史恢复](redis-aof-recovery.md)、[YouDub SQLite 历史锁问题](YOUDUB_SQLITE_STATUS_LOCK_20261017.md)

## 维护原则

优先核对实际 Rust 路由、调度/执行器、SQL migration、前端调用、部署模板及测试；历史 Python 代码只作为契约对照。静态实现、隔离测试、生产配置和真实端到端验收应分别记录。任何运行参数、真实账号、硬件吞吐、模型效果均不得仅凭源码默认值宣称生产实测。

修改功能、API、队列语义、资源路径、安全边界或部署方式时，同步更新功能手册及相关专项文档；优化记录应记录问题、实施方式、证据、限制及仍需验证的指标。
