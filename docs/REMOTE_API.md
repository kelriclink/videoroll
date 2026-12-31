# 远程 API：提交 YouTube 视频

用 `POST` 提交单个视频，VideoRoll 会创建任务并启动自动流水线。只想在浏览器右键提交？参见 [Chrome / Edge 扩展安装指南](../extensions/videoroll-youtube-submit/README.md)。

**提交前先核对自动投稿设置。** C 远程入口会把显式的 `auto_publish` 布尔值写入新工作流，省略或传 `null` 时沿用自动模式设置。Rust 远程入口校验该字段并计入幂等比较，但不把它传给工作流，仍使用服务端配置。需要人工审核时，请先在服务端关闭自动投稿，不能只依赖 `auto_publish: false`。

## 发送请求

在 Web 的“设置 → 远程 API”保存远程调用 Token，复制页面显示的完整地址。默认 Web 入口为 `POST /api/remote/auto/youtube`；代理前缀不同时以页面为准。旧 GET 接口返回 `410 Gone`。

建议用随机、无空格的 ASCII Token（设置允许 8–512 个字符，Bearer 上限 512 字节）。服务端不回显明文。只通过 HTTPS 的 `Authorization: Bearer <token>` 发送；管理员 Cookie、内部令牌和查询参数不能替代它。不要把 Token 放入网址、日志或截图。泄露时在设置页更换或清空，清空后将停用远程调用。

以下示例从环境变量 `VIDEOROLL_TOKEN` 读取凭据。替换站点和视频 ID，并为每次新提交生成一个唯一的 `Idempotency-Key`（1–255 字节，不含控制字符）。重试时保持原键和请求内容不变。

```bash
curl -X POST 'https://video.example.org/api/remote/auto/youtube' \
  -H "Authorization: Bearer ${VIDEOROLL_TOKEN:?请先设置远程调用 Token}" \
  -H 'Idempotency-Key: ingest-20260920-0001' \
  -H 'Content-Type: application/json' \
  --data '{"url":"https://www.youtube.com/watch?v=abcdef12345","license":"own","auto_publish":false}'
```

请求体为 JSON 对象，最大 **32 KiB**。只提交有权使用的内容。

| 字段 | 类型与约束 |
|---|---|
| `url` | 必填字符串。单个 YouTube 视频的 HTTP(S) 链接，不带账号密码。支持 `watch?v=`、`shorts/`、`live/`、`embed/` 和 `youtu.be/`；视频 ID 为 11 位英文字母、数字、`_` 或 `-`。 |
| `license` | 可选字符串。`own`（自有）、`authorized`（已授权，默认）、`cc` 或 `unknown`。默认值不代表已核验授权。 |
| `proof_url` | 可选字符串或 `null`。授权证明链接须为不含账号密码的 HTTP(S) URL，最多 2048 字节。证明链接会随新任务保存，不要附带密钥。 |
| `auto_publish` | 可选布尔值或 `null`。见上方 C 与 Rust 的差异；开启不保证投稿成功。 |

## 读取回执

成功返回 `200 OK`。例如：

```json
{
  "task_id": "7ef30eea-73ec-42ec-b912-719639e10070",
  "pipeline_job_id": "05726367-1ca3-4afa-8fc1-0e13a8c858d0",
  "deduped": false,
  "source_id": "abcdef12345"
}
```

- **新视频**：`source_id` 是 YouTube 视频 ID，`task_id` 是任务 ID，`pipeline_job_id` 是工作流 ID。受理不代表下载、处理或投稿已完成，请按任务 ID 查看进度。
- **视频去重**：即使换新键，同一视频已接入时也会返回原任务，`deduped: true`、`pipeline_job_id: null`。不会重启流水线或覆盖原任务设置。
- **请求重放**：同一 Token、同一键、相同请求已完成时，原样返回已保存的回执。因此重试仍可能看到 `deduped: false`，不代表又创建了一次任务。

## 失败与重试

PostgreSQL 的 `remote_api_requests` 按 Token 摘要和幂等键记录请求，比较补齐默认值后的请求摘要。改写 URL（即便指向同一个视频）或更改投稿开关都可能造成冲突。**24 小时是 `pending` 记录的并发计数租约，不是幂等键的过期时间。** 不要按天循环使用旧键。

| 状态或现象 | 处理方式 |
|---|---|
| `400` / `413` | 检查幂等键、JSON、字段类型和链接；请求体过大时缩减至 32 KiB 以内。 |
| `401` / `403` | `401` 检查 Bearer 凭据；`403` 请管理员确认已配置远程 Token。 |
| `409`，`different payload` | 原键已用于另一份内容。重试应恢复原请求；有意改变内容则使用新键。 |
| `409`，`already being processed` | 仍有待处理记录。稍后用原键重试；长时间不变时核查任务和请求记录，不要换键反复提交。 |
| `409`，`previously failed` | 该键已标记失败。先核查任务是否已创建，排除故障后确需重试再换新键。 |
| `429` | 退避后用原键重试。每个 Token 在滚动 1 分钟内最多新建 60 条记录，最多同时有 4 条租约有效的待处理记录；认证并发耗尽也会限流。 |
| 超时、断连或 `5xx` | 任务可能已创建但回执未保存。先查任务，再用原键和原请求有限次重试，勿直接换键。 |
