# C 后端测试指南

所有命令从仓库根目录执行。先按[开发指南](../README.md)完成 Debug 构建；下文各段沿用这组变量。若指定过构建目录，请同步修改 `build`，不要让脚本意外选中旧的 `cmake-debug` 或 `cmake-build` 产物。

```sh
build="$PWD/backend/c/.deps/cmake-backend"
export VIDEOROLL_C_TEST_BINARY="$build/videoroll-c"
test -x "$VIDEOROLL_C_TEST_BINARY" && "$VIDEOROLL_C_TEST_BINARY" --version
```

**选择最小的验证范围。** 改纯逻辑从 CTest 开始；改队列、任务恢复或文件登记，运行一次性数据库用例；改兼容接口，再与匹配版本的 Rust 对照。测试目录还包含辅助模块、需要既有测试服务的脚本和未接入运行时的独立驱动，不能把所有 Python 文件当成一键测试套件执行。

## 1. 不启动数据库的快速检查

```sh
(cd "$build" && ctest -N && ctest --output-on-failure)
"$VIDEOROLL_C_TEST_BINARY" contract-audit --json
```

适用于默认构建配置。先看 `ctest -N`，确认包含工作流、执行器、认证配置、出站策略、Agent 和 outbox 等预期用例。如果只有 `contract_audit_report`，先确认是否误用了最小构建；它只检查报告形状，`verified` 可以为零。手动开启 `VR_TEST_WORKFLOW_AUDIT_ISOLATED` 的构建还会执行数据库测试，需满足第 3 节条件。

不是所有驱动都注册在 CTest。以 ASS 缓存为例，下面的独立用例用子进程持锁、占用预算并模拟异常退出，检查并发准入和失效目录回收。它不需要真实视频或 GPU。

```sh
scratch=$(mktemp -d) &&
cc -std=c11 -Wall -Wextra -Werror backend/c/tests/render_cache_storage.c -o "$scratch/cache-test" &&
timeout 10 "$scratch/cache-test"
```

`VIDEOROLL_V2_ASS_CACHE_GLOBAL_MIB` 限制共享同一目录、用户和文件锁的活动预算，不是文件系统硬配额。准入失败应回到实时叠加；此测试不验证跨任务复用或实际编码性能。

## 2. 一次性 PostgreSQL：下载、字幕、渲染

使用单独的 Linux 测试机或虚拟机，Python 3.11+、本地 Docker、预先缓存的 PG18 镜像和带 libx264、AAC、libass 的 FFmpeg/ffprobe。保留 Python 断言（不用 `-O`，不要设置 `PYTHONOPTIMIZE`）。不要加载部署环境、真实账户、Cookie、代理、在线模型或生产存储；禁止对外联网。Docker 必须指向测试机本地守护进程，不得使用远程或生产 Docker 上下文。

```sh
docker image inspect pgvector/pgvector:pg18 --format '{{.Id}}'
ffmpeg -version
ffprobe -version
python3 -B backend/c/tests/download_worker.py
python3 -B backend/c/tests/native_media_pipeline.py
python3 -B backend/c/tests/native_media_pipeline.py --dubbing
```

这些用例无需 Rust 可执行文件。每条脚本各自启动临时数据库，使用随机容器名、回环临时端口和临时存储；[初始化代码](source_recovery_differential.py) 先加载[集成测试基础表](../../../backend/c/tests/bootstrap_legacy_for_integration.sql)，再按文件名排序应用 [SQLx 迁移](../../../migrations/sql/)。`--pull=never` 只禁止拉镜像，并不隔离主机网络。**不要**把这组端口映射用例直接放进下一节的空网络命名空间，否则客户端连不上宿主机端口。

| 要验证的问题 | 用例及判断依据 |
| --- | --- |
| 下载进程能否领取、暂停、恢复并退出 | [下载 Worker](download_worker.py) 用假下载器和本地封面服务，检查下载状态、进度、租约和后续入队。不要换成真实 `yt-dlp`。 |
| 单个阶段通过，但任务无法生成成片 | [媒体流水线](native_media_pipeline.py) 启动 API 和常驻下载、字幕、渲染进程，用本地 Whisper 响应与合成音视频验证请求、字幕和成片回执。`--dubbing` 增加模拟 YouDub 桥和配音租约，不代表真实模型可用。 |
| 字幕恢复后重复调用服务 | [字幕单步](subtitle_external_tick.py) 检查字幕优先级、回退、检查点与模拟服务请求；设置可执行的 Rust 对照程序后才会增加双端比较。 |
| 需要手工复现旧 RenderWorker 协议 | [协议脚本](render_worker.py) 与上面自建环境的用例不同，先核对其端口、容器名、测试 API、认证及存储要求。它会写入测试数据，不能连接已有业务库。检查 Range、上传完成/失败回调、重复回执和停止后的租约。 |

## 3. 强隔离：工作流审计、预检和账本接管

以下脚本要求 `unshare`、`iproute2`、可用的本地 `/var/run/docker.sock` 和创建相应命名空间的权限。只在授权的临时测试环境运行。先在父进程取得网络命名空间标识；[公共夹具](knowledge_canonical_get_differential.py) 会验证子进程已换命名空间、只有回环网卡且无外部路由，再启用回环。PG18 容器用 `--network none` 和私有 Unix 套接字，不发布端口。缺权限或镜像时停止测试，不要删掉隔离断言或改用共享数据库。

```sh
parent=$(readlink /proc/self/ns/net)
unshare -n -- python3 -B backend/c/tests/vr_workflow_audit_isolated.py \
  "$parent" "$VIDEOROLL_C_TEST_BINARY"
```

[审计用例](vr_workflow_audit_isolated.py) 构造缺消费者、重试耗尽、心跳过期、文件摘要不符等状态，断言审计没有改库或改文件，再修复合成样本验证对应告警消失。`--consumers` 描述期望存在的消费者，不能证明进程正在运行。

下面两项还需要最小 C 构建和同版本的 Rust 测试程序。将示例路径换为本地实际路径。每次运行都新建隔离环境，不需要手动执行接管命令。

```sh
make -C backend/c
export VIDEOROLL_RUST_TEST_BINARY=/path/to/test/videoroll-v2
minimal="$PWD/backend/c/build/videoroll-c"
parent=$(readlink /proc/self/ns/net)
(set -e
for suite in standalone_preflight_isolated outbox_adopt_isolated; do
  unshare -mn --propagation private python3 -B "backend/c/tests/$suite.py" \
    --parent-netns "$parent" --c "$VIDEOROLL_C_TEST_BINARY" \
    --minimal "$minimal" --rust "$VIDEOROLL_RUST_TEST_BINARY"
done)
```

[预检](standalone_preflight_isolated.py) 关注迁移版本、校验值和启动与切换条件的差别；[接管](outbox_adopt_isolated.py) 验证允许转换的记录、保留的异常记录和事务结果。接管会写入**夹具库**。对真实系统，未确认提交不能当成回滚，必须先停住相关进程、按原操作键查账，不能用重复投递代替确认。

## 4. 差分验证：比较什么

先确认 `VIDEOROLL_RUST_TEST_BINARY` 指向预先构建、与本次比较相匹配的 Rust 可执行文件。以下两条使用第 2 节的回环环境，不需要提前启动任何业务 API。

```sh
test -x "${VIDEOROLL_RUST_TEST_BINARY:?未设置 Rust 对照程序}" &&
python3 -B backend/c/tests/subtitle_external_tick.py &&
python3 -B backend/c/tests/publish_platforms_differential.py
```

- **HTTP 与鉴权**：比较状态码、媒体类型、错误体、JSON 字段类型、缺字段与 `null`。仅对约定的时间字段按同一时刻归一化；不要把布尔值、整数、字符串混为一类。分开验证直接 API、浏览器网关和独立服务，路由模板匹配不能证明原始路径、查询参数或授权语义相同。
- **发布和账号**：[平台设置](publish_platforms_differential.py) 只创建 `app_settings`，应比较响应和落库版本，不代表已完成平台发布。手工发布、P2 追加及 SAU 混合发布还需比较审核指纹、目标集合、原批次、inbox/outbox、尝试次数和重放行为。下例仅覆盖小红书、快手两个合成 SAU 目标，使用固定探针和空凭据；不验证 Bilibili 与 SAU 联合发布或真实浏览器登录。
- **模型与知识库**：区分请求拒绝、文件预检、实际写入和最终回执。拒绝时检查无残留、无模型调用、无新增数据。批量导入核对过滤后的行号、跳过数、错误与成功 ID；向量绑定核对维度、有限值、文本摘要和失败时的空向量语义。纯数据驱动不证明 SQL 或模型执行成功。

SAU 例子还需要 `strace` 和第 3 节的网络隔离条件。驱动为 `EXCLUDE_FROM_ALL`，必须单独编译，并与测试主程序位于同一目录：

```sh
cmake --build "$build" --target vr_sau_mixed_admission_driver vr_sau_mixed_fixture_probe -j1 &&
unshare -n -- sh -c 'ip link set lo up && python3 -B backend/c/tests/sau_mixed_admission_fixture.py --fixture-netns'
```

若只改了解压或向量序列化，可离线编译小型 Rust 对照程序，无需启动数据库。先用同一工具链准备 `rustc` 和匹配的本地依赖，变量值均为绝对路径：

```sh
# ZIP 与 UUID 的 rlib 必须同目录；BZIP2 变量指向含 libbz2.a 的目录。
VIDEOROLL_ZIP_RLIB=/path/to/deps/libzip-HASH.rlib \
VIDEOROLL_UUID_RLIB=/path/to/deps/libuuid-HASH.rlib \
VIDEOROLL_BZIP2_NATIVE_DIR=/path/to/native \
python3 -B backend/c/tests/whisper_zip_fixture_differential.py "$build/vr_whisper_zip_fixture_test"

# 用同组依赖的实际文件替换示例路径。
cmake --build "$build" --target vr_knowledge_vector_bind_test -j1 &&
VIDEOROLL_SERDE_JSON_RLIB=/path/to/deps/libserde_json-HASH.rlib \
VIDEOROLL_SHA2_RLIB=/path/to/deps/libsha2-HASH.rlib \
VIDEOROLL_HEX_RLIB=/path/to/deps/libhex-HASH.rlib \
python3 -B backend/c/tests/knowledge_vector_bind_differential.py "$build/vr_knowledge_vector_bind_test"
```

需要复验整个构建链时，[构建基线工具](../tools/build_baseline.py) 支持 `--zip`、`--uuid`、`--bz2`（这里传静态库文件本身）与可选 `--libzip-root`。它会复制源码、构建、执行 ZIP 差分并启动一次性数据库和 API 探测，不是纯编译命令。

## 5. CPU 渲染基线与失败记录

```sh
python3 -B backend/c/tests/cpu_render_baseline.py \
  --rust-binary "$VIDEOROLL_RUST_TEST_BINARY" --c-binary "$VIDEOROLL_C_TEST_BINARY" \
  --iterations 3 --warmups 1 --cpu-count 1
```

[基线脚本](cpu_render_baseline.py) 交替运行两端，固定可用 CPU、合成输入、双语字幕与编码配置。先比工作流成功事件、资产引用、回执摘要、帧时序与 `framemd5`、解码音频和 ASS，再读标准输出 JSON。无需强求 MP4 容器逐字节相同。墙钟含进程启动、领取、探测、渲染和结算，不含建库与预热；`wait4` 最大 RSS 不是进程树同时驻留总量。三轮测量的 p95 就是最大样本，不能推断线上并发吞吐或 GPU 性能。

报告中保留源码版本、二进制摘要、构建开关、镜像 ID、工具版本、实际命令、退出码和首个不一致项。区分未运行、前提不满足、断言失败和通过；不要把旧构建结果标为当前源码实测。异常退出后只核查本次夹具的容器标识、临时目录及日志，切勿批量清理共享资源或附上令牌、Cookie 和数据库转储。
