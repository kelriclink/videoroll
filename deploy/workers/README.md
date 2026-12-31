# C Worker：单机审计、切换与恢复

适用 `/opt/videoroll`、Docker 容器 `postgres`（库和用户均为 `videoroll`）、本地存储和 GPU。从仓库根目录执行。先完成 [C 发布门禁](../c/README.md)中的构建与预检。

**安装、启动、开机自启、解除全局暂停、允许投稿分别审批。** 未获变更批准只做离线测试与获准的只读检查，不为试跑解除暂停。

## 1. 检查角色与环境

```sh
python3 -B deploy/workers/test.py  # 模拟 systemctl 和 Docker，不连接实际服务
deploy/workers/workerctl verify
deploy/workers/workerctl status  # 缺任一消费者返回 1；HTTP 全绿也不能替代
for script in audit collation; do
  docker exec -i postgres psql -X -U videoroll -d videoroll < "deploy/workers/$script.sql" || exit 1
done
```

[workerctl](workerctl) 的 `verify` 调用 `systemd-analyze verify`；`status` 的退出码只取决于五个消费者，不代表 HTTP 服务或数据库正常。每个 `videoroll-c-<角色>-worker.service` 直接执行 `videoroll-c <角色>-worker`，每进程一槽。

启动前检查实际挂载卷、读写权限、空间、网络、Docker、数据库查询、API 与所需 HTTP 服务。`RequiresMountsFor` 不能防止写入错误卷，`After` 只排序，不拉起依赖。不要为本地路径启动旧 Worker。

| 角色 | 运行条件及边界 |
|---|---|
| download | 本地下载器、ffmpeg、出站；排在 youtube-ingest、egress 之后，前者只提供 HTTP |
| subtitle | 排在 subtitle-service 后；须安装同版 `/opt/videoroll/bin/preflight.py`，启动前执行；本地 ASR、模型、翻译供应商和设备均须实测 |
| render | 本地 ffmpeg、字体、AV1 编码器、Intel 渲染节点；不默认切远端 |
| dubbing | 单元默认 `VIDEOROLL_V2_C_DUBBING_SKIP_ONLY=true`，只跳过明确无需配音的作业；确认后端未设或为 `youdub`。实际配音需独立 YouDub 环境及显式设为 `false` |
| publish | 排在 bilibili-publisher、social-publisher、egress 后；默认仅 skip，不是社媒或 B 站真实投稿、对账或 outbox 消费者 |

核对新二进制、迁移与同版预检工具，不能以旧二进制的进程存活代替准入。以 videoroll 用户验证
`video/render`、`/dev/dri/renderD128`、NVIDIA、模型、工作目录。环境按 `config/rust.env`、可选
`config/<角色>-worker.env` 顺序加载（root 管理，0600，EnvironmentFile 覆盖 Environment）。
本机方案要求 `VIDEOROLL_V2_STANDALONE=true`、`VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=true`，关闭远程渲染、Worker gateway 和 Index-Echo。核实数据库与审计目标相同，共享环境不得夹带执行开关，尤其防止覆盖配音保护。检查 PID 时在 **API** 配置
`VIDEOROLL_C_WORKER_PID_ROOT=/run`；五个 unit 写 `/run/%N/pid`。PID 存活不等同于领取或处理成功。

## 2. 在暂停状态审计

1. 保持全局暂停；确认旧 Rust、模板 Worker、定时器、其他主机和新常驻消费者都不会领取。备份数据库及工作目录，记录代次、操作键、双租约与用量。[只读审计](audit.sql)仅列出租约缺失或到期的运行中字幕任务及处于 `publish/unknown` 的工作流，**`HOLD` 不会锁定或隔离记录**。另查各阶段全部 pending 和到期运行记录。
2. 按每条审计行用 `python3 deploy/workers/checkpoints.py /DATA/videoroll/data/storage/objects TASK_UUID JOB_UUID`，注意这里不是 workflow UUID。只统计非空候选文件，缺目录、空文件、其他文件均需人工检查。核对原视频/音频 SHA、segments、ASR 窗口范围及指纹、翻译批次/partial/context、agent checkpoint 和已生成字幕。核清供应商请求、费用、活动进程、GPU、存储及其他租约；无用量事件不保证未计费。不能因 `asr_done`、文件存在或 `resume=false` 断定可复用。
3. `REVIEW_CHECKPOINTS_AND_RUNTIME` 仅表示保守的历史配置初筛通过。legacy 会继承当前全局设置；比对原请求与当前 ASR 引擎/模型/设备、语言、翻译模型和摘要/RAG、发布及配音策略。用相同构建在隔离副本、复制的存储和无生产出站权限环境验证 C 准入与检查点兼容；不兼容或剩最后一次机会先 HOLD。不要改 `vr2_jobs`、清 token、重置 attempts 或直接写 pending。
4. 对 `publish/unknown` 逐条按代次、活跃批次、操作键、账号、上传时间和内容指纹比对平台后台及回执，检查历史批次、P2 和社媒。缺少 `publish_jobs` 或 aid/BVID 不代表未投。已投用已验证的对账流程补回执；确定未投也须人工批准单次处理。证据不足保留 unknown 和关联 dubbing，不重跑流水线，不批量对账。

### 单条字幕恢复（另行批准）

隔离其他入口和所有常驻消费者，关闭自动投稿并检查工作流覆盖，保持发布、配音停用。复查审计快照未变，再开受控解暂停窗口。以下 [CLI](../../backend/c/src/main.c) **都会写库**，仅以相同 `videoroll` 环境执行获批的一条，由 C 重新领取并校验租约。这里用 **工作流 UUID**，不是检查点盘点用的作业 UUID。

- 优先执行报告给出的 `videoroll-c subtitle-snapshot-tick TASK_UUID WORKFLOW_UUID`，检查返回 `settled` 或 `idle`。
- 仅在无可结算快照、运行时及费用已确认后，考虑 `videoroll-c subtitle-tick TASK_UUID WORKFLOW_UUID`。它可能启动识别或翻译；若缺少所需常驻推理运行时，不执行。
- 单次结束立即重新暂停，即使报错也不循环重试。`idle` 不代表成功，`worked` 也可能是延期或失败。复查 `workflow_events`、双账本、尝试次数、产物与用量。

## 3. 经批准逐角色切换

先备份已有单元、覆盖配置和自启状态，取消旧消费者自启并排除重复运行。`start`、`enable` 仅检查 `workflow.global_pause.paused` 明确为布尔值 `true`，以及本机 `videoroll-rust-worker`、`videoroll@render-worker`、`videoroll@dubbing-workflow-worker` 均为 `inactive` 或 `failed`。不覆盖其他主机、直接调用 systemctl、重启或并发修改。**暂停不等于数据库只读**：启动即可触发维护或回收。未决项未隔离前，不启动能接触它们的角色。

```sh
sudo deploy/workers/workerctl install  # 仅复制五个单元 + daemon-reload
# 示例：仅在该角色所有可领取任务都已审核后执行
sudo deploy/workers/workerctl start download --reviewed
sudo deploy/workers/workerctl enable download --reviewed  # 独立可选；下次启动无需再次确认
```

按 download → subtitle → render → dubbing → publish 分角色验证日志、PID、失败重启和 DB 连通性。不启用未审核角色。
全量恢复前解决或通过受支持的工作流控制隔离所有 HOLD，确认自动投稿关闭、真实发布开关关闭；由负责人在管理端解除全局暂停，观察领取、心跳、完成事件和资源。

**异常回退**：先重新暂停，核实在途外部副作用，逆序逐角色执行以下命令。确认各进程退出、租约安全释放后再恢复旧版，勿并行切回 Rust。

```sh
sudo deploy/workers/workerctl stop download
sudo deploy/workers/workerctl disable download
```

### 真实投稿（另行批准）

真实 B 站投稿须单独审批：确认 unknown 已对账、账号和平台配置已验证，停止 publish，在其角色环境显式设置
`VIDEOROLL_V2_ENABLE_NATIVE_BILIBILI=true`、`VIDEOROLL_V2_C_BILIBILI_WORKER=true`，
并在受审 systemd drop-in 的 `[Service]` 用空 `UnsetEnvironment=` 重置后重新列出
`UnsetEnvironment=VIDEOROLL_V2_C_BILIBILI_SUBTITLE_WORKER VIDEOROLL_V2_C_BILIBILI_P2_WORKER`，
再 daemon-reload 并在暂停下重新启动，核实[启动日志](../../backend/c/src/app/background_worker.c)为 `subtitles=0 p2=0 direct=1`。恢复自动投稿需再次确认。撤回时暂停并停止 publish，恢复原环境及[单元](../systemd/videoroll-c-publish-worker.service)的三项屏蔽，重载后确认 `skip=1 subtitles=0 p2=0 direct=0`。

## 4. PostgreSQL 排序规则维护（独立窗口）

`collation.sql` 列出版本、默认排序键和表达式/部分索引等保守候选（不是损坏证明）。重点对比字典归一化唯一键、翻译记忆排序和文本游标分页：在副本对照顺序扫描+显式排序与索引扫描（含多语言、大小写、重音、同键 ID 边界），检查唯一性、约束、分区、物化视图和显式 collation。固定 PG 镜像和所有副本 locale，预演恢复，确认空间/WAL/复制延迟预算。

批准停机、验证备份可恢复后，停 API、服务与消费者，阻断其他客户端重连。仅在 `videoroll` 可写主库、版本确实不匹配且无其他客户端时，以有权重建所有对象的 DBA 运行[离线脚本](reindex.sql)（示例用户须具备该权限）：

```sh
docker exec -i postgres psql -X -U videoroll -d videoroll -v approved=videoroll-offline-backup-verified < deploy/workers/reindex.sql
```

脚本不自动刷新版本。核对完整重建日志、跳过/无效索引、统计信息、约束和上述查询结果；失败可能已部分提交，保持停机，解决冲突后重建或恢复备份及原镜像。处理其他受影响对象与命名排序规则后，才单独执行 `ALTER DATABASE videoroll REFRESH COLLATION VERSION;`，重连重跑审计并验证分页，再分批恢复服务。版本刷新本身不修复任何索引。
