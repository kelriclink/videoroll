# Repository Guidelines

Rust API、业务状态和 PostgreSQL Worker 位于 rust/。Web 在 src/web/，生产部署入口在 deploy/rust-native/。模型和浏览器引擎使用独立运行时。数据库初始化按 migrations/README.md 操作。

## Commit & Pull Request Guidelines
Recent history favors short imperative subjects with Conventional Commit prefixes, for example `feat: add tool-driven RAG agents` or `fix: harden publish retry and proxy checks`. Keep commits focused. PRs should include a summary, linked issue when applicable, config/schema notes, UI screenshots, and verification commands. For owner-requested changes on `main`, push each verified commit to `origin/main` (fast-forward only) as part of the same task and verify the remote head. If pushing fails, explicitly report the unpushed commit rather than claiming completion. Never force-push or overwrite remote work.

## Security & Configuration Tips
Start from `deploy/rust-native/videoroll.env.example`. Never commit real cookies, API keys, database dumps containing credentials, or generated model data. PostgreSQL is the durable recovery source and may contain recoverable plaintext platform credentials by deployment policy. RAG vector search may require pgvector. Treat downloader, auth, publishing, LLM tools, URL fetching, and secret storage as security-sensitive. Document new env vars and keep tests offline with bounded tool/fetch budgets.
