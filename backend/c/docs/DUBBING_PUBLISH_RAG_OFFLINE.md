# C 配音、词法 RAG 和发布回执隔离验收（2026-12-29）

基准为 `af8cf7ec` 加共享工作树，不是该提交单独构建的结果。这里只验证迁移子集，不改变生产服务、数据库、账号或队列归属。**不得与 Rust Worker 在同一队列混跑。**

## 同一任务的双成片

[常驻媒体联验](../tests/native_media_pipeline.py) 在启用和关闭 `--dubbing` 时均通过。由 C API 受理一次，常驻下载、字幕、渲染和配音进程通过临时 PG18 交接。测试使用模拟下载、Whisper、翻译及 YouDub，真实 FFmpeg/FFprobe 与 CPU 渲染，无 Rust Worker。17 个更高优先级且不支持的任务均未扣次数。

1. 在本地、无网关、非 Echo、明确关闭自动发布的受支持中文翻译路径上，字幕结算在同一事务派发 Render 和独立的 YouDub 操作。历史复用和快照分支不放宽。
2. `dubbing-worker` 为常驻消费进程，并非 GPU 模型常驻。需要隔离的绝对规范目录 `VIDEOROLL_V2_YOUDUB_RUNTIME`、`VIDEOROLL_V2_YOUDUB_PYTHON`、`VIDEOROLL_V2_YOUDUB_BRIDGE`，引擎限按需 VoxCPM2。指定范围可用 `dubbing-tick TASK_ID WORKFLOW_ID`。禁配音或静音的普通无历史记录操作可原子写入 `skipped`，不启动模型。
3. [主译文时间轴](../src/services/dubbing_timeline.c) 验证注册摘要和视频指纹，去除副文本。首次交接固定 mixed、voice、aligned 三份摘要，退还尝试次数。进程重启后只查状态，不重新创建模型作业。旧记录仅在完全没有新凭据时走兼容逻辑。
4. P1 完成后复用视频流，更换音轨，按配置输出 MP4 或带软字幕的 MKV。比对 P1/P2 视频包哈希一致，解码音频不同。成功时仅一个 Publish 待办；重复 API 请求复用原任务。
5. 普通和带配音两条路径使用同一任务继续经过 `publish-worker`。明确关闭自动发布时，原子写入 Publish 跳过回执，再结算 Cleanup 跳过。六个阶段各成功一次，任务保持 `rendered`，不创建投稿记录，不删除原有成片。该结果不代表已验证生产自动发布或物理清理。角色开关见[角色清单](ROLE_PREFLIGHT.md)。

[事务故障测试](../tests/dubbing_parallel.py) 验证 Render 入队被拒时两条操作与配置一并回滚，重试复用 ASR 检查点。换入另一段有效音频会撤回成片登记及新文件；还原后独立结算，不推进或终止 P1。另验 SIGTERM 和静音/禁用回执。

## 同一任务的合成 P1

[本地媒体投稿联验](../tests/native_media_publish_fixture.py) 由 C API 创建唯一的 `local/own` 任务。第一处夹具装载合成 `video_raw` 和本地 Download 待办（本地 TaskCreate 不自动入队）；真实 C 常驻进程复用输入，完成字幕、CPU Render 和配音跳过。第二处夹具把已租约的直接 P1 账本和产物引用接到同一个工作流与 Publish 待办，不改任务来源或授权。这两处不证明上传 API 或自动投稿入队。

仅测试版桥把已注册成片按字节上传到回环平台，核对摘要和大小。普通桥不发请求；模拟确认同时结算任务、Publish、发布回执与事件，仅入队一个 Cleanup；重启不重传，所有资产、存储对象、引用和文件摘要保持不变。无真实投稿、账号验证或 Cleanup 执行。

[独立协议故障回归](../tests/publish_bili_native_fixture.py) 在模拟平台返回成功之后、事务最后更新工作流游标时注入约束错误：回执、成功事件和 Cleanup 入队全部回滚。发送前持久化的提交标记仍在；移除故障后重启也不会重新发送，需核验外部结果。该故障用例使用独立合成字节，不是同一任务成片用例。

## 对照和边界

| 范围 | 通过的隔离证据 | 尚未覆盖 |
| --- | --- | --- |
| 调度与恢复 | [配音 Worker](../tests/dubbing_worker/isolated.py) 8 组；[结算](../tests/dubbing_local_finish.py) 17 例；[耗尽](../tests/dubbing_exhausted.py) 27 例；[跳过](../tests/dubbing_skip.py) 40 例。与 Rust 共享渲染槽语义，`VIDEOROLL_V2_RENDER_SLOTS` 默认 1、范围 1–6，音频积压上限 `max(4, 2 × 槽数)`；满 4 时拒绝新推理，降至 3 后可领 | 实机引擎、Echo、GPU 释放、长短任务分配和多设备吞吐，发布后配音的完整入口 |
| 翻译与知识库 | [字幕执行](../tests/subtitle_external_tick.py) 24 组和 [RAG](../tests/rag_subtitle.py) 6 组。显式 OpenAI 翻译下按集合、任务及有效期检索至多 1500 行，比较 Rust/C 提示、排序、Unicode 预算、混合关键词、缺译修复和检查点；知识变更触发重算 | 向量重建、旧 RAG、研究工具及真实模型请求；不适用配置留在队列 |
| B 站 | [P2 恢复](../tests/bili_p2_recovery.py) 16 个历史、10 个本地配音凭据场景；P2 上传绑定已验证摘要的同一文件描述符。[合成 P1](../tests/publish_bili_native_fixture.sh) 跑真实上传/创建协议往返，覆盖确认、断流、无效回执、提交后失租和重启不重传 | 正式队列接线、平台/账号、封面字幕联验、本地 P2 正式入队与人工核验；合成 P1 桥不进入普通构建 |
| SAU | [恢复、单步、续代及进程替身](../tests/sau_publish_recovery.py) 8 + 9 + 3 + 8 组。进程前复核三账、租约、代际、登录与取消；进程退出不等于已发布，不确定不重投 | 真实浏览器、真实账号、进程树和正式消费者 |
| 混合批次 | [事务结算](../tests/publish_batch_settle_isolated.py) 验 3 种终态、18 种保留、并发重放和 Cleanup 入队失败回滚；仅可信且全成功时入队延期 Cleanup | 未接常驻；现有 B 站失败回执不足以安全结算；不执行物理清理 |
| 批次事件 | [接管](../tests/outbox_batch_adopt_isolated.py) 4 条接管、21 条保留；[完成通知](../tests/outbox_batch_finished_isolated.py) 4 条确认、3 个新回执、1 次通知；[常驻分发](../tests/outbox_dispatch_native_isolated.py) 覆盖有界分页、坏前缀、事务回滚、重复信封及公开进程重连 | 公开进程限 `native_pending` 的 `rust.publish.batch_finished`；不自动接管旧事件，不消费未知类型或 Cleanup |
| Cleanup | [隔离恢复](../tests/recovery_ownership_native_cleanup.py) 只释放合规独占 ASR WAV 的引用并延期；成片、共享引用、hold 和未知发布保留。故障覆盖竞争、事件和 COMMIT 回滚 | 测试函数只允许私有 DB；不 unlink，不是常驻 GC，没模拟服务端已提交但响应丢失 |

## 复跑

从仓库根使用无生产变量的隔离环境。需本机已有 `pgvector/pgvector:pg18`、可用 Docker、Linux 网络命名空间、FFmpeg、系统 C 依赖及用于差分的本地 Rust release。数据库由测试创建并销毁，部分使用网络隔离容器和 Unix 套接字，部分仅向环回地址映射临时端口。不得指向已有数据库。

```sh
set -eu
work=$(mktemp -d /tmp/vr-migration.XXXXXXXX)
export VIDEOROLL_RUST_TEST_BINARY="$PWD/rust/target/release/videoroll-v2"
export VIDEOROLL_C_TEST_BINARY="$work/build/backend/videoroll-c"
test -x "$VIDEOROLL_RUST_TEST_BINARY"
cmake -S backend/c/tests/dubbing_worker -B "$work/build" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DVR_WITH_ASR_PROVIDER_TESTS=ON -DVR_WITH_BILI_P2_WORKER_DRAFT=ON -DVR_WITH_SAU_PUBLISH_LIFECYCLE_DRAFT=ON
cmake --build "$work/build" -j2 --target videoroll-c dubbing_worker_test vr_bili_p2_worker_draft vr_sau_publish_lifecycle_draft
unshare --net python3 -B backend/c/tests/dubbing_worker/isolated.py "$work/build/dubbing_worker_test"
for suite in dubbing_timeline dubbing_local dubbing_local_finish dubbing_exhausted dubbing_skip dubbing_parallel rag_subtitle subtitle_external_tick native_media_pipeline outbox_batch_adopt_isolated outbox_batch_finished_isolated outbox_dispatch_native_isolated publish_batch_settle_isolated recovery_ownership_native_cleanup; do
  python3 -B "backend/c/tests/$suite.py"
done
python3 -B backend/c/tests/native_media_pipeline.py --dubbing
python3 -I -B backend/c/tests/role_preflight_offline.py
cmake -S backend/c/tests/sau_publish_recovery -B "$work/sau" -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build "$work/sau" -j2 --target sau_publish_fixture
"$work/build/backend/vr_sau_publish_lifecycle_draft"
for mode in "" --step --resume --process; do
  python3 -B backend/c/tests/sau_publish_recovery.py "$work/sau/sau_publish_fixture" $mode
done
unshare --net -- sh -ec 'ip link set lo up; python3 -B backend/c/tests/bili_p2_recovery.py "$1"' sh "$work/build/backend"
(cd backend/c && bash tests/publish_bili_native_fixture.sh "$work/build/backend")
(cd backend/c && bash tests/publish_bili_native_fixture.sh "$work/build/backend" --media)
```

[基线清单](../tools/build_baseline.py) 已纳入模拟桥。早期冻结清单 `d6776cd92577…` 用于草案和差分；`4bc010d230dc…` 在空目录关闭两项发布草案验证媒体子链。这不是零警告构建。公开的 Publish/Cleanup 安全跳过、批次完成通知分别有受限消费者，不等价于生产发布调度、批次恢复或清理。
