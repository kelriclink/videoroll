# VideoRoll Rust 转 C 评估

审查基线：`main` / `a829cd4`。目标范围按用户刚确认的要求限定为后端 Rust 代码，React 前端不纳入重写。这份文档记录迁移约束和计划；实际 C 工程进度以 `backend/c/README.md` 与逐路由状态为准。

## C 工程进度

`backend/c/` 已建立 C17/CMake 工程，快照了 217 条历史路由、配置键和 56 个数据库迁移文件，并实现 libwebsockets HTTP 入口、libpq 连接池和事务、yyjson 适配、项目级错误/配置接口，以及管理员密码哈希、设备 cookie、限流、审计与可信代理来源识别。当前 C 可分别启动 API、Bilibili、字幕和 YouTube 服务角色；内部服务沿用派生 HMAC 凭证。`/health`、`/ready`、管理员 auth status/login/setup/logout、任务资产、字幕任务、配音任务、发布任务、发布批次和已保存发布元数据、运维告警列表/筛选/上报去重/确认/解决及 Rust 作业扫描、AI 用量统计与模型价格读写、存储保留、发布审核设置、YouTube 设置、代理测试和 YouTube 首页扫描、远程 API 设置、playout 资产和已转换视频列表有 C 处理代码；告警扫描在同一 PostgreSQL 事务里使用 advisory lock，只更新当前代 Rust 任务作业并解析已不活动的 `v2_job` 告警。AI 用量接口对 `ai_usage_events` 做 Rust 同款时窗、状态/模型分组和近期记录查询，并用当前模型价格补算缺失的估算费用；价格写入规范化模型名和费用后端到原 `app_settings`。YouTube 源列表/创建/修改/删除直接读写 `youtube_sources`，创建会按 source type/id upsert，支持直接 ID/URL 和通过配置的 yt-dlp 解析别名，并保留扫描历史与租约字段；单视频 `/youtube/ingest` 已迁移，复用 `ingested_videos` 唯一键和 PostgreSQL advisory lock 完成跨运行时去重，保留许可证、证明 URL、任务来源和 200/201 返回状态；同步 `/youtube/scan`、`/youtube/sources/{source_pk}/scan` 与异步 `/youtube/sources/{source_pk}/scan/start` 已迁移。同步扫描使用 yt-dlp flat feed、RSS fallback、已保存 proxy/cookies、持久扫描租约与心跳，并在既有 `ingested_videos` 去重后写兼容任务、工作流、操作队列和事件；异步启动先抢占持久租约，再返回 202，由最多四个后台线程执行，并在服务退出时等待已接收扫描结束。首页扫描沿用 `youtube.settings` 租约和 `ingested_videos` 去重表，复用原有任务/工作流/操作队列/事件表，并保留历史 JSON 字段。批次接口保留原始回执并将最新真实作业按平台/账号合并到 outcomes，元数据 GET 优先读安全存储快照并回退到 `vr2_publish_meta`，存储设置保留 TTL 默认值、限幅和可选能力字段并支持写回，发布审核设置按 Rust 规则做 Unicode trim、字符截断与大小写不敏感去重，并在同一 PostgreSQL 事务里写设置和清除旧任务审核指纹，YouTube 设置继续合并 `youtube.settings` 里的首页扫描历史与运行锁字段，按 Rust 规则处理 proxy 和 Netscape cookies，摘要响应不会暴露 cookie 明文，并通过 OpenSSL 兼容旧 Fernet 凭证且更新时使用 `dbplain:v1:`；代理测试只允许指定的 YouTube/Google HTTPS 主机、不跟随重定向、十秒超时，并隐藏可能含代理凭据的连接错误，远程 API 设置读接口不暴露 token 哈希，写接口按 Rust 的 PBKDF2 格式更新或撤销 token 并返回脱敏配置，退役的公开 `/remote/auto/youtube` GET 保持 410。任务列表/详情已补最新 `metadata_json` 标题回退，并通过独立的安全存储读取层访问文件，仍缺发布状态对账，因此保持部分迁移。路由只有通过逐项行为核对后才能计为完整。

`POST /remote/auto/youtube` 现在由 C 执行 Bearer/PBKDF2 鉴权、原 `remote_api_requests` 幂等预留与响应回放、每 token 配额、YouTube 去重和兼容 Task/workflow/operation/event 写入。它保留为 partial，因为下载 operation 仍交给现有 `rust-v2` worker 执行。

## 结论

VideoRoll 自有的 Rust API、业务和调度逻辑可以用 C 重写，但不是语法替换或一次性翻译。主要工作是逐项复刻既有 HTTP 契约、PostgreSQL 状态机、媒体文件安全规则和外部副作用的防重逻辑。建议按“后端自有 Rust 改为 C、第三方运行时按原协议调用”推进。`rust/src` 是首要目标，`rust/native-inference` 与 Windows 远程 Render Worker 作为后端执行组件另列阶段；`services/ffplayout` 是独立 vendored 第三方服务，先保持独立运行。只有要求完全消除 Rust 后端进程时，才扩大到移植/替换 ffplayout 和 Windows Worker。

## 源码范围

| 范围 | 当前规模 | 归属与影响 |
|---|---:|---|
| `rust/src` | 149 个 Rust 文件，约 83,333 行 | VideoRoll API、业务、调度、媒体与运维主体 |
| `native/windows-render-worker` | 10 个 Rust 文件，约 4,318 行 | Windows 桌面 Render Worker；UI 使用 eframe/egui |
| `rust/native-inference` | 3 个 Rust 文件，约 839 行 | OpenVINO / ONNX 本地推理适配 |
| `services/ffplayout` | 180 个 Rust 文件，约 77,623 行 | vendored ffplayout v2.7.1，不是 VideoRoll 自有服务代码 |

全仓约 347 个跟踪的 `.rs` 文件、167,447 行；另有 43 个 SQLx 迁移和 13 个旧 Alembic 迁移。仓库当前没有跟踪的 `.c`/`.h` 文件。`whisper_metrics.cpp` 是一个为 OpenVINO GenAI Whisper 指标提供窄 C ABI 的 C++ 桥接；它说明纯 C 推理接口还需要单独确认。

## API 兼容范围

历史接口目录记录 217 条路由：orchestrator 132、subtitle 55、Bilibili publisher 10、YouTube ingest 9、social publisher 9、egress gateway 2。当前 `rust/src/parity.rs` 把 217 条全部计为 `native_v1_partial`，并明确报告 `fully_verified_legacy_routes = 0`。这表示有原生 handler/适配器映射，不表示请求校验、响应 JSON、错误码、数据库副作用和平台行为已经逐条等价。

部署边界也属于兼容契约：Nginx 将原 `/api/*` 映射到 `/api/v1/*`；Render Worker 保留 `/render-workers/v1/*`；生产环境不暴露实验 `/api/v2/*`。当前运行方式还把 API、worker、Bilibili、subtitle、YouTube、egress 和 SAU 拆成不同角色/端口，并通过内部凭证与路由白名单隔离。C 版需要保留这些 URL、鉴权边界和角色行为，不能只做一个端口相同但权限更宽的服务。

逐接口验收应以 `rust/docs/LEGACY_ROUTE_CATALOG.json`、`rust/docs/CONTRACT_MATRIX.json`、`rust/docs/FRONTEND_API_REFERENCES.json` 和前端实际调用为输入，给每条路由补齐：请求字段与默认值、响应字段/状态码、错误响应、权限、DB 读写、文件/外部副作用。`/parity` 目前是静态映射报告，不能代替这份验收记录。

## 数据库、设置与环境变量

- 必须继续使用同一个 PostgreSQL 数据、原业务表和 `app_settings`。当前空库流程先跑 Alembic 建立历史表，再跑 43 个 SQLx 迁移；已有库依赖 `_sqlx_migrations` 的版本、成功状态和 checksum。C 版不能自行改表名、复制数据到平行 schema，或把迁移版本简单标记为已完成。
- 首期建议将 DDL 保持为离线运维步骤，C 服务启动时只读检查迁移版本和 checksum；待确认需要完全移除 Rust 工具链后，再实现与当前 SQLx ledger 兼容的迁移程序。
- 设置仍保存在原有 `app_settings` 键中，例如 `subtitle.asr`、`subtitle.translate`、`youtube.settings`、`publish.settings`、`dubbing.settings`、`storage.settings` 和 `subtitle.rag`。写入包含版本冲突检测、事务/ advisory lock、局部 JSON 合并及敏感字段遮罩；合并行为会保留旧字段，C 版不得用一个较小的新配置对象覆盖整行。
- 配置文件本身也有明显差异：旧根目录 `.env.example` 有 95 个键，Rust 部署模板有 37 个键，原样同名只有 5 个（`DATABASE_URL`、`INTERNAL_API_SECRET`、两个 trusted proxy 项和 `INTEL_GPU_RENDER_DEVICE`）。旧 Python 主体直接读取 48 个环境变量；当前 `rust/src` 静态扫描到 199 个直接读取名称（包含测试/条件路径），两边同名 19 个。旧名称中有 Redis/Hatchet/Celery 遗留项，也有代理、日志、清理、下载和 YouDub 设置；其中一部分已转入数据库设置或改用 `VIDEOROLL_V2_*` 名称，不能把差异一概当作功能退役。C 版应提供旧配置到新运行时的逐键映射，并把每项标为“保留同名”“映射到新名/数据库设置”或“明确退役并启动时报提示”；不能静默忽略仍有作用的旧键。
- 认证数据也须原样兼容：旧密码 hash、cookie 签名、内部 HMAC 服务凭证及历史 Fernet 密文/密钥路径。当前代码已用 OpenSSL EVP 解密历史 Fernet 数据；密钥文件权限、所有者和 symlink 检查都是安全契约。

## C 库与自研边界

| 用途 | 建议候选 | 需要自研/核实的部分 |
|---|---|---|
| PostgreSQL | `libpq` | 连接池、超时、取消、事务封装及 typed row 映射 |
| HTTP、WebSocket | `libwebsockets`；或 `libevent` 配合明确的 WebSocket 实现 | 路由、认证中间件、body 限制、multipart、兼容错误格式 |
| JSON | `yyjson` 或 `Jansson` | Rust/Serde DTO 的缺省、null、枚举和序列化规则 |
| 出站 HTTP | `libcurl` | 超时、代理、重定向、multipart、TLS、URL 安全约束 |
| 密码学 | OpenSSL EVP | 精确保持密码、cookie、HMAC、Fernet 字节格式和常数时间比较 |
| XML / HTML / 压缩包 / CSV / Unicode | `libxml2`、`libarchive` 或 `libzip`、`libcsv`、ICU4C | HTML 可读性抽取需验证算法等价；逐库核对许可证和目标平台支持 |
| 媒体与下载 | 继续调用 FFmpeg/FFprobe、yt-dlp 可执行文件 | 第一阶段保留现有命令行参数和退出码；当前多数媒体代码本来就是进程编排 |
| 本地推理 | OpenVINO C API、ONNX Runtime C API | GenAI Whisper 细粒度指标桥接、Tokenizer 行为、模型缓存/并发/显存准入 |

适合留在项目中用 C 实现的是：API DTO/验证、状态机、队列调度、设置合并、Bilibili/YouTube/SAU 业务协调、存储账本和迁移兼容。不能用某个 C 库替代的，是这些业务规则。`tokio`/`axum`/`sqlx`/`serde`/`reqwest` 也不是一组可以一对一替换的 C 包；事件循环、线程池、连接池、错误传播和资源释放需要明确设计。

## 后端 C 代码和依赖的放置方式

建议新建独立的 `backend/c/`，和现有 `rust/` 并列；开发期间保留 Rust 作为行为参照，不直接覆盖 Rust 源码或当前部署目录。前端 `src/web/`、原 `/api` URL 和 Nginx 路由保持不动。C 版运行角色放在新的 `deploy/c-native/`，先复用当前服务边界/回环端口，避免把身份不同的内部服务合并成一个公开入口。

```text
backend/c/
  CMakeLists.txt
  cmake/Dependencies.cmake       # find_package / pkg-config / 版本边界
  include/videoroll/              # 仅放项目自己的稳定接口
  src/
    app/                          # main、角色启动、配置、日志、统一错误
    http/                         # LWS 适配、路由表、中间件、WebSocket
    api/v1/                       # 按 auth/task/subtitle/publish 等拆 handler
    domain/                       # DTO、状态机、业务规则；不包含 SQL/库句柄
    services/                     # 用例编排和平台/媒体流程
    integrations/                 # 外部平台适配，不把平台协议塞进 API handler
    worker/                       # PostgreSQL lease、执行器、outbox、恢复
    infra/db/                     # libpq pool、query、transaction、通知
    infra/storage/                # safe-path、资产账本、GC、原子文件写入
    infra/http_client/            # libcurl 调用封装
    infra/crypto/                 # OpenSSL 兼容封装
    infra/media/                  # FFmpeg、yt-dlp 子进程封装
  third_party/                    # 仅放明确 vendored 的上游源码
  config/                         # C 版环境模板；只放无密钥样例
  tests/contract/                 # 后续逐 API 合同验收
```

现有模块迁移到 C 目录的对应关系：

| 当前 Rust 模块 | C 目标位置 | 说明 |
|---|---|---|
| `api.rs`、`legacy_contracts.rs`、`legacy_service_v1.rs`、`auth.rs` | `src/http/`、`src/api/v1/` | 传输和授权边界与业务 handler 分层；保留公开/内部角色 |
| `database.rs`、`domain.rs`、`settings.rs`、`task_ownership.rs` | `src/infra/db/`、`src/domain/` | `domain/` 不依赖 `PGconn`；DB adapter 转换行记录为 C DTO |
| `scheduler.rs`、`executor.rs`、`outbox_dispatcher.rs` | `src/worker/`、`src/services/` | 先移植租约/状态机/outbox，再移植每种 stage handler |
| `storage.rs`、`storage_integrity.rs`、`assets.rs` | `src/infra/storage/`、`src/api/v1/assets/` | 安全路径和 GC 保持集中实现，避免各 API 自行删文件 |
| `download_runtime.rs`、`media/*`、`local_inference.rs`、`asr_broker.rs` | `src/services/media/`、`src/infra/media/` | 业务流程自有；FFmpeg/yt-dlp/模型引擎通过适配器或独立进程调用 |
| `bilibili*`、`youtube*`、`subtitle*`、`rag`、`social*`、`sau*`、`remote_render/*` | `src/api/v1/<feature>/`、`src/services/<feature>/`、`src/integrations/<provider>/` | API、业务编排、外部平台请求分开；按接口契约逐簇迁移 |

`deploy/c-native/` 应提供与现行相同的 `api`、`worker`、Bilibili、subtitle、YouTube、egress、SAU 角色启动项，逐步替换当前 `run-role.sh` 指向的二进制，而不是一开始就改旧 Rust unit。API 监听、WebSocket、反代、配置名和 DB schema 在切换前维持不变。

**第三方源码不放在 `src/` 或 `include/videoroll/`。** Linux 部署优先使用发行版开发包，并由 `cmake/Dependencies.cmake` 通过 `find_package` / `pkg-config` 找到和链接；`third_party/` 只用于确实需要固定源码的依赖，随源码保留 LICENSE、上游地址、版本/commit 和校验值。`yyjson` 体积小、单个 `.c`/`.h` 即可集成，适合作为有许可证和 commit 记录的 vendored 候选；libpq、curl、OpenSSL、libwebsockets、ICU、libxml2 等由系统 SDK 提供，避免在仓库维护自己的 fork。模型 runtime、FFmpeg、yt-dlp、YouDub/SAU 不是 C 源码 vendoring 对象，继续作为单独安装的运行时/可执行文件。

第三方头文件只由对应 `infra/*` adapter include；上层业务只调用 VideoRoll 自己的 API，例如 `vr_db_query_task(...)`、`vr_http_get_json(...)`、`vr_crypto_verify_cookie(...)`，不把 `PGconn`、`CURL *` 或 yyjson 节点类型传进 domain。这样未来换 HTTP/JSON 库时，不必重写业务规则。

建议的链接骨架如下。LWS 通过 `pkg-config` 的 imported target 链接，实际包名/版本需要以目标发行版的开发包为准；业务代码只链接项目的 `vr_infra` 与 `vr_domain`。

```cmake
find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBPQ REQUIRED IMPORTED_TARGET libpq)
pkg_check_modules(LWS REQUIRED IMPORTED_TARGET libwebsockets)

target_link_libraries(vr_infra PRIVATE
  PkgConfig::LIBPQ
  CURL::libcurl
  OpenSSL::Crypto
  PkgConfig::LWS
)
```

调用职责建议：

| 代码路径 | 如何调用库 | 不要做的事 |
|---|---|---|
| `http/` | LWS 建监听器和 WebSocket；请求落入自有 `(method, path, auth_scope, handler)` 路由表 | 不在 socket callback 里同步跑长 SQL、模型或媒体任务 |
| `infra/db/` | `PQconnectdbParams` 建连接；连接池将一个 `PGconn` 同时借给一个执行线程；参数化查询用 `PQexecParams`，结果及时 `PQclear` | 多线程同时操作同一个连接；拼接用户值进 SQL |
| `infra/http_client/` | `curl_easy` 在有限的 I/O worker 上执行；高并发时再用 `curl_multi` 接入事件循环 | 阻塞 LWS 主循环；默认跟随未限制的重定向或放开内网 URL 访问 |
| JSON DTO | yyjson 解析限长 body，再由 `api/v1` 映射到显式 C DTO；响应从项目 DTO 序列化 | 把任意 JSON 直接写入业务表或复用 parser 内部对象的生命周期 |
| `infra/crypto/` | EVP/HMAC/PBKDF2 调 OpenSSL；adapter 统一常数时间比较和敏感 buffer 清理 | 手写密码学算法或更改旧 cookie/token 的字节格式 |
| `infra/media/` | `posix_spawn`/等价安全 API 传 argv 调 FFmpeg、FFprobe、yt-dlp；保留参数、超时、退出码与日志截断 | 经 shell 拼接命令或把媒体处理阻塞在 API 线程 |

libpq 官方文档说明其线程安全，但同一 `PGconn` 不能被多个线程同时操作；因此初版用受限连接池和数据库执行线程池最简单，LISTEN/NOTIFY 使用独立专用连接。libcurl 官方 multi interface 能与 libevent/epoll 一类事件循环结合，但可以等业务 HTTP 客户端确实需要高并发后再启用。

## 参考成熟 C 项目的做法

- **Nginx** 将代码按 `src/core`、`src/event`、`src/http`、`src/os`、`src/stream` 分层，并把配置放在 `conf/`、构建逻辑放在 `auto/`。VideoRoll 不需要照搬其规模，但可以照搬“核心/事件/协议/平台适配分开”的边界。
- **libwebsockets** 是纯 C、CMake 构建，提供 HTTP 与 WebSocket，并支持共享/替换事件循环；上游单独维护大量小型 `minimal-examples`。适合作为 HTTP/WebSocket 底层候选，不替代 VideoRoll 的路由、授权和 DTO 层。
- **libcurl** 将 easy 接口用于单次传输、multi 用于事件驱动并发传输；VideoRoll 首版可以在工作线程使用 easy，避免过早把数据库和 HTTP 请求都塞进同一事件循环。
- **CMake FetchContent** 官方文档建议 Git 依赖使用不可变 commit hash、下载包使用 `URL_HASH`。因此发布构建不应在配置时追随 `main` 或浮动 tag；默认使用目标系统锁定的包版本，vendored/FetchContent 依赖也要固定 hash，并支持离线构建。

参考资料：

- [Nginx 源码目录](https://github.com/nginx/nginx/tree/master/src)
- [libwebsockets README 与构建说明](https://github.com/warmcat/libwebsockets)
- [libcurl multi interface](https://curl.se/libcurl/c/libcurl-multi.html)
- [PostgreSQL libpq API](https://www.postgresql.org/docs/current/libpq.html)、[线程行为](https://www.postgresql.org/docs/current/libpq-threading.html)、[异步命令](https://www.postgresql.org/docs/current/libpq-async.html)
- [yyjson README](https://github.com/ibireme/yyjson)
- [CMake FetchContent](https://cmake.org/cmake/help/latest/module/FetchContent.html)、[PostgreSQL imported target](https://cmake.org/cmake/help/latest/module/FindPostgreSQL.html)

## 必须保真的行为

1. **队列领取与租约**：领取事务使用 PostgreSQL advisory lock、`FOR UPDATE SKIP LOCKED`、新的 UUID lease token、代际校验、尝试次数和按阶段的并发限制。心跳、完成、失败都要核对 token/generation/runtime owner，旧 worker 的迟到结果不能改写新状态。
2. **不可逆外部操作**：投稿结果未知时进入 `unknown` 并等待人工对账，不能按普通失败自动重试。Outbox adoption 只允许精确满足“从未尝试”的记录，避免与旧 Celery/发布消费者重复执行。
3. **文件安全与清理**：存储 key 路径约束、symlink 拒绝、根目录检查、校验和/大小确认、引用账本、删除租约及保留时间一起保护媒体文件。把 Rust `Path` 操作直接换成字符串拼接会破坏这些防护。
4. **配置与设置并发**：维持版本号、锁顺序、未知字段合并、密钥遮罩和默认值。旧配置读取兼容与新增设置写入要分别核验。
5. **API 鉴权边界**：管理员 cookie、内部 API token、按服务派生的 HMAC token、Remote API token/幂等键、Worker 凭证和桌面 grant 是不同凭证，不能合并成单一全局 token。

## 推荐实施顺序

1. **锁定契约**：固定当前 commit 的 217 条旧接口目录、全部前端 API 引用、环境变量/默认值、部署端口、DB migration ledger 和配置样本；把每条功能标成已核实、部分实现、未覆盖或第三方能力。
2. **做 C 基础层**：选定 C17/CMake、HTTP/WebSocket 方案、JSON 库、`libpq` 包装和统一错误/日志/配置模块；先实现 health、登录/登出、设置读写、任务查询等窄纵切面。
3. **移植持久化核心**：先覆盖数据库映射、storage 引用账本、任务/工作流状态机、lease 与 outbox；以同一 PostgreSQL schema 工作，但开发期使用隔离副本。不要让 Rust 与 C worker 同时领取同一队列。
4. **逐功能簇移植 API 和执行器**：YouTube/下载、ASR/字幕/翻译/RAG、渲染/远程 worker、配音、Bilibili/社交发布、运维清理。每个簇先以旧 Rust 的请求/响应与 DB 变化作为对照，再开放到 C 服务。
5. **处理非核心 Rust 部分**：单独决定 Windows Worker UI、`native-inference` 和 ffplayout 是移植、替换上游，还是作为明确保留的外部依赖。tokenizer 和 GenAI Whisper 指标功能需要先做 C API 可用性 spike。
6. **排他切换**：备份 DB 与媒体目录，停掉所有旧 producer/consumer/远程执行器，核查未决投稿，跑只读预检后再让 C worker 接管。回滚前先核对外部副作用，不能直接启动旧 worker 处理同一批未决任务。

## 下一轮审查重点

先把旧 Python 的 217 条声明与当前 Rust handler、前端调用、request/response DTO 四方做逐条差异表；同时完成 95 个旧 `.env.example` 键到当前配置/数据库设置的逐项映射。之后再按上述功能簇审查实现，避免在缺少真实契约时开始批量翻译。
