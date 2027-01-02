# Repository Guidelines

C 后端位于 backend/c/，是唯一的生产实现；Rust 后端与 Web 前端源码已移除（Web 使用 releases/native-frontend 的预构建产物）。social-auto-upload/ 是 SAU 引擎源码 submodule，SAU venv 的 editable 安装指向它，为唯一的非 C 代码例外。PostgreSQL 保存业务状态和队列；模型和浏览器引擎使用独立运行时。部署查看 deploy/c/、deploy/workers/ 和 deploy/rust-native/（仅存 index-echo/nvidia 等保留件），数据库初始化见 migrations/README.md（SQL 迁移在 migrations/sql/）。按 docs/README.md 的归属更新现有手册，不为单次改动另建进度文档。

## Commit & Pull Request Guidelines
Recent history favors short imperative subjects with Conventional Commit prefixes, for example `feat: add tool-driven RAG agents` or `fix: harden publish retry and proxy checks`. Keep commits focused. PRs should include a summary, linked issue when applicable, config/schema notes, UI screenshots, and verification commands. For owner-requested changes on `main`, push each verified commit to `origin/main` (fast-forward only) as part of the same task and verify the remote head. If pushing fails, explicitly report the unpushed commit rather than claiming completion. Never force-push or overwrite remote work.

## Security & Configuration Tips
Start from `deploy/rust-native/videoroll.env.example`. Never commit real cookies, API keys, database dumps containing credentials, or generated model data. PostgreSQL is the durable recovery source and may contain recoverable plaintext platform credentials by deployment policy. RAG vector search may require pgvector. Treat downloader, auth, publishing, LLM tools, URL fetching, and secret storage as security-sensitive. Document new env vars and keep tests offline with bounded tool/fetch budgets.
