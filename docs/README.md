# VideoRoll 文档索引

从[项目首页](../README.md)了解系统和本地构建。下表按操作目标列出维护入口；除非另有说明，命令的起始目录都是仓库根目录。

## 使用与接入

| 任务 | 指南 |
| --- | --- |
| 创建任务、验收成片、审核投稿、处理失败 | [操作手册](FEATURES.md) |
| 选择 ASR、排查翻译与断点、配置 RAG、制作 P1/P2 | [媒体与模型](MEDIA.md) |
| 通过脚本接入，处理鉴权、幂等和重试 | [远程 API](REMOTE_API.md) |
| 从浏览器或外部 Agent 提交 | [Chrome / Edge 扩展](../extensions/videoroll-youtube-submit/README.md) · [VideoRoll 技能](../skills/videoroll/SKILL.md) |

## 开发与运维

| 任务 | 指南 |
| --- | --- |
| 跟踪一次请求、理解队列和租约、调试实时刷新 | [系统架构](ARCHITECTURE.md) |
| 构建 C 程序、验证接口或复现队列问题 | [开发与构建](../backend/c/README.md) · [测试与隔离](../backend/c/tests/README.md) |
| 新建数据库、升级历史库或恢复备份 | [数据库手册](../migrations/README.md) |
| 在已有 SQLx 基线上部署 C | [发布、预检与回滚](../deploy/c/README.md) |
| 排查任务无人领取、字幕中断、投稿结果未知 | [Worker 审计与恢复](../deploy/workers/README.md) |
| 维护 Rust 服务、本地推理或旧部署 | [Rust 开发与推理](../rust/README.md) · [独立部署与回滚](../deploy/rust-native/README.md) |

## 文档归属与历史

- 用户能看到的行为写进操作手册；组件间约定写进架构；参数、命令、风险与回退步骤只在对应专项指南维护，其他页面用相对链接引用。新增配置同时更新对应样例，样例只放占位值。
- 不为单次测试、迁移批次或修复另开长期文档。把可重复步骤并入测试指南，把运行结果留在提交、评审或受控的测试产物里。标明验证范围，区分静态检查、隔离测试和真实环境验收。
- [Rust 路由审计](../rust/docs/PARITY_AUDIT.md)和[契约矩阵](../rust/docs/CONTRACT_MATRIX.md)由代码生成，[历史探测报告](../rust/docs/CONTRACT_PARITY_64_20261122.md)保留兼容性附录。它们不是部署手册。不要手改生成的计数、删除配套 JSON，或把原有路由登记数当成验收数。
- [内置技能资源](../rust/resources/agent-skills/)、第三方组件内的说明和许可证由相应模块使用或维护。不要对全仓库按 Markdown 后缀批量删除。

查找整合前的资料可从 Git 历史读取，无需回退工作树。例如：

```sh
git ls-tree -r --name-only d27f04cf -- docs backend/c/docs rust/docs
git show d27f04cf:docs/realtime-events.md
git log --oneline -- docs/ARCHITECTURE.md
```

历史资料可能包含已移除的服务、机器路径和旧权限假设。复现旧问题时匹配当时的代码版本，不在当前环境直接运行旧部署命令。
