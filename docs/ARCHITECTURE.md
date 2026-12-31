# 系统架构与故障定位

排查一条任务时，先回答三个问题：**哪个入口受理了它？哪个进程负责下一步？哪条记录能证明结果已生效？** API 响应、工作流完成、文件可用和平台收稿分别有自己的证据。

## 1. 进程分工

```text
React 工作台 / 浏览器扩展 / 脚本
              │ HTTPS、WebSocket
              ▼
          同源网关 ───────────────→ ffplayout（播控）
              │
              ▼
        API 与内部 HTTP 服务
              │ 创建任务、写入操作、读取快照
              ▼
        PostgreSQL ←───────────┐
              │ 领取与续租     │ 事件、产物登记、回执
              ▼                │
        各阶段 Worker ─────────┘
              ├── 媒体存储、下载器、FFmpeg
              ├── 推理进程、翻译服务、配音引擎
              └── 平台接口、浏览器执行器
```

[C 程序入口](../backend/c/src/main.c)与 [Rust 后端](../rust/README.md)实现了不同范围的 API 和执行角色，使用兼容的 PostgreSQL 状态。库中 `runtime_owner='rust'`、`runtime_engine='rust-v2'` 等历史标识不能证明当前由 Rust 二进制执行。排查时核对实际启动命令、版本、配置、数据库与存储根目录。

| C 角色 | 职责 | 不代表什么 |
| --- | --- | --- |
| `videoroll-c api` | 浏览器和远程入口、查询、控制、实时连接 | 启动 API 不会自动启动阶段消费者 |
| `videoroll-c service NAME` | `youtube-ingest`、`subtitle-service`、`bilibili-publisher`、`social-publisher`、`egress-gateway` 等独立 HTTP 入口 | HTTP 服务不等于同名任务的执行器 |
| `download-worker`、`subtitle-worker`、`render-worker` | 下载、字幕处理、本地渲染或按配置派发 | 已派发不等于远程产物已回传或登记 |
| `dubbing-worker`、`publish-worker` | 分别处理配音与发布阶段 | [单机模板](../deploy/systemd/)默认只处理应跳过的配音和发布，不代表真实执行已启用 |
| 回执与投递角色 | 按事件类型处理远程渲染回执、发布批次与后续投递 | 五个基础单元不覆盖所有 outbox、清理和平台后续操作 |

同一队列只由指定的一套消费者负责。切换时先暂停接入，核清在途操作、租约和历史回执，再移交；不能靠同时启动新旧实现来补齐能力。具体顺序见 [C 切换](../deploy/c/README.md)或 [Rust 部署](../deploy/rust-native/README.md)。

## 2. 请求如何到达后端

以[原生 Nginx 模板](../deploy/rust-native/nginx.conf)为例，Web 监听回环 `13001`，应用上游为 `18080`。这些端口是配置示例，不是客户端应写死的外部地址。

| 浏览器路径 | 转发规则 |
| --- | --- |
| `/api/tasks` 等普通业务请求 | 映射到 `/api/v1/tasks` 等 V1 路由。已经带 `/api/v1/` 的路径保留原样。 |
| `/api/ws/events` | 升级 WebSocket，后端路径为 `/api/v1/ws/events`。保留浏览器可见的 Host 和端口。 |
| `/render-workers/v1/`、`/api/render-workers/v1/` | 使用专用协议路径，不再拼接 V1 前缀。 |
| `/playout/` 与指定播控资源 | 使用 ffplayout 上游；不要把所有 `/api/` 路径无条件转给业务 API。 |
| `/api/v2/` | 模板不向公网开放实验接口。 |

管理页面使用管理员会话；[远程提交](REMOTE_API.md)使用专用 Bearer Token 和幂等键。内部服务、渲染节点和远程桌面授权各有独立边界，不能互换凭据。外层 TLS 代理应覆盖不可信的转发头，不直接对外开放内部端口、数据库、推理进程或浏览器桌面。

## 3. 工作流、租约与副作用

以一条新视频为例：API 保存任务和本次运行，在当前阶段登记待执行操作。Worker 领取后持续续租，完成媒体处理，并在确认仍持有该操作时登记结果、写事件、安排后续阶段。一次任务可能有多次运行，**按任务 ID 取最新文件**不足以判断某次执行是否成功。

| 需要核实 | PostgreSQL 中的依据 |
| --- | --- |
| 业务对象与当前运行 | `tasks` 保存业务状态；`pipeline_runs` 保存工作流及代次。`vr2_workflows` 是兼容视图。 |
| 谁能执行、何时再试 | `operation_inbox` 保存操作键、状态、可领取时间、尝试次数与租约；`vr2_jobs` 是兼容视图。 |
| 发生过哪些状态变化 | `workflow_events` 中关联当前运行的事件；字幕另核对 `subtitle_jobs` 及其检查点。 |
| 使用了哪份媒体 | `assets`、`storage_objects` 和 `storage_object_refs` 记录业务资产、存储对象和使用关系。 |
| 是否真正发布 | `publish_batches` 和 `publish_jobs` 记录批次及各目标；`outbox_events` 记录后续投递。另需核对平台回执。 |

- **幂等有范围。** 接入幂等键用于重放同一请求，视频 ID 用于识别已有来源，`operation_key` 标识具体操作。换键不等于重跑，也不解除平台侧的不确定性。
- **旧结果不能覆盖新任务。** `generation` 区分代次；`lease_token` 和 `lease_until` 限制写入者及有效期。长任务依赖心跳；远程执行还要比对本次执行标识。租约过期并不能证明旧进程已经停止，更不能证明它没有上传过文件。
- **完成要按层判断。** `rendered` 只说明成片阶段，`succeeded` 可能包含按策略跳过的操作。事件已投递也不代表平台已收稿。发布处于 `unknown` 时，保留原批次，先按账号、时间、内容摘要及稿件标识对账。
- **文件和数据库需要一起恢复。** 工作目录的分窗结果、翻译断点和混音文件是中间状态。恢复前核对源摘要、模型与配置、代次、文件内容和引用。不要把仍在使用的媒体当作临时缓存，也不要只恢复数据库就开放消费。见[数据库恢复](../migrations/README.md)。

## 4. 页面为何会刷新或停住

客户端先读 REST 快照，再建立经过身份和 Origin 校验的 WebSocket。收到 `ready` 后发送当前需要的完整主题集合，例如：

```json
{"op":"set_subscriptions","topics":["tasks","queue"]}
```

支持 `tasks`、`queue`、`resources`、`agents`、`publishing` 和 `task:<uuid>`，单连接最多 32 个主题。C 实现通过 PostgreSQL `LISTEN videoroll_ui_commit_v1` 接收变化通知。心跳只能证明连接仍在；通知不是可回放的业务日志。重连后恢复订阅并重新拉取快照，收到 `resync_required` 时刷新对应主题的数据。

调试顺序：先比较 REST 数据与页面，再查网关升级、Host 端口、管理员会话和订阅，最后检查[数据库监听](../backend/c/src/http/realtime.c)、[事件协议](../backend/c/src/services/realtime_contract.c)与[前端连接管理](../src/web/src/lib/RealtimeProvider.tsx)。如果 REST 本身没有变化，转查消费者，不要持续刷新页面。

## 5. 从健康检查到业务验收

1. C `/health` 反映连接池状况；`/ready` 还检查业务表及关键字段。配置 `VIDEOROLL_C_WORKER_PID_ROOT=/run` 后，额外核对本机推理依赖及五个角色的 PID 和命令行。跨主机部署不能靠它判断远端进程。
2. 检查全局暂停、阶段消费者、到期时间、重试预算与资源等待。[任务详情](../backend/c/src/services/task_read.c)提供 `scheduling` 和经过过滤的 `render_metrics`。暂停限制后续处理，不会撤回已发向平台的请求。
3. 对照领取、心跳、完成事件和资产引用，再实际播放样片。按[隔离测试指南](../backend/c/tests/README.md)验证恢复和重复回执。切换或处理未知发布前使用 [Worker 运维手册](../deploy/workers/README.md)。

## 6. 依赖边界

- [数据库迁移](../rust/migrations/)供 Rust 和 C 的版本核对使用。向量检索可能需要 pgvector。不要把旧 Python 阶段的 Redis、Celery 或 Hatchet 当作当前队列恢复来源。
- [媒体桥接](../scripts/native/)连接独立模型环境；[YouDub 源码](../vendor/youdub_webui/)随仓库维护。模型、运行库和设备权限需单独准备，见[媒体指南](MEDIA.md)。
- `social-auto-upload` 是 [Git 子模块](../.gitmodules)，需要该浏览器引擎时用 `git submodule update --init --recursive -- social-auto-upload` 获取固定版本。[ffplayout](../services/ffplayout/UPSTREAM.md)在独立目录集成。升级这些组件时分别核对接口、配置、许可证和运行权限。
