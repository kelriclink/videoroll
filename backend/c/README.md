# VideoRoll C 后端开发指南

从仓库根目录执行下文命令。只查旧接口或检查配置，用最小构建；开发 HTTP、数据库或媒体任务，用完整构建。要验证一次下载到成片的流程，优先用[隔离测试](tests/README.md)，无需手动启动一组服务。

**生产实现归属：C 是唯一生产后端和队列消费者实现。** Rust 后端已完全移除；数据库与队列中的 `runtime_owner='rust'`、`runtime_engine='rust-v2'` 等标识是遗留标签，不代表当前由 Rust 二进制执行。此声明不表示每个历史接口都已通过等价验收：`contract-audit` 中的 partial / verified 状态仍须如实处理。ASR/VAD/设备枚举使用 C 推理程序；本地 embedding 使用独立的 `videoroll-native-inference` 二进制，退役边界与证据见[退役记录](../../deploy/c/RUST_RETIREMENT.md)。

## 最小构建：查路由，不启动服务

需要 Make、C17 编译器和系统 C 库。JSON 解析器 yyjson 已随源码提供。

```sh
make -C backend/c
minimal="$PWD/backend/c/build/videoroll-c"
"$minimal" contract-audit --json
"$minimal" contract-route GET /tasks/00000000-0000-0000-0000-000000000000
env -i PATH="$PATH" DATABASE_URL=postgresql://127.0.0.1/vr_test \
  VIDEOROLL_V2_STORAGE_ROOT=/tmp/vr-config-check \
  VIDEOROLL_V2_INTERNAL_TOKEN="$(python3 -c 'import secrets; print(secrets.token_hex(32))')" \
  "$minimal" config-check
```

最后一条用 Python 3 生成一次性令牌，只检查配置解析，不连接数据库，也不验证目录权限。`contract-route` 匹配的是旧接口清单，不会发 HTTP 请求。`contract-audit` 分开统计部分实现、已实现和已验证；`--require-verified` 只在**没有任何已验证项**时拒绝通过，不能用来证明全量兼容。

## 完整构建：API、Worker 和测试驱动

以 Debian 13 amd64 开发机为例。先安装编译依赖（CMake ≥ 3.18）；运行媒体测试另需 `python3`、`ffmpeg` 和本地 Docker。不要在生产主机上按此安装或试跑。

```sh
sudo apt-get install build-essential cmake ninja-build pkg-config \
  libpq-dev libcurl4-openssl-dev libssl-dev libwebsockets-dev \
  libcap-dev zlib1g-dev libicu-dev libexpat1-dev libzip-dev \
  libavformat-dev libavcodec-dev libavutil-dev
pkg-config --modversion libwebsockets
test -f "$(pkg-config --variable=libdir libwebsockets)/libwebsockets.a"
sh backend/c/tools/build-backend.sh
build="$PWD/backend/c/.deps/cmake-backend"
"$build/videoroll-c" --help
```

[构建脚本](tools/build-backend.sh) 用 Ninja 生成 Debug 构建，启用 `VR_WITH_BACKEND_LIBRARIES` 和 Whisper ZIP 测试驱动。默认并发 4，可用 `CMAKE_BUILD_PARALLEL_LEVEL=2` 降低内存压力；第一个参数可指定新构建目录。脚本不执行测试、迁移或启动服务。只需主程序时，也可用 `make -C backend/c VR_WITH_BACKEND_LIBRARIES=1 BUILD_DIR=build-full`，产物为 `backend/c/build-full/videoroll-c`，不要与最小构建共用目录。

**配置失败时，先看以下三处：**

- **HTTP 原始路径。** [依赖检测](cmake/Dependencies.cmake) 的最低版本不是最终要求。[HTTP 链接配置](CMakeLists.txt) 依赖 libwebsockets **4.3.5** 的静态归档及兼容 GNU ld 的 `--wrap=lws_parse`，以便在路径规范化前保留请求目标。只装共享库或换用其他小版本均不满足条件。
- **迁移清单。** 完整构建从 [SQL 迁移源](../../migrations/sql/) 生成 `vr_migrations.inc`，嵌入版本号与原始 SQL 的 SHA-384。不能只复制 C 子目录构建；缺文件、版本重复或命名不合规时应检查源码版本，不要补空迁移或改校验值。编译清单不会初始化数据库。
- **功能开关。** `VR_WITH_ASR_PROVIDER_TESTS` 默认开启，表示编入需鉴权的 ASR 诊断功能，依赖上面的三个 libav 开发包。若无需此功能，可执行 `VR_WITH_ASR_PROVIDER_TESTS=OFF sh backend/c/tools/build-backend.sh backend/c/.deps/no-asr-diag`。这不会替代媒体运行时的 FFmpeg。翻译诊断、向量诊断和知识写入分别由 `VR_WITH_TRANSLATE_PROVIDER_TESTS`、`VR_WITH_EMBEDDING_PROVIDER_TESTS`、`VR_WITH_KNOWLEDGE_WRITES` 控制，默认关闭。变更开关请用独立构建目录，避免复用旧的 CMake 缓存。

若开发机只缺 libzip，Debian 13 amd64 可从离线包目录解出局部 SDK。准备 `libzip-dev_1.11.3-2_amd64.deb`；系统缺匹配运行库时再放入 `libzip5_1.11.3-2_amd64.deb`。[解包脚本](tools/unpack-libzip-debian.sh) 核对 SHA-256 后写入 `.deps`，不安装系统包。不传目录会调用 apt 下载，离线环境应显式指定目录。

```sh
libzip_root=$(sh backend/c/tools/unpack-libzip-debian.sh /path/to/debs) &&
VR_LIBZIP_ROOT="$libzip_root" sh backend/c/tools/build-backend.sh backend/c/.deps/cmake-local
```

## 在隔离环境定位问题

只在无生产配置、无平台凭据的开发环境操作。准备已初始化的一次性 PostgreSQL、独立可写存储根和仅本次测试使用的令牌。API 与各 Worker 共用同一组 `DATABASE_URL`、`VIDEOROLL_V2_STORAGE_ROOT`（绝对路径）、`VIDEOROLL_V2_INTERNAL_TOKEN`（至少 32 字节）。**同一队列不能由 Rust 和 C 同时消费。** API 不会自动启动下列常驻 Worker；`-tick` 是单次执行，不是模拟运行。

```sh
bin="$PWD/backend/c/.deps/cmake-backend/videoroll-c"
export DATABASE_URL="${TEST_DATABASE_URL:?请先指定一次性测试库}"
export VIDEOROLL_V2_STORAGE_ROOT="$(mktemp -d)"
export VIDEOROLL_V2_INTERNAL_TOKEN="$(python3 -c 'import secrets; print(secrets.token_hex(32))')"
export VIDEOROLL_V2_BIND=127.0.0.1:18080
export VIDEOROLL_V2_YT_DLP=/bin/false
"$bin" config-check && "$bin" api
```

在另一终端用 `curl -fsS http://127.0.0.1:18080/health` 检查进程，再请求 `/ready` 检查数据库。就绪不等于队列有人消费。上例故意禁用实际下载；如需多进程联调，先让各进程继承同一份测试配置，不要分别重新生成目录和令牌。

| 症状 | 检查入口和证据 |
| --- | --- |
| 请求已受理，任务不前进 | 用 `workflow-audit --consumers download,subtitle,render` 对照实际启动的阶段，区分无消费者、重试耗尽、租约及外部回执问题。`worker-group ROLE …` 只监管显式列出的角色，不会补齐缺失阶段。 |
| 下载完成却没有字幕 | `download-worker` 将普通下载的下一阶段入队；另启 `subtitle-worker` 才会执行。核对 `VIDEOROLL_V2_YT_DLP`、`VIDEOROLL_V2_FFPROBE`、原始资产和工作流代次。停机要给当前传输留出时间。 |
| 字幕重试或渲染结果异常 | `subtitle-tick TASK_ID WORKFLOW_ID` 可单独执行字幕阶段。恢复需核对原资产摘要、字幕快照和检查点；选择性重译还要核对从 1 开始的行号与双语对齐。`render-worker` 负责本地执行或远端派发，远端回执另查 `render-receipt-worker`。核对 `VIDEOROLL_V2_FFMPEG`、输出引用与摘要，不只看文件是否存在。 |
| 发布记录与平台状态不一致 | `outbox-audit` 只读投递账本，不证明平台已发布。按原操作键关联批次、inbox、outbox 和回执；结果未知时先核实，不重建事件或盲目重发。发布、配音、清理和接管命令都可能产生真实副作用。 |
| API 可访问，独立服务拒绝请求 | [命令入口](src/main.c) 区分 `api` 与 `service NAME`。Bilibili、字幕、YouTube 等内部服务有各自的路由范围和内部鉴权；按角色核对 `INTERNAL_API_SECRET` 和监听地址。SAU、Egress 分别使用 `VIDEOROLL_V2_SAU_BIND`、`VIDEOROLL_V2_EGRESS_BIND`，测试只用回环地址。 |

`standalone-preflight` 在只读事务中核对迁移账本及历史任务、工作流和投递等状态。默认检查比 `--startup` 严格，后者可容许部分已隔离的投递和结果未明的发布。不要用启动检查代替切换检查。`outbox-adopt`、任务接管和清理不是排障探针；`--quiesced` 只是操作者声明，不能证明所有旧进程已经停止。部署与运行要求见 [C 部署](../../deploy/c/README.md) 和 [Worker 部署](../../deploy/workers/README.md)。

## 修改代码时从哪里入手

- 从 [CLI](src/main.c) 和[配置解析](src/app/config.c) 确认角色、开关与默认值，再沿 [HTTP 层](src/http/) → [业务服务](src/services/) → [基础设施](src/infra/) 跟踪请求。让套接字回调尽快返回，将阻塞的数据库和媒体工作交给有界执行器。接口要明确缓冲上限、所有权和释放时机，不让数据库连接、解析器节点跨层长期存活。
- 旧路由以[清单](contracts/legacy_routes.json)和[生成的 C 注册表](src/contracts/legacy_routes.c)为准。[更新工具](tools/update_contracts.py) 按服务、方法和路径保留未变化条目的迁移状态。[配置与迁移快照工具](tools/freeze_backend_contracts.py) 只更新清单，不执行 DDL。两者都会写文件，只有更新基线时才运行并审查差异。
- PostgreSQL 是恢复依据。变更入队、重试或结算时，检查操作键、代次、租约和写入条件，确保旧持有者不能覆盖新结果。修改接口后至少验证请求、鉴权、响应、持久化数据与外部副作用；编译成功或存在路由条目不代表通过验收。
