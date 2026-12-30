# 合并后 HTTP 读接口差分（2026-12-30）

以[静态审计表](RUST_C_API_AUDIT_20261228.tsv)的行号索引下列主测入口。只记录本次运行的行为，不修改历史分类。用例数不是路由数，不代表任何入口已经完整验收。

| 审计行 | 配对测试 | 本次验证范围 |
| --- | --- | --- |
| 29 | [任务字幕历史](../tests/task_subtitle_jobs_limit_differential.py) | 54 条混合历史，默认 50，时间和 ID 倒序，同 ID 去重，长补零、越界和重复参数；独立字幕服务不提供此入口。 |
| 153–155、261、276–277 | [作业详情、质量和翻译上下文](../tests/subtitle_job_get_differential.py) | 浏览器、独立服务各 65 组。作业 ID 冲突时取旧作业；相同创建时间的质量读取选最新 ID 的原生回执，翻译上下文仍选旧作业。核对产物白名单、六种合法 UUID 拼写、缺失记录、鉴权和非法 ID。报告只测无产物场景。 |
| 202–203、234–235 | [Agent 列表和详情](../tests/SUBTITLE_AGENT_RUN_QUERY.md) | 两个角色各 101 组。核对查询类型、递归、事件补全、时间精度、摘要、非法 UUID 诊断及合法拼写。 |
| 178、263 | [知识条目](../tests/knowledge_canonical_get_differential.py) | 122 组规范 GET，含 48 组分页错误。只覆盖该脚本定义的查询、精度和筛选范围。 |
| 129、290 | [YouTube 来源列表](ROUTES_CONTRACT_YOUTUBE.md) | 76 组匹配（含健康探针和拒绝对照），另 8 组 Rust 404、C 200。严格模式必须失败，仍阻断切换。 |

## 原因与边界

- Rust 对非法字幕作业 ID 返回纯文本 400；质量与上下文的非法任务 ID 在浏览器先被白名单拒绝（JSON 404），在独立服务则是纯文本 400。原 C 的 400 是 JSON。修正仅作用于 GET；不改变作业创建、报告写入或调度。
- 任务列表测试须给临时角色 `app_settings`、`publish_jobs` 的 SELECT 权限，因 Rust `read_visible_task` 同时读取标题和上传状态。缺这两项权限时，Rust 返回 500 而 C 仍可读列表；不能将该测试配置错误当成正常响应。
- 使用隔离网络命名空间、临时 PG18 容器、全套迁移和合成数据。各组核对相关表的前后快照，跟踪进程执行和连接目标。除知识条目沿用原有私库角色外，应用均使用仅授予测试所需 SELECT 的临时角色。不能证明真实权限、并发写入、真实历史库或第一跳代理下的行为。未开启任何队列消费者。

## 复验

需要本地 Docker、已缓存 `pgvector/pgvector:pg18`、`ip`、`strace` 和网络/挂载命名空间权限。指定本地两个实际程序的绝对路径，不提供数据库地址。项目根执行：

```sh
set -eu
tests=backend/c/tests
for test in subtitle_job_get task_subtitle_jobs_limit subtitle_agent_runs youtube_gateway_get; do
    /usr/bin/python3 -B "$tests/${test}_differential.py" --rust "$RUST_BIN" --c "$C_BIN"
done
parent=$(readlink /proc/self/ns/net)
env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin unshare -mn --propagation private /usr/bin/python3 -B \
    "$tests/knowledge_canonical_get_differential.py" --fixture-netns --parent-netns "$parent" \
    --rust "$RUST_BIN" --rust-sha256 "$(sha256sum "$RUST_BIN" | cut -d' ' -f1)" \
    --c "$C_BIN" --c-sha256 "$(sha256sum "$C_BIN" | cut -d' ' -f1)"
# 独立验收门槛：当前预期退出 1，不要忽略该退出码。
/usr/bin/python3 -B "$tests/youtube_gateway_get_differential.py" \
    --rust "$RUST_BIN" --c "$C_BIN" --require-raw-path-fidelity
```

本次实测二进制 SHA-256：C `3b9351f2c3a68842e2c7d40a95ad1486cf44b3121ec21134d6abb1604c2aea0c`，Rust `6556e079a833b8767f92af5d961aac0a3b88e2d47d6ef87510bed41ec84d0f7e`。
