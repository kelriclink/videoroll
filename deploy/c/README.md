# C 后端发布：从暂存到切流

适用于 PostgreSQL 18、已有 SQLx 43 条基线、API 与五个 C 消费者同机的部署。**不是空库初始化，也不安装外部运行时。** 从仓库根目录执行，任一步失败即停止。生产迁移、切流、解除暂停与投稿分别审批；保留上版完整目录、配置、单元及流量入口。

## 1. 构建和运行身份预检

```sh
set -eu
bin=/opt/videoroll/releases/r7/bin   # 仅示例；父目录已创建，bin 必须不存在
sh deploy/c/stage.sh /path/to/build "$bin"
```

[构建脚本](../../backend/c/tools/build-backend.sh)使用 CMake/Ninja，当前指定 `Debug`，先确认符合发布要求。[stage.sh](stage.sh) 整套暂存 `videoroll-c`、`videoroll-c-inference`、`scripts/native/{cuda_asr,gpu_cooperative}.py` 和 `preflight.py`。不要单独复制 API 或混用旧推理程序。保持 `VIDEOROLL_C_INFERENCE` 未设置以测试同目录查找；确需覆盖时用绝对路径。

按 `subtitle.asr` 和[字幕单元](../systemd/videoroll-c-subtitle-worker.service)调整以下示例。使用服务用户、实际环境和 `video`、`render` 附加组，不能用 root 的设备权限代替。非默认运行时同步设置 `VIDEOROLL_V2_OPENVINO_RUNTIME`、`VIDEOROLL_V2_SILERO_RUNTIME`，核实 GPU 映射。

```sh
runuser -u videoroll -- env SUBTITLE_WHISPER_MODEL_DIR=/DATA/videoroll/data/models/whisper \
  INTEL_GPU_RENDER_DEVICE=/dev/dri/renderD128 VIDEOROLL_C_PREFLIGHT_DEVICE=GPU.0 \
  VIDEOROLL_C_PREFLIGHT_MODEL=whisper-large-v3-int8-ov /usr/bin/python3 "$bin/preflight.py"
```

[预检](preflight.py)验证推理协议、GenAI 动态库、模型结构与权重边界、设备枚举、已配置节点的读写权限及 Silero 静音检测。字幕服务每次启动都会复查；显示 `PASS` 仍不代表真实识别通过。

## 2. 隔离演练与只读盘点

在测试机准备 Docker、本地 `pgvector/pgvector:pg18` 镜像、可用 GPU 和支持 `flite`、`libx264` 的 FFmpeg。保持 Python 断言启用。以下测试会写入各自的临时库，禁止使用生产库、凭据或存储。

```sh
python3 -B backend/c/tests/deploy_reliability_isolated.py "$bin/videoroll-c"
python3 -B deploy/c/smoke.py "$bin/videoroll-c"
VIDEOROLL_C_TEST_BINARY="$bin/videoroll-c" \
VIDEOROLL_C_TEST_OPENVINO_MODEL=/DATA/videoroll/data/models/whisper/whisper-large-v3-int8-ov \
VIDEOROLL_C_TEST_OPENVINO_DEVICE=GPU.0 python3 backend/c/tests/subtitle_openvino_worker.py
```

[部署回归](../../backend/c/tests/deploy_reliability_isolated.py)需要 `unshare -n` 权限、`ip` 和本机 Docker socket；它用私有 PG18、回环 ASR 替身和五个常驻角色，验证任务控制持锁时 `/health` 可用、断连、队列满、停机，以及字幕末次执行中断后的耗尽收敛。无需 GPU，不替代真实识别。

[冒烟测试](smoke.py)模拟已有状态索引，连续应用两次迁移，验证任务读写、缺表缺列与离线下载结算。它检查配音和发布缺少开关时退出 2，按默认 skip 配置启动五个消费者，确认持续轮询数据库后才检查 `/ready`；逐一停止须退出 0、就绪变为 503，重启并稳定轮询后恢复 200。[真实识别测试](../../backend/c/tests/subtitle_openvino_worker.py)检查语音识别、SRT/ASS、检查点及渲染入队。

核实目标容器、库和应用角色后，在获准盘点的环境定义以下函数。`check` 只读检查 PG 主版本、基线字段、历史及已登记增量的 SHA-384，拒绝未知、失败或被改写的迁移。另按 [Worker 手册](../workers/README.md)审计队列与排序规则。

```sh
schema() { python3 deploy/c/schema.py "$1" --container postgres --database videoroll --user videoroll; }
schema check
```

## 3. 生产变更窗口（需另行批准）

确认备份可恢复，核实目标容器、库、应用角色和数据库告警（包括 collation 版本差异）；暂停其他迁移工具，禁止并发 SQLx 升级。仅获批准后在原会话运行：

```sh
schema check && schema apply && schema verify
```

[schema.py](schema.py) 固定接受[迁移目录](../../rust/migrations/)中 43 条基线及 161–163。`apply` 的会话锁只串行化本工具；两项并发索引和 `task_media_summary` 建表不在同一事务。核对索引定义与有效/就绪标志、列类型和非空性、主外键及权限后，才在事务中登记 SQLx 版本与校验和。`verify` 只读复查对象和 46 条记录。

中断可能已留下部分对象。先检查再重跑；发现无效索引、同名异构对象或新增迁移，停止并交 DBA 复核，不手工补账或删对象。

## 4. 候选验证与切流

1. 确认全局暂停，停旧消费者、禁用其自启并等待租约安全释放。让 `/opt/videoroll/bin` 指向完整候选，保留其他既有伴随工具。先启动不接流量的候选 API，再按 [Worker 手册](../workers/README.md)逐个启动已审核角色。不要以 `/ready` 成功作为启动消费者的条件。
2. 在 **API 环境**设置 `VIDEOROLL_C_WORKER_PID_ROOT=/run`。API 须与消费者共享 PID 命名空间，可读 `/run/videoroll-c-<角色>-worker/pid` 及 `/proc/<pid>/cmdline`。独立 API 主机应取消此变量而非设为空；此时不会检查远端消费者。
3. `/health` 只反映连接池。[就绪探针](../../backend/c/src/http/server.c)检查业务表与关键字段；开启本机检查时还要求推理程序、OpenVINO 和五个对应进程可用。它不执行识别，也不证明能领取任务。候选 `/ready`、获授权的 `GET /api/v1/tasks?limit=25` 和 `GET /api/v1/tasks/<已知任务 UUID>` 均返回 200，且数据符合预期，才允许切流。角色未获准启动则推迟切流，不绕过检查。
4. **回退**：失败时保持或恢复旧流量，重新确认暂停；按逆序停用新消费者，核清在途副作用和租约，再恢复旧版目录、配置、单元与原消费者。禁止两套并跑，不随应用回退删除新增表或索引。复查后另行批准解除暂停。
