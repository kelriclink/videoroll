# 常驻媒体 Worker 的耗尽清理时限

下载、本地与远程渲染、常驻 YouDub 在领单前清理最后一次尝试已过期的任务。候选扫描和逐项清理均设置事务局部 `lock_timeout=1s`（每次锁获取）及 `statement_timeout=3s`（每条语句）；不改变正常领单的会话设置。连接池的 10 秒取连接时限不是 SQL 执行时限。

清理仍按 Task → Workflow → Job 的顺序加锁并重新检查资格。首次清理错误即结束本轮维护，不为后续候选重复等待；已经提交的清理保留，失败的清理回滚，未处理任务留待下轮。若单连接池仍有可用连接，Worker 记录 `exhausted cleanup deferred` 后尝试正常领单；否则进入既有的重连分支。日志区分 PostgreSQL 锁忙（`55P03`）、语句取消（`57014`，包括 statement timeout）和其他维护错误。

这不是整轮墙钟截止时间：多个成功语句仍可累加，长期卡在队首的异常任务可以推迟后续清理，SQL 超时也不覆盖客户端网络断流。此改动不为其他恢复或派发路径加时限；若正常领单也依赖同一受阻关系，清理延期不能解除该锁。

## 隔离回归

从仓库根运行（需要本机 Docker、缓存的 `pgvector/pgvector:pg18` 和 FFmpeg）：

```sh
sh backend/c/tools/build-backend.sh /4t/vr-db-budget-build
VIDEOROLL_C_TEST_BINARY=/4t/vr-db-budget-build/videoroll-c \
  python3 backend/c/tests/worker_exhausted_db_budget.py
```

[回归脚本](../tests/worker_exhausted_db_budget.py) 通过 `pg_stat_activity` 确认常驻 Worker 确实卡在清理中，然后验证它在另一事务仍持有行锁时能领正常单。另用测试触发器让清理在事务末尾超时，检查已执行的修改全部回滚。两例都核对 PostgreSQL 后端 PID 未变、且解除阻塞后的失败事件只落库一次。
