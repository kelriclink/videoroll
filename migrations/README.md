# PostgreSQL 初始化、升级与恢复

**先确认目标库和备份，再执行写入。** 从仓库或发布物根目录操作，将对应版本的 `videoroll-v2` 加入 `PATH`，安全加载[部署环境](../deploy/rust-native/videoroll.env.example)。`DATABASE_URL` 使用 `postgresql://`，不要把凭据写进命令历史。数据库和备份可能包含可恢复的平台凭据，须限制访问，禁止提交。

## 选择迁移路径

下表针对空库初始化和 Rust 的迁移流程。已有 PostgreSQL 18、SQLx 43 条基线且要部署 C 后端时，按 [C 发布手册](../deploy/c/README.md)核对增量和校验值。不要在同一变更窗口并发运行两套迁移工具。

| 目标 | 执行顺序 |
|---|---|
| 新空库 | 安装 pgvector，在目标库由有权限的用户执行 `CREATE EXTENSION IF NOT EXISTS vector;`。先做步骤 1，再做步骤 2、3。 |
| 首次接管旧 Python 库 | 先在副本演练步骤 1–3。正式切换前停掉新旧生产者、消费者、远程执行器，备份数据库与媒体，再按同一顺序操作。 |
| 已迁移的 Rust 库 | 先备份并安排停写窗口，按 SQLx 记录执行步骤 2、3；不要重新初始化历史表。 |

### 1. 建立或升级历史业务表（Alembic）

使用独立虚拟环境，以下命令最后一步会改库：

```bash
python3 -m venv .venv-migrations
. .venv-migrations/bin/activate
python -m pip install -r migrations/requirements.txt
python -m alembic -c alembic.ini upgrade head
```

### 2. 应用 Rust 迁移（SQLx）

执行 `videoroll-v2 migrate`。systemd 不自动迁移。遇到版本或校验和不符时停止切换，核对发布版本和迁移记录，不要手改校验和。

### 3. 核查所有权与投递

先运行只读检查：

```bash
videoroll-v2 task-ownership-audit --limit 100
videoroll-v2 outbox-audit
```

- 用 `--after <UUID>` 逐页核对历史任务。确认所有执行器已停止后，才可用 `videoroll-v2 task-ownership-adopt --task <UUID> --quiesced` 接管指定任务。仅对外部核实已停止的运行传 `--stopped-run <UUID>`；仅在媒体已验证且确需恢复时加 `--resume`。
- `videoroll-v2 outbox-adopt --quiesced` 会写库，只接管可证明未触发且兼容的事件。仅在本库的原生 SAU 已就绪时加 `--sau-ready`。**回执未知先查平台，禁止盲目重投。**
- 重跑审计，执行 `videoroll-v2 outbox-audit --require-ready` 和 `videoroll-v2 standalone-preflight`。有阻断项就停下核查；首次切换不得加 `--startup`。通过后按[部署指南](../deploy/rust-native/README.md)验收。

## 灾难恢复

1. 保持所有执行器停止，将 PostgreSQL 备份恢复到**另一个空库**，配对恢复同一时间点的媒体和配音引擎状态。确认加载的是恢复库配置，不要覆盖原库。
2. 核对任务、资产、租约及平台回执；仅剩数据库时，缺失媒体的任务留给人工处理。按恢复库的版本选择迁移路径，完成审计与预检再恢复消费。
3. 以下工具默认只预览，审阅结果并备份后才可加 `--execute`：
   - `python migrations/db_only_recovery.py` 仅供旧版离线恢复；执行会作废旧执行记录，`--preserve-files` 保留文件索引。工具拒绝已做 SQLx 迁移的库，不能用于 Rust 恢复。
   - `python migrations/flatten_playout_media.py` 用 `PLAYOUT_MEDIA_ROOT` 指定媒体根目录。执行时建立硬链接、更新索引，保留历史播放列表依赖的旧路径。
