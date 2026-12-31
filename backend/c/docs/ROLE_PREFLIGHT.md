# 任务 19 子项：离线角色差异（af8cf7ec + 共享工作树）

项目根执行 `python3 -I -B backend/c/tests/role_preflight_offline.py`。要求 Python ≥3.9、系统 cc。只在唯一临时目录生成无后端库 CLI，合成环境；不执行部署脚本、不联网、不连库。34 条检查含六个独立 Worker 角色及指定批次单步的预期拒绝。缺后端库不是启动成功；`standalone-preflight` 同样需要完整构建。该脚本对 Rust、完整 C 预检仅静态核对关键字段和旧 handler 目录；数据库差分见下，不是部署许可。

## 角色映射

依据 deploy/rust-native/run-role.sh 与 systemd target；均为 127.0.0.1。C 命令取自 backend/c/src/main.c，需完整构建。变量下列省略 VIDEOROLL_V2_。

| Rust 角色 | 显式覆盖 | C 候选（不表示功能等价） |
|---|---|---|
| api | BIND 18080 | api，默认同端口 |
| bilibili-publisher | BIND 18082 | service bilibili-publisher |
| subtitle-service | BIND 18083 | service subtitle-service |
| youtube-ingest | BIND 18084 | service youtube-ingest |
| egress | EGRESS_BIND 18086 | service egress-gateway，两端裸默认 8020，不依赖 DB |
| sau | SAU_BIND 18087 | service social-publisher，拒绝 Rust 原生检查、登录、发布、旧 broker 开关 |
| worker | 无 HTTP | 无总入口；见下表 |

中间三个普通内部服务须显式绑定 TCP 回环（容器例外）；C 可选互斥 HTTP_SOCKET。C service desktop-authorizer 另需专用 socket 与非 root 代理 UID，不在该 target。通用配置对照 rust/src/config.rs 与 C src/app/config.c：DATABASE_URL、STORAGE_ROOT、INTERNAL_TOKEN（≥32 字节）；WORKERS 默认 2、范围 1–32（示例 7），轮询 3 秒、租约 180 秒，安全 cookie 默认开。C 媒体进程每进程一个槽，不按 WORKERS 自动复制；四者拒绝 gateway、Index-Echo，下载/字幕/配音还拒绝远程渲染。

## 唯一消费者边界（参考拓扑，不是现场运行清单）

依据 rust/src/main.rs 的 Worker 分支、executor.rs、outbox_dispatcher.rs 及 C src/app/download_worker.c。下表以 Rust 为唯一保留方；功能未开即停止消费，不能自动转交。Rust worker 同时负责多队列，不能为补缺与 C 同库混跑。

| 工作 | 保留方 | C 差异 |
|---|---|---|
| vr2_jobs download / subtitle / render | worker | 分别 download-worker / subtitle-worker / render-worker；远程派发不等于远端执行 |
| vr2_jobs dubbing | worker | [dubbing-worker](DUBBING_PUBLISH_RAG_OFFLINE.md) 仅支持受限本地 YouDub 并行和普通跳过分支；不等价于接管配音队列 |
| vr2_jobs publish / cleanup | worker | `publish-worker` 仅结算明确关闭自动发布的普通任务和对应 Cleanup 跳过；不上平台、不删文件 |
| Home / 订阅扫描 | worker | 后者受 SOURCE_SCANNER 控制；HTTP ingest 不代替扫描 |
| B站字幕、合集、P2 发布、活动刷新 | worker（功能门控） | 非 HTTP publisher 职责；historical-p2-reconcile-tick 仅旧意图对账 |
| 历史 P2 渲染 | worker | historical-p2-tick 单次，非发布 |
| batch/cleanup、render 事件 | worker 的 outbox_dispatcher | `outbox-worker` 只认 `native_pending` 的 `rust.publish.batch_finished`；不接管旧事件，不投递 Cleanup 或 render |
| 社交派发与回执 / 原生 SAU 浏览器队列 | 前者 worker，后者 sau 内 checker 循环 | 通用预检要求的原生发布+检查开关恰被 C SAU 拒绝，不能照搬 |
| 重启恢复、过期/暂停/耗尽/翻译、发布超时及存储回收 | worker | worker-reboot-recovery-tick 与 worker-maintenance-tick 分开单次；不覆盖全部周期清理 |

## 隔离启动门禁

下面是测试角色开关，不是 systemd 或生产配置。两个新角色都要求 `VIDEOROLL_V2_STANDALONE=true` 和 `VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=true`，再分别要求 `VIDEOROLL_V2_C_PUBLISH_SKIP_WORKER=true` 或 `VIDEOROLL_V2_C_OUTBOX_WORKER=true`。其中 Publish 先用工作流显式布尔值、再读 `subtitle.auto_profile`；仅明确 `false` 进入安全跳过路径，启用、畸形、历史、手工及待核验任务均不归此角色。`VIDEOROLL_V2_C_DUBBING_SKIP_ONLY=true` 让 `dubbing-worker` 不启动 YouDub，只处理符合条件的普通配音跳过，不回收耗尽尝试的配音任务。

[媒体链进程回归](../tests/native_media_pipeline.py) 覆盖双 Publish 进程、全局暂停、写事件失败时不留状态及解除故障后原子完成；[Outbox 进程回归](../tests/outbox_dispatch_native_isolated.py) 覆盖三道门禁、断开专用 DB 会话后重连、仅消费白名单及 SIGINT。两者均只用合成数据。

[字幕队列隔离回归](../tests/subtitle_queue_isolation.py) 使用独立 PG18 和常驻字幕进程。准入发现任务自身的渲染字段或字体比例无效时，不领取、不扣尝试次数，原子写入 `last_error` 和 `job.configuration_deferred` 事件，将该任务延期 60 秒并继续扫描；修正配置后可重试。共享配置或数据库错误仍沿原错误路径处理，不作为单个任务的配置错误吞掉。

### 指定混合批次结算（单步，不是 Worker）

完整构建的 `publish-batch-settle TASK_ID BATCH_ID` 要求两个带连字符的 UUID；以下四个变量都须为字面 `true`，门禁和参数检测在连接数据库前完成：

- `VIDEOROLL_V2_C_PUBLISH_BATCH_SETTLE`
- `VIDEOROLL_V2_STANDALONE`
- `VIDEOROLL_V2_NATIVE_OUTBOX_ONLY`
- `VIDEOROLL_V2_ENABLE_NATIVE_MIXED_PUBLISH`

锁等待上限 250 ms，事务内每条 SQL 上限 3 s。退出 0 加 `mixed publish batch settled: yes` 表示已确认提交；`no` 表示无写入（含不符合条件或已结算），不是发布成功。退出 2 表示参数、开关或配置错误；退出 1 未确认提交（含锁忙及连接失败），应先核对持久账本，不据此触发重投。命令不联系平台，只结算合格的原始 Rust-owned 混合批次及对应通知。全成功时仅登记延后至少 24 小时的 Cleanup 事件；不会执行。不要和旧混合批次处理器混跑，也不替代待核验流程。

[隔离结算回归](../tests/publish_batch_settle_isolated.py)覆盖三种终态、19 种保护、锁忙、并发、回滚和重放；真实 Outbox 确认一次通知及回执，重复信封不再次尝试。测试将 Cleanup 调到已到期仍未领取，合成成片、资产、对象和引用从结算前到 Outbox 停止均保持不变。只用合成数据及临时 PG18 私有 socket：

~~~sh
env -i PATH=/usr/bin:/bin LC_ALL=C VIDEOROLL_C_TEST_BINARY="${C_BUILD:?}/videoroll-c" \
  python3 -B backend/c/tests/publish_batch_settle_isolated.py
~~~

## 版本化部署模板的差异（不读取现场配置）

只对照仓库内的[环境示例](../../../deploy/rust-native/videoroll.env.example)、[角色入口](../../../deploy/rust-native/run-role.sh)、[systemd target](../../../deploy/rust-native/systemd/videoroll-rust.target) 和 [Worker 就绪依赖](../../../deploy/rust-native/systemd/videoroll-rust@worker.service.d/10-dependencies.conf)。示例不代表现场开关和动态数据库设置。没有可直接替换该 target 的 C 单元清单。

| 模板要求 | 替换前必须补验 |
|---|---|
| Worker 等待 API `/ready` 和五个内部服务 `/health`；Web 经原反代 | 对每个服务实测鉴权、可用性、超时与故障恢复；8 条非标准 YouTube 路由的 LWS 规范化差异仍阻止完全替换 |
| `WORKERS=7`，字幕/配音/渲染有单独并行槽；VAAPI 可配设备及附属组 | C 命令按进程启动，不能把 `WORKERS=7` 当作等价容量。固定队列归属和各角色副本数；实测 ASR、GPU 槽+设备访问、满载回退、远程组合与模型可用性 |
| 配置可选择 YouDub、Echo、本地模型、RAG，数据库还有动态 provider 与自动策略 | 用无凭据配置摘要和脱敏账本核对每个启用分支。当前隔离复验只证明模拟 Whisper/YouDub、CPU 渲染和词法证据，不证明现场模型、Echo 或向量匹配 |
| 模板默认关闭订阅扫描、B 站原生、SAU 原生；另有独立的破坏性维护开关 | 不能据模板假定现场也关闭。自动发布启用、真实订阅或清理时，没有等价 C 消费者不得下线原角色；禁止两边同时领同一队列 |
| Web 静态入口和轻量就绪成功 | HTTP 与队列迁移应分批；核对迁移账本、旧数据归属、未确认外部回执和无 Rust Worker/ASR Broker 的场景，再判断是否可移除 Rust |

## 预检盲区

STANDALONE 与 NATIVE_OUTBOX_ONLY 应为字面 true，禁旧发布、兼容写/URL、旧编排、gateway、浏览器 broker。两端按共享 rust/migrations 版本、成功标志和 SHA384 核账；缺账本或错账阻塞，非自动迁移。C 同一只读快照，Rust 账本和 outbox 在历史计数事务外。旧任务/流程/操作/渲染、旧未投递均阻塞；startup 放宽不确定发布和 native_ 未决，不能替代 cutover。

目录存在不代表可写；部署 preflight.sh 另查旧 unit、设置写门、目录读写和 ffmpeg/ffprobe/yt-dlp。Web 仅等待 API /ready。两个 standalone 报告都不能证明依赖服务、模型缓存、GPU、权限或 pgvector 可用；缺服务/所需扩展须独立阻塞。本 CLI 检查本身不运行 SQL；另行执行的差分见下。切换或回退前须停领、排空租约、核验未知回执并确认旧消费者退出；未验证前不切换。

## Lead 补验：隔离数据库差分（2026-12-29）

单独执行已有的 [standalone_preflight_differential.py](../tests/standalone_preflight_differential.py)，退出 0，17 组 Rust/C 报告、ready 判定与退出状态一致。使用新建的 PG18 + pgvector 容器、测试引导及 43 个迁移、合成 SQLx 账本和测试记录。覆盖缺账本、缺迁移、失败/错校验/未知版本、正常、开发密钥、缺存储、旧任务、旧投递、原生未决、SAU 开关、结果不明和畸形事件等场景。逐组比较 tasks、outbox_events、operation_inbox、publish_jobs 四表前后摘要，未见数据改变；不能由摘要推断所有表均无写入。未使用历史生产库副本，没有做缺扩展或依赖停机实验。

本轮使用[基线脚本](../tools/build_baseline.py)的快照函数，C 输入清单 SHA-256 为 4dc1d888cfda67213865bee97ea83a05070440bd109006e5a24811987bc5b3c8，Debug、后端库开启、仅构建 videoroll-c；现有本地 Rust release 可执行文件 SHA-256 为 f83b39ce57ca59539dc679286255651eb146e7a1eb5fdd4c7828deefb968f12e，未重新编译 Rust。复跑时在仓库根设置 C_BUILD 为独立完整构建目录的绝对路径，并使用已准备好的本机镜像：

~~~sh
env -i PATH=/usr/bin:/bin LC_ALL=C DOCKER_HOST=unix:///var/run/docker.sock \
  VIDEOROLL_C_TEST_BINARY="${C_BUILD:?}/videoroll-c" \
  VIDEOROLL_RUST_TEST_BINARY="$PWD/rust/target/release/videoroll-v2" \
  python3 -B backend/c/tests/standalone_preflight_differential.py
~~~

## 隔离停领与回退演练

[Rust → C → Rust 演练](../tests/resident_cutover_drill.py) 只用无端口的临时 PG18 和私有 Unix socket，跟踪应用连接与子进程。先暂停并停止 Rust 指定任务消费者，确认连接归零，再启动两个不叠加消费的 C 角色：Publish/Cleanup 各结算一次安全跳过，Outbox 写一次白名单回执及通知。工作流暂停不会停止 Outbox，回切要分别终止两个进程。旧 pending、已派发未决、Python 旧租约和未知发布逐项保持原样。

Outbox 退出后，即使 C Publish 仍活着，新同键信封也保持未领。两个 C 角色退出后，Rust/C 预检报告相同、相关账本只读且仍拒绝切换；Rust 批次单步认得 C 已写回执，同键信封不重复通知；Rust 指定任务消费者只处理选定任务，不领取另一条待办。此演练不启动旧总 Worker、不会接管历史投递，不覆盖 HTTP/systemd 切流或现场在途平台请求。

~~~sh
env -i PATH=/usr/bin:/bin LC_ALL=C unshare --net -- python3 -B \
  backend/c/tests/resident_cutover_drill.py --parent-netns "$(readlink /proc/self/ns/net)" \
  --rust "$PWD/rust/target/release/videoroll-v2" --c "${C_BUILD:?}/videoroll-c"
~~~

另需 `ip`、`strace`、本机 Docker 与已缓存的 PG18 镜像；脚本不拉镜像。
