# Bilibili 自动 P2 补入队（一次）

带后端库的 C 程序可显式执行 `bili-auto-append-tick`。只在原 `operation_inbox`
发布行设置首次 `queued` 和配音视频引用，不上传、不发请求、不改 `publish_jobs`，
也不接管 stale、字幕续传、失败重试或历史稿件。**入队不是预演**：共享此数据库的
其他发布 worker 可以消费这条意图。无需且不应向本命令提供平台凭据。

## 准入条件和限制

- 新开关 `VIDEOROLL_C_ENABLE_BILI_AUTO_APPEND=true`（默认关）与
  `VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI=true` 都必须是小写 `true`。同时要求现有
  `app_settings` 的 `publish.platforms` 显式设置 JSON 布尔 `bilibili: true`；缺项也不准入。
  其余使用标准 `DATABASE_URL`、`VIDEOROLL_V2_STORAGE_ROOT` 与
  `VIDEOROLL_V2_INTERNAL_TOKEN` 配置。存储根须是受信任的本地不可变成片目录树。
- 只对已发布的 Rust 任务、成功工作流的显式 `post_publish_auto_append: true`
  和同任务 `post_publish_p2` 处理。要求成功、确认、单分 P 的原生发布回执，
  且 BVID、正数 AID 与已发布 B 站任务一致。支持同一工作流和后补配音工作流。
- 仅支持原生 YouDub。其 Rust 成功回执通常没有 `quality_review`，质量门按
  `media/dubbing.rs::p2_quality_allowed` 区分引擎；在此基础上还须有确定的
  `engine=youdub`、匹配工作流的 YouDub UUIDv5、成功模型记录、成片安装回执，
  有 `quality_review` 则必须是 `passed`。跳过标记、并行 Echo、未知引擎、旧版缺证
  一律不入队。Index-Echo 需要重新读取当前字幕、计算并回写质量结果，本命令
  **不支持**，即使已有 `passed` 也不使用；不调用合成质量诊断工具。
- 核对同任务最新 `video_raw` 和非空 `subtitle_srt` 的键与命名空间；不对输入素材
  重新打分或哈希。成片限定 `v2/dubbing/<task>/<dub>.mp4` 或 `.mkv`。核对
  `video_dubbed`、live 对象、回执的键/大小/SHA-256，锁外安全打开并校验实际字节，
  保留描述符，提交前复查同一文件。拒绝符号链接、多重硬链接、零字节、超过 16 GiB
  或哈希超过约 120 秒的文件；不启动解码器。P1 回执最多 64 KiB，原始标题 1024 字节、
  前缀各 128 字节，按 Rust 新旧策略生成不超过 80 个 Unicode 码点的标题。
- 每次至多 20 条，按配音更新时间与 ID 排序。单条各自事务，以任务行锁、与 Rust
  兼容的 AID advisory 事务锁、独立 READ COMMITTED 快照及资源行锁重新核实；原生和
  历史意图任一状态均占用 AID。仅写无旧证据的 P1，插入 `native_bilibili_p2/p2_video`
  引用并核验操作行。失败回滚；提交/回滚不确定立即停止，不自动重放。

退出码 `2` 为开关或配置问题，`1` 为数据库/写入失败或事务未确认，`0` 为本轮正常结束。
`queued` 只计提交确认项，`held` 只计初筛后的证据缺失、过期、冲突等跳过项，
`failed` 只计已回滚的失败项；SQL 初筛排除的行不计入。若前 20 条持续缺文件等，
应核查资源或交由原有流程处理，本命令不通过更新成功回执来轮换候选。

## 离线验收

从 `backend/c` 运行；需要本地缓存的 `pgvector/pgvector:pg18`、本地 Docker socket、
`unshare -n`、`ip`、编译器及现有 C 依赖。`TMPDIR` 需为本地 Docker 可见的短目录。
脚本只挂载新建临时子目录，禁拉取、无容器网络、无映射端口，应用全部 Rust 迁移。

```sh
TMPDIR=/opt/videoroll unshare -n python3 -B tests/bili_auto_append/tick.py \
  --parent-netns "$(readlink /proc/self/ns/net)"
# 可追加 --c /path/to/backend，改用已集成的真实 CLI；不传时独立编译入口。
```

样本为合成字节和模拟回执；涵盖双标题、开关、回执与资源拒绝、并发与 GC、
跨任务同 AID、引用错误回滚、提交故障停机、20+1 分批。不访问生产 DB、模型或平台。
