# B 站普通 HTTP 受理隔离验收

只运行普通 `videoroll-v2 api` 和 `videoroll-c api`，不运行 Worker 或调度器。只开启原生 B 站受理，关闭审核、SAU、混合发布、legacy 发布和清理写入。使用合成账号、FFmpeg 生成的无声 P1 成片及一次性 PostgreSQL 18（本地缓存镜像、真实迁移、Unix socket）。不读取生产配置，不请求平台。

从仓库根运行下列命令。`C_BIN`、`RUST_BIN` 和对应 SHA-256 指向预先核准的实际普通构建，不用测试驱动替代。需要本地缓存 `pgvector/pgvector:pg18`、`unshare`、`strace`、`ffmpeg`、Python 3 以及本地 Docker。

```sh
net=$(readlink /proc/self/ns/net); mnt=$(readlink /proc/self/ns/mnt)
unshare -mn --propagation private -- env -i PATH=/usr/bin:/bin LC_ALL=C \
  python3 -Bu backend/c/tests/bilibili_http_admission_differential.py \
  --parent-netns "$net" --parent-mntns "$mnt" \
  --c "${C_BIN:?}" --c-sha256 "${C_SHA256:?}" \
  --rust "${RUST_BIN:?}" --rust-sha256 "${RUST_SHA256:?}"
```

实测 C RelWithDebInfo 链接清单 `49593a3f0f29…`，二进制 SHA-256 `d2167086bac565dcc1cfdd533b573765230ad1649b4d0e851e0951ca30cc6fb0`；本地 Rust release 二进制 SHA-256 `f83b39ce57ca59539dc679286255651eb146e7a1eb5fdd4c7828deefb968f12e`。此结果绑定这些二进制，不是当前共享工作树的全量冻结证明。

| 检查 | 实测 |
| --- | --- |
| `POST /api/v1/tasks/{id}/actions/publish` 首次受理、换实现重发 | Rust→C、C→Rust 都返回原 job ID；首次读到 HTTP 200 响应头后主动丢弃回执正文，停掉原 API 后才起另一 API。 |
| 既有 `unknown` | SQL 在已受理的合成任务上标记 `unknown`；两种 API 分别返回原 job ID 和原 response，完整账本不变。 |
| 两种明确回滚 | 晚插入拒绝和延迟约束在 COMMIT 拒绝，两个实现均返回 500、完整账本不变。解除故障后换实现提交，仅留一套新账本。 |
| 八路混合并发 | 四路 Rust、四路 C；一次实测六个相同回执，两路 C 因在途限制返回 `503 task publishing or review service busy`。请求结束后只重发明确的 busy 请求，两路均拿到同一回执，账本不改写。 |

每次首次成功只增加一个批次、工作流、Publish stage、发布回执及 Python 侧防重预留。预留的 lease 不代表消费领取：尝试计数为零，均无启动证据，无外部 ID、Outbox 或媒体改动。进程跟踪核验每个 API 仅初始 `execve`，只连接临时 PostgreSQL socket（允许确认不存在的 NSS socket）。

不模拟 COMMIT 成功但确认丢失，也不运行 `unknown` 隔离器、发布消费、真实上传或 systemd 停领。并发 `503` 是此切片观察到的 C 背压，不等价于 Rust 的 HTTP 容量规格；不可据此放行生产切换。
