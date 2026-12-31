# 同步 YouTube 下载准入

`POST /api/v1/tasks/{task_id}/actions/youtube_download` 保留同步下载和原成功响应。对需要新下载的请求，共用下载领取逻辑先取得 `videoroll:v2:job-claim` 事务锁，再检查全局暂停及下载容量。任务状态变更、下载专用工作流、新任务和重启事件，与 lease、领取次数及 `job.claimed` 事件在同一事务提交；提交确认后 HTTP 线程才运行下载器。准入拒绝返回 `409 / YOUTUBE_DOWNLOAD_IN_PROGRESS`，不留下新工作流、任务状态变更或待领取的 job。

常驻下载 Worker 的消费范围没有变更。同步操作不写 `manual_download_enqueued`；此前版本已留下的孤立 `pending` job 不会被本修复自动重新执行或删除，仍需单独核对和处置。

[HTTP 回归](../tests/task_youtube_download.py)仅针对一次性 `pgvector/pgvector:pg18`，先加载 `rust/tests/bootstrap_legacy_for_integration.sql` 与按文件名排序的 `rust/migrations/*.sql`。向脚本提供该隔离库的 `DATABASE_URL`、容器名 `VIDEOROLL_C_TEST_POSTGRES` 和已构建的 `VIDEOROLL_C_TEST_BINARY`。测试用离线下载/探测夹具，验证暂停、容量满、领取锁忙、创建后不可领取、领取事件丢失均无持久化副作用，并验证同一任务重试只创建一代工作流、消耗一次下载尝试。
