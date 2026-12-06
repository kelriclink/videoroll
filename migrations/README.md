# 数据库初始化与恢复

从仓库或发布物根目录运行。迁移工具使用独立虚拟环境安装 `migrations/requirements.txt`。将 DATABASE_URL 配置为目标 PostgreSQL 数据库，并加载与部署匹配的 Rust 配置。

- 空库先确保服务器已安装 pgvector，在目标库启用 vector 扩展，然后执行 `python -m alembic -c alembic.ini upgrade head` 建立历史业务表，接着执行 `videoroll-v2 migrate`。两步完成后执行 `videoroll-v2 standalone-preflight`。
- 已初始化的 Rust 库按 SQLx 迁移记录执行 `videoroll-v2 migrate`。从旧 Python 库首次升级时，停止旧消费者，备份并在副本先运行 Alembic、SQLx 及所有权核查。处理未决回执后再启动消费者。
- Rust 灾难恢复使用 PostgreSQL 备份恢复到新建空库，配对恢复同一时间点的媒体目录和配音引擎状态。启动前核对任务、资产、队列租约和发布回执。外部已接收但回执未知的任务先查平台。仅剩数据库时，将缺失媒体的作业留给人工核查。
- `python migrations/db_only_recovery.py` 用于进入 Rust 之前的原版离线灾备，可预览。执行模式会作废旧执行记录；使用 `--preserve-files` 保留文件索引。该工具拒绝处理已运行 SQLx 迁移的库。
- `python migrations/flatten_playout_media.py` 默认预览，用 PLAYOUT_MEDIA_ROOT 指定媒体目录；显式执行时保留旧路径供历史播放列表使用。
