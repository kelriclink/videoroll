# V1 设置写入与回读（2026-12-30）

[审计清单](RUST_C_API_AUDIT_20261228.tsv)第 43–44、84–85、98–101、189–190、284–285 行：YouTube、存储、翻译（浏览器与独立字幕）各 GET/PUT，配音 GET 与 batch、moss-batch、provider 三项 PUT。共 12 个入口，48 对请求。未改生成清单。

[脚本](../tests/settings_roundtrip.py)通过[夹具](../tests/paired_behavior.py)将迁移后的合成库克隆为两份。要求本地缓存 `pgvector/pgvector:pg18`、Docker、可写 `/run`、unshare、ip、strace；API 仅有 loopback，PG 仅走私有 socket。每次比较 HTTP 状态、媒体类型、JSON（整值浮点数与同值整数等价，布尔值不同）、app_settings 值与版本、配音控制文件，以及 outbox_events、vr2_jobs、operation_inbox、subtitle_jobs、dubbing_jobs 零行。退出校验进程与连接，销毁临时容器。

```sh
sh backend/c/tools/build-backend.sh "$BUILD"
python3 -B backend/c/tests/settings_roundtrip.py --rust "$RUST_BIN" --c "$BUILD/videoroll-c"
```

- 每个入口检查缺鉴权；写入检查类型或值错误、成功与回读。存储 TTL 截断至 0/3650，null 不写；翻译开启写开关，批大小上限 50，更新保留版本 1；两种配音批大小 0 拒绝、32 接受，当前 provider 幂等，未装 MOSS 返回 409。
- [YouTube](../../../rust/src/youtube_settings_v1.rs#L412) 用外部事务持有相同 advisory lock，在 pg_locks 观察 PUT 等待后提交并发修改，断言两处字段保留且版本到 3。V1 并未使用 [通用 CAS](../../../rust/src/settings.rs#L167)：陈旧 expected_version 在 storage 被忽略，在 YouTube 是未知字段 400，不应虚构 409。
- 复现并修正 [C](../src/services/settings_youtube.c#L1269) 未知字段只报 key、13 字段未优先报数量错误。超长或含 NUL 的键仍保留有限错误文本，未覆盖重复键。C 在公共可写祖先下拒绝配音写入而 Rust 接受，保留 C 信任目录限制；验收使用私有目录。未装真实模型、未切换驻留引擎、未测试 cookie 凭据与外部下载。
