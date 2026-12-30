# Rust 到 C 的正式 HTTP API 迁移盘点

2026 年 12 月 28 日。审计工作树基于 `af8cf7ec`，包含当时尚未提交的迁移改动。

**304 个 Rust 正式 HTTP 入口在 C 中均可定位到路由、专用监听器或分发分支。** 部分请求形态仍有兼容限制，部分入口只负责入队或转发。静态入口覆盖无法证明逐项行为等价。

[逐条核对清单（TSV）](RUST_C_API_AUDIT_20261228.tsv) 包含入口范围、方法、路径、Rust 路由和处理函数、C 路由或分发位置，以及已识别的运行限制。源码行号对应审计时的工作树。

## 分服务统计

| 入口范围 | Rust 入口 | 定位到 C 入口 | 一般 C 处理 | 受配置或入口限制 | 依赖现有执行器 | 代理到配置服务 | 退役兼容 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 主 API | 126 | 126 | 86 | 15 | 15 | 7 | 3 |
| 主 API 浏览器网关 | 79 | 79 | 53 | 24 | 2 | 0 | 0 |
| RenderWorker | 14 | 14 | 5 | 9 | 0 | 0 | 0 |
| 独立字幕 | 55 | 55 | 31 | 23 | 1 | 0 | 0 |
| 独立 B 站 | 10 | 10 | 8 | 1 | 1 | 0 | 0 |
| 独立 YouTube | 9 | 9 | 9 | 0 | 0 | 0 | 0 |
| 独立 SAU | 9 | 9 | 3 | 2 | 4 | 0 | 0 |
| 独立 Egress | 2 | 2 | 2 | 0 | 0 | 0 | 0 |
| **合计** | **304** | **304** | **197** | **74** | **23** | **7** | **3** |

清单里「已定位 C 处理」对应表中的「一般 C 处理」。这一列表示定位到处理代码，且本轮没有把该入口归入其他列。每个入口只列一个主要状态，附加条件见备注。运行条件中包括 Rust 原有的写入保护。分类只反映静态核查观察到的事实，不能用作行为验收比例。

## 已接入的主线能力

- 任务和产物。任务创建、读取、暂停、恢复，视频和封面上传，产物列表、下载、流式读取和删除，均已找到正式 C 入口。产物删除检查任务和活跃引用，事务内删除记录并交给对象清理，见 [task_asset_delete.c](../src/services/task_asset_delete.c#L128)。
- YouTube。自动、远程和单独入队已有持久化受理。并发入队遇到唯一键竞争时，先确认失败事务回滚，再读取胜出的任务，见 [youtube_sources.c](../src/services/youtube_sources.c#L3768)。远程入口使用 Bearer 和 Idempotency-Key，并保留自动四次、手动一次的尝试上限。手动下载由 C 后台线程运行 yt-dlp、登记资源并结算。连接断开后已受理的下载仍继续，见 [server.c](../src/http/server.c#L434)。正常下载队列继续由 Rust Worker 消费。
- 动态和专用入口。旧账本漏掉了就绪探针、WebSocket、部分浏览器扩展、P2 与 SAU 人工回执和若干管理入口。已核对 [C 动态路由](../src/http/server.c#L6688)、[WebSocket 升级](../src/http/server.c#L8070) 和 [人工回执分发](../src/http/server.c#L572)。桌面签发已有 C 处理，两个桌面 authorize 别名迁到可信代理可访问的 Unix listener，见 [桌面授权](DESKTOP_AUTHORIZATION.md)。
- RenderWorker 两个前缀都保留。协议分别使用 240 秒和 180 秒租期，上传有独立请求处理。claim、complete 和 fail 与 Rust 一样要求 64 位十六进制 Bearer。见 [Render 管理](../src/services/render_management.c#L2319) 和 [输出上传](../src/http/server.c#L8166)。
- 发布审核与混合批次。正式入口已接真实 AI 审核。新混合批次在准备媒体后持任务锁再次确认，将批次、任务状态、inbox 和 outbox 写入同一事务，并支持重放 `rust-mixed-v1` 回执。见 [发布审核模型](../src/services/publish_review_model_runtime.c) 和 [混合发布](../src/services/publish_all_v1.c)。

## 仍有明确缺口的部分

| 领域 | 当前 C 行为 | 剩余工作 |
| --- | --- | --- |
| 发布回执 | C 已受理新 B 站和 SAU 混合批次，并支持重放。混合发布的请求指纹保留负零、小数、指数和超出整数范围的数字语义。读取历史回执时也按 Rust 数值规则处理。 | 独立 SAU 投递仍限制小数和负零。混合批次的数据库重放、分平台回执和失败恢复仍需联验。见 [publish_all_guard.c](../src/services/publish_all_guard.c)。 |
| SAU | 主 API 通过配置的 SAU 转发健康、账号及会话请求，部分写入需启用配置。独立 C 服务已有检查、登录、发布等受理。错误方法返回 HTTP 405。账号删除从可信 Unix 入口执行，登录取消可本地变更收件箱。 | 浏览器检查、登录、发布及 outbox 消费仍依赖现有执行器。独立导入也需要外部检查执行器。见 [独立 SAU 分发](../src/http/server.c#L6607) 和 [账号删除](SAU_ACCOUNT_DELETE.md)。 |
| 字幕诊断和知识写入 | ASR 三种诊断、嵌入诊断、翻译诊断默认只做预校验。开启对应选项后可执行诊断。知识新增、导入、重建和词典提升需编译选项及写入开关，支持远端嵌入和本地 OpenVINO。 | 本地 OpenVINO 目前按请求启动子进程，尚未复用 Rust 的驻留进程。并行运行时，Rust 模型写端不会取得 C 的模型目录锁。见 [构建选项](../CMakeLists.txt#L1712) 和 [本地嵌入](../src/services/local_embedding_execution.c)。 |
| 队列执行 | C 已能受理多种下载、字幕、配音和发布任务，普通队列仍由 Rust 或原有执行器处理。 | API 服务切换与 Worker 所有权切换分开核对。目前没有把后台执行协议算入 API 迁移分母。见 [README](../README.md#L77)。 |
| Egress 与 HTTP 兼容 | C 有 Egress 抓取处理。主 API、RenderWorker、SAU 和 Egress 已覆盖部分隐式 HEAD。浏览器网关和独立 B 站、字幕、YouTube 保留 Rust 的原始方法白名单。 | Rust research 仍使用进程内抓取。服务切换前仍需验证调用链和 HEAD 响应。见 [C HTTP 分发](../src/http/server.c)。 |

本轮按 Rust 路由修正了主 API 的健康和就绪探针，支持 GET 与 HEAD，并对其他方法返回 405 和 `Allow: GET,HEAD`。独立 B 站、字幕、YouTube 的健康探针按原白名单只接受 GET。移除了独立 YouTube 超出白名单的单来源读取入口，保留来源修改和扫描。探针和来源读取边界已加入隔离环境的 Rust/C HTTP 对照用例。

## 计数口径与验证范围

1. 从 [Rust 主路由](../../../rust/src/api.rs#L153) 展开嵌套和合并，再对照 [浏览器表](../../../rust/src/browser_gateway_v1.rs#L55)、独立服务白名单和各独立角色的路由。按监听范围、HTTP 方法和具体路径计数，网关和独立服务同时开放的接口分别计入。主 API 与浏览器网关合计 205 个。网关 79 个内含 YouTube 8 个、B 站 13 个和字幕 58 个。
2. RenderWorker 的两个前缀合为 14 个，逐前缀计数时总计 318 个。普通鉴权和桌面别名分别计入。隐式 HEAD、通配转发壳、Nginx 重写和后台 Worker 协议不计入。字幕队列 settings 的 GET 实际返回 405，只有 PUT 计数。独立 YouTube 的单来源读取不在 Rust 白名单，C 已移除额外入口，计数保持不变。
3. 实验 `/api/v2` 不纳入盘点。部分环境变量、服务名及数据库字段仍沿用 V2 命名。旧 C 账本的 217 项包含通配壳，也遗漏正式动态入口，宜用于历史参考。
4. 逐条分类基于源码核查。后续代码修改会移动部分行号。未部署或变更队列归属。生产入口和全量行为仍需独立验收。
5. 已验证清单共 304 条且无重复，最小 C 构建和历史账本检查通过。SAU 配置、导入、规范化及 Egress 请求预校验、响应转换的五套离线 Rust/C 对照通过。本轮改动的 C 文件和新增 HTTP 断言通过语法检查。
6. [混合发布指纹离线对照](../tests/publish_all_fingerprint_differential.py) 从 Rust 源码提取 `PublishAllRequest`，对照 C 的字段投影、规范 JSON 字节、SHA-256 和错误状态。4,642 组通过，其中 512 组各含 128 个数值。地址和未定义行为检查通过。当前环境无法运行 LeakSanitizer。此对照不连接数据库，也不执行真实发布。
7. [完整后端构建脚本](../tools/build-backend.sh) 已用系统 libzip-dev 1.11.3-2 和本地 SDK 验证。干净的 Debug 构建完成 459 个 Ninja 步骤，产生 110 条警告。两种构建的 [ZIP 对照](../tests/whisper_zip_fixture_differential.py) 各通过 21 例，含重复文件名、含空格文件名、非 ASCII 文件名三例 C 更严格的预期差异。
8. 使用重新编译的 Rust 和 C 程序，在隔离的 PostgreSQL 18 与 pgvector 上运行 [HTTP 读取对照](../tests/http_read_contract_differential.py)。探针、匿名读取、Worker 协议、14 例 Range 和资源缺失响应均通过。[YouTube 来源列表对照](../tests/youtube_gateway_get_differential.py) 的 46 个常规用例及空列表检查通过。另有 8 个非标准路径在 Rust 返回 404、C 返回 200。脚本只记录这组差异，退出码为零仍需跟进。
