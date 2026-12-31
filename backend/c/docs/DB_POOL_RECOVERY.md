# 常驻 HTTP 数据库连接池恢复

启动仍要求 `DATABASE_URL` 可用。常驻 HTTP 角色启动后由池的单个维护线程检查空闲连接和补建空槽；失败或未离开事务的连接仍会被隔离，不回池，也不会重放查询、事务或提交。旧会话的 prepared statement 缓存在退役时清除。维护线程按单调时钟限速，每次补连完成后至少间隔 1 秒再尝试下一条；拨号不持有池锁。非 HTTP 调用方仍沿用原有开池方式。

有数据库的 HTTP 角色通过 `/health` 响应头 `X-VideoRoll-DB-Available` 报告当前可借用的空闲会话数。池内没有已知可用或已借出的会话时返回 HTTP 503；健康时原 JSON 不变。全部会话被借出时，空闲数可以为 0，但探针仍可返回 200，避免把短暂饱和误判成数据库故障。DB-free Egress 健康探针保持不变。`/health` 不执行 SQL，也不测网络黑洞；正在使用或尚未报告断开的会话可能要到后续 I/O 才被识别。Orchestrator 的 `/ready` 保留原有同步 `SELECT 1` 检查。

## 隔离重启验证

在仓库根目录执行；需要 Linux、Python 3、可用 Docker 及本地缓存的 `pgvector/pgvector:pg18` 镜像，不需要配置生产变量或预启动数据库：

```sh
sh backend/c/tools/build-backend.sh /tmp/vr-db-pool-build
python3 -B backend/c/tests/db_pool_recovery.py /tmp/vr-db-pool-build/videoroll-c
```

夹具只使用临时存储、无网络的 Docker 容器、私有 PostgreSQL Unix socket 和随机回环 HTTP 端口；用 `docker stop`、`docker start` 拆分重启以确认停机窗口。测试断言 API PID 不变，`/health` 由 200（12 空闲）变为 503（0 空闲）再恢复 200（12 空闲），且 `/ready` 在重启前后都执行 SQL 成功。在数据库重新启动和池补满之间，夹具不发 HTTP 请求，只用独立的 `psql` 观察 PostgreSQL 会话，断言 12 个会话分批建立而非同时拨号。
