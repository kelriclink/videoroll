# C API 存储设置 524 排查

## 实际请求

- 存储页打开/刷新：`GET /api/v1/settings/storage?include_capabilities=true`。
- 保存：`PUT /api/v1/settings/storage`，成功后重新 GET。
- 用户确认手动清理：`POST /api/v1/maintenance/storage/cleanup-terminal`，处理期间每两秒 GET 同路径取进度；成功后重新 GET 保留策略。
- `GET /api/v1/system/overview` 不由存储页发起，作为并发对照。保留策略只读 `app_settings`；capabilities 由数据库设置、环境开关和运行配置组成，没有文件遍历。清理进度读同表另一行。真正的遍历/删除由手动清理工作线程或定时清理进程执行，不在页面初始调用路径上。本机生产 `objects` 顶层只读抽样为 14 项、约 12ms（并非递归性能结论）。

## 可复现故障及修复

基线 C API 的 GET/PUT 在 libwebsockets 服务线程上同步跑 PostgreSQL。隔离 PG18 上持有 `app_settings` 表级 `ACCESS EXCLUSIVE` 锁（GET）或 `storage.retention` 行级 `FOR UPDATE` 锁（PUT）时，观察到目标连接在 `pg_stat_activity` 等锁；不依赖 PostgreSQL 的 `/health` 也无法在 101s 探针期限内返回（两种锁分别独立复现）。这不是正常查询过慢，而是数据库等待占住了整个服务线程。

GET/PUT 复用现有 pthread 延迟响应机制，独享两个工作槽，达到配额立即 503；SQL 使用事务级 `lock_timeout=1s`、`statement_timeout=3s`。遇锁或数据库暂时不可用返回 503。解析、权限、原有响应字段不变。HTTP 工作等待上限为 20s；它不是 libpq 的网络取消边界。数据库连接/网络故障仍可能占用工作槽，但不会因这两个 handler 阻塞 libwebsockets。

```sh
sh backend/c/tools/build-backend.sh /tmp/vr-c-524
VIDEOROLL_C_TEST_BINARY=/tmp/vr-c-524/videoroll-c python3 backend/c/tests/storage_http_lock_isolated.py
# 可选：用修复前构建验证超过 100 秒的基线（约 3.5 分钟）
VIDEOROLL_C_TEST_BINARY=/path/to/baseline/videoroll-c python3 backend/c/tests/storage_http_lock_isolated.py --baseline --baseline-timeout 101
```

修复后，隔离环境中两种锁等待时 `/health` 均约 2ms 返回 200；保留策略 GET/PUT 分别约 2.03s、1.01s 返回 503。表级锁也会直接挡住清理进度的 SQL，因此该进度请求独立在约 3.01s 返回原有 500；行锁时进度 23ms 返回 200。正常三路混合并发每路 12 次均为 200，存储/进度/概览最大耗时分别为 24/24/83ms。

## 生产证据与遗留风险

- 2026-12-31 09:23:10 CST 服务停止，09:23:59 CST 新进程启动；09:28:16 CST 的 524 晚于启动 4 分 17 秒，不在已知停机窗口内。请求级记录缺失，不能判断生产那一次究竟由数据库锁、其他同步 handler 或部署后的影响触发；以上复现证明的是一种可触发 524 的机制，不是历史请求的唯一归因。
- **高：** 仍有其他同步 handler（例如认证中的密码计算和 DB 访问）及共享 DB 池，可能再次阻塞服务线程。建议分批迁移到有独立配额和限时的 worker，加入服务循环延迟和 DB 池等待观测。本次不改认证或全局线程模型。
- **中：** 手动清理 POST 已在工作线程，origin 仍持有长同步 HTTP 事务；大批次可能只让本次清理响应超过代理阈值。未对生产做实际删除，也未宣称修复该 POST 合同；建议后续拆为异步接受、轮询最终状态/结果。
- **中：** 建议在 nginx 增加不含令牌、Cookie 或完整查询串的采样/慢请求计时日志（路径、状态、请求与上游时长、CF Ray），以便与 PostgreSQL 等待和部署记录对齐。
