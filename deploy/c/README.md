# C / OpenVINO 发布门禁（PG18，SQLx 43 → 161–163）

从仓库根目录执行。每步必须成功；不自动重启服务、修改流量或操作生产数据。此流程只覆盖 C 后端及同机五消费者，不替换其他服务依赖。保留上一整套发布目录用于回退。

## 1. 构建和运行身份预检

```sh
set -eu
bin=/opt/videoroll/releases/r7/bin   # 仅示例；父目录已创建，bin 必须不存在
sh deploy/c/stage.sh /path/to/build "$bin"
```

构建脚本使用 CMake/Ninja；`vr_services` 依赖 `videoroll-c-inference`，无需 Cargo。暂存 `videoroll-c`、`videoroll-c-inference`、`scripts/native/{cuda_asr,gpu_cooperative}.py` 和 `preflight.py`。不要单独复制 API，也不要用旧 `videoroll-native-inference` 替代。使用和服务一致的运行用户、环境和附加组执行以下预检，不能用 root 的设备权限代替。保持 `VIDEOROLL_C_INFERENCE` 未设置，以测试同目录查找；若确需覆盖，只允许绝对路径。

```sh
runuser -u videoroll -- env SUBTITLE_WHISPER_MODEL_DIR=/DATA/videoroll/data/models/whisper \
  INTEL_GPU_RENDER_DEVICE=/dev/dri/renderD128 VIDEOROLL_C_PREFLIGHT_DEVICE=GPU.0 \
  VIDEOROLL_C_PREFLIGHT_MODEL=whisper-large-v3-int8-ov /usr/bin/python3 "$bin/preflight.py"
```

示例匹配本轮 `subtitle.asr`；变更模型、设备、OpenVINO/Silero 根目录或映射时同步 unit 环境和预检。详细配置见 [ASR_WORKER](../../backend/c/docs/ASR_WORKER.md)。字幕 unit 在每次启动时重复预检。

## 2. 只读盘点与隔离演练

```sh
schema() { python3 deploy/c/schema.py "$1" --container postgres --database videoroll --user videoroll; }
schema check
python3 -B deploy/c/smoke.py "$bin/videoroll-c"
VIDEOROLL_C_TEST_BINARY="$bin/videoroll-c" \
VIDEOROLL_C_TEST_OPENVINO_MODEL=/DATA/videoroll/data/models/whisper/whisper-large-v3-int8-ov \
VIDEOROLL_C_TEST_OPENVINO_DEVICE=GPU.0 python3 backend/c/tests/subtitle_openvino_worker.py
```

`check` 只读校验 PostgreSQL 18、基线字段、43 条历史 SQLx SHA384、已登记增量及失败/未知版本。`smoke.py` 独立创建随机 Docker PG18（本机已有 `pgvector/pgvector:pg18`，不拉镜像），模拟 43 + 已有状态索引，应用两次、校验，再用候选 API 测创建、列表、详情、隐藏/恢复表、缺字段、消费者缺失/存活/退出及离线下载结算。真实 ASR 测试另建隔离库。不要把写入型测试指向生产。

## 3. 生产变更窗口（需另行批准）

确认备份可恢复，核实目标容器、库、应用角色和数据库告警（包括 collation 版本差异）；暂停其他迁移工具，禁止并发 SQLx 升级。仅获批准后在原会话运行：

```sh
schema check
schema apply
schema verify
```

`apply` 独立执行仓库中的 161/162 并发索引和 163 摘要表，不包在同一事务；会话锁串行化本工具。检查索引定义及 `indisvalid/indisready`、列类型/空值、主外键和权限后，才在事务内登记 SQLx 版本及原文校验和。`verify` 只读复验。中断后可重跑；若存在同名异构表或无效索引，停止切流并由 DBA 评估修复，脚本不自动删表或删索引。此门禁固定到本轮迁移集合；增加新迁移时须重新审核。

## 4. 候选验证与切流

停旧消费者、等待租约安全释放，再将完整目录提供给 unit 的 `/opt/videoroll/bin`（同时保留其他既有伴随工具）。在**候选 API 环境**设置 `VIDEOROLL_C_WORKER_PID_ROOT=/run`，先启动不接流量的 API，再启动新版五个 worker。不可用 `/ready` 作为启动 worker 的前提。每个 unit 向 `/run/videoroll-c-<role>-worker/pid` 写入 MAINPID；API 需要同一 PID 命名空间且可读这些文件和 `/proc/<pid>/cmdline`。

`/health` 仍只反映连接池。`/ready` 总是校验业务表及关键字段；设置上述变量后还检查本机推理程序、OpenVINO GenAI 和五个对应角色的进程，不在请求线程启动推理。未设置适用于独立 API 主机，不检测远端 worker。PID 存活不代表吞吐量或具体工作流可被领取。候选 `/ready`、带授权的任务列表和已知任务详情均为 200 后才切流；任何失败保留旧流量，必要时停新消费者、回退整套程序并恢复旧消费者，不回滚新增表或并发索引。
