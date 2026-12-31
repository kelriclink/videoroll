---
name: videoroll
description: Collect and deduplicate authorized YouTube video URLs and submit them to VideoRoll's remote auto-ingest API when the user requests submission.
---

# VideoRoll 外部提交

本技能只提交已获授权的 YouTube 视频，不管理平台账号，不更改服务端策略。若用户只要求查找链接，返回列表，不提交。

## 提交前

1. 从本技能目录的 `local.env` 读取配置，不执行配置中的命令。缺少配置时请用户参考 `local.env.example` 在本机填写。确认 `VIDEOROLL_REMOTE_URL` 是用户信任的完整 HTTPS 接口地址，通常以 `/api/remote/auto/youtube` 结尾。令牌只能来自 `VIDEOROLL_REMOTE_TOKEN`，不得放入 URL、提示词、日志或报告。
2. 核实 `VIDEOROLL_SOURCE_LICENSE` 与视频授权相符（`own`、`authorized` 或符合条款的 `cc`）。`VIDEOROLL_PROOF_URL` 可留空。来源或授权不明时停止并询问，不自动声明已获授权。
3. 这是自动流水线，不是收藏夹。默认明确发送 `auto_publish: false`，同时确认服务端已禁用自动投稿：Rust 远程入口仍按服务端策略处理。无法确认且用户未授权外发时不要提交。只有用户明确批准该批视频自动外发且本地开关为 `true` 时才发送 `true`。

## 请求与重试

- 提取单个视频的 11 位 ID，保留大小写、`-` 和 `_`，转为 `https://www.youtube.com/watch?v=VIDEO_ID`，按 ID 去重。忽略播放列表、频道及非视频链接，不绕过访问限制。
- 每条视频单独发送 HTTPS `POST`。使用 `Authorization: Bearer <token>`、`Content-Type: application/json` 和 `Idempotency-Key: <uuid>`。不要跟随跨站重定向。每个逻辑请求生成一次 UUID，并保存它与请求体的对应关系，重试时原样复用。
- JSON 只包含 `url`、`license`、可选的 `proof_url` 和布尔值 `auto_publish`。不要将 `"false"` 字符串当成布尔值，空证明链接直接省略。
- `200` 表示受理，`deduped: true` 表示已有视频，不再提交。`401/403` 停止整批并请用户检查凭据。`409` 先核对请求是否冲突或仍在处理。`429`、超时或 `5xx` 先查是否已受理，有限退避后只用原键重试。不要用换键绕过冲突。

逐条报告标准链接、HTTP 状态、`task_id`、`pipeline_job_id`（如有）和 `deduped`，将失败与结果未明分开。不要把受理报告为已完成下载或投稿。
