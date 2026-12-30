# HTTP 501 分支处置

口径：按 `763aa7fa^` 的 `src/http/server.c` 中八处 **not migrated yet 文案来源**计，不按调用次数或 URL 数计。A 已实现，B 当前白名单下不可达，C 共用状态映射或显式配置限制。原始行号用于追溯；现在的定位以函数名为准。不是全仓消灭 HTTP 501 的声明。

| # | 原位置 | 类别 | 证据 / 处置 |
|---|---|---|---|
| 1 | 380 `workdir_publication_response` | C | 仅当上游已经返回 501 时做脱敏映射，不是路由选择器；不把上游未支持伪装为成功。 |
| 2 | 2999 `alerts_handler` | B | 唯一调用点 `dispatch_request` 只交入 `get_alerts`、`post_alert_report`、`post_alert_scan`、`acknowledge_alert`、`resolve_alert`，均有分支。 |
| 3 | 3106 `ai_usage_handler` | B | 只交入 `get_ai_usage`、`get_ai_usage_pricing`、`put_ai_usage_pricing`，三个分支均已处理。 |
| 4 | 3229 `management_handler` | B | 只交入 `recent_native_jobs`、`connection`、`update_connection`，三个分支均已处理。 |
| 5 | 4235 `render_management_handler` | B | 白名单仅 `workers/enrollments/executions/execution/protocol`、`create_enrollment/revoke_worker/cancel/requeue`、`control_worker/control_device`、`revoke_enrollment`；读、创建/操作、控制、撤销均有分支。 |
| 6 | 6626 `sau_native_import_disabled` 共享 hold | A | `763aa7fa`：按 Rust 顺序检查路径 UTF-8 和 multipart boundary，非法 400、合法但禁用 409；没有开放导入。 |
| 7 | 7085 `dispatch_request` 内部服务末尾 | C | `vr_legacy_route_find_in_service` 按角色限定契约；共用未分发保护，不是独立业务接口。内部 publisher 的 `recommend_archive_type`/`publish` 原本已接 JSON；不能用内部路径的成功断言公开网关已实现。 |
| 8 | 8027 `dispatch_request` 公开端末尾 | A | 已知误入项：`fd158f65` 桌面授权 GET/HEAD（仅管理员 Cookie）；`b2e7acd3` 两个 Bili POST 和非法执行 ID 上传；同提交将 SAU 两条限制移至明确拒绝（下表 C）。通用保护保留，未来契约扩展仍须复审。 |

## 另列显式状态与五个缺口

| 路由 / 来源 | 类别 | 规则 |
|---|---|---|
| `POST /api/v1/bilibili/archive/type/recommend` | A | 精确 publisher 合约优先，原先仅浏览器通配分支调用 JSON；`b2e7acd3` 在认证后也交入 `bilibili_json_handler`。错误 MIME、坏 JSON、无 Cookie 的 `{}` 分别为 415、400、400。 |
| `POST /api/v1/bilibili/publish` | A | 同提交、同入口；上述输入分别为 415、400、422（缺 task_id）。C 的 JSON 解析/反序列化错误省略 Rust 行列等后缀，非逐字节一致。 |
| `POST /api/v1/render-workers/v1/executions/{id}/output` | A | `b2e7acd3` 先匹配路径形状再做 `Path<Uuid>` 等效提取。非法 ID 在鉴权和 multipart 之前返回 400 text/plain，未读 body 提前关闭。Rust `remote_render/routes.rs` 只挂 `/render-workers/v1` 和 `/api/render-workers/v1`，本机 Rust `/api/v1` 兼容禁用为 404；与 Rust **原生路径**比较，C 另测 `/api/v1` 别名。 |
| `POST /api/v1/settings/publish/social/accounts/{id}/check` | C | CMake `VR_WITH_SAU_CHECK_PROXY` 默认 OFF，明确 501 指出开关；ON 仍走原校验和代理。独立原生服务 `VIDEOROLL_C_SAU_EXTERNAL_CHECKER=true` 并非网关编译开关。 |
| `DELETE /api/v1/settings/publish/social/accounts/{id}` | C | 不合格明确 501 `requires a trusted Unix ingress`；合格才调用原 handler。见下方入口条件。 |
| 其他已有显式 501 | C | 网关 import 要 `VIDEOROLL_C_SAU_IMPORT_PROXY=true`；原生导入另看 `VIDEOROLL_C_SAU_NATIVE_IMPORT=true`；原生登录取消看 `VIDEOROLL_C_SAU_LOGIN_CANCEL=true`。原生删除同样要求可信入口。Bili 命名账号的 400/409/501 分支仅透传已有服务状态和格式化 detail，不创建新路由。 |

删除条件见 [sau_delete_ingress.inc](../src/http/sau_delete_ingress.inc) 与 [入口说明](SAU_ACCOUNT_DELETE.md)：`VR_HAVE_SAU_DELETE_INGRESS` 由 Linux、SO_PEERCRED、LWS Unix socket/custom headers/uncommon headers 能力决定，不是可直接打开的运行时开关。`VIDEOROLL_V2_HTTP_SOCKET` 必须是独占文件系统 socket，`VIDEOROLL_C_SAU_DELETE_PROXY_UID` 必须为不同于服务进程的非 root UID；校验实际 peer、唯一 `X-Videoroll-Original-Method: DELETE` 和与规范路径相等的唯一 `X-Videoroll-Original-Target`，要求小写连字符 UUID、无查询、无正文（CL 缺失或单个 0），无 TE/Expect/Upgrade。TCP 伪造头不够。未修改这些校验。

[双 API 回归](../tests/handler_501_differential.py)使用默认构建、隔离 PG18、测试内部 token；SAU 只断言 C 拒绝原因，不假称开启代理或执行真实发布。另见[桌面授权回归](../tests/http_handler_fallback_differential.py)和[复跑命令](CLAIM_CLEANUP_PARITY.md)。
