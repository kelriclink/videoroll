# Orchestrator settings / operations / system / task reads：生产契约审查

基线 `47eec3b8`，确认的是代码中的触发条件；除验证一节列明的内容外，不代表在生产实例复现，也不把安全收紧视为应该直接移植的 bug。优先级：高＝常规操作或迁移数据下整个功能 5xx/不可用；中＝特定部署或数据下信息缺失、误导、错误操作；低＝主要影响异常请求兼容。

| 优先级 / 状态 | 端点或功能 | C / Rust 有何不同；生产触发与影响 |
| --- | --- | --- |
| 高 / 已修 | `PUT` → `GET /operations/ai-usage/pricing` | C 以 `%.17g` 持久化浮点，GET 拒绝超过 15 个数字的十进制；设置页面保存常用 `0.1` 可返回 200，刷新却 500。Rust 写最短表示并正常读回。修复两侧：C 用共享最短表示写入，GET 复用 serde 兼容解析，现有 C 生成数据不用迁移。 |
| 中 / 已修 | `GET /operations/ai-usage/pricing` | 对人工导入/历史数据，C 对较大整数、长小数、较大有限数返回 500；Rust 将整数或十进制解析为其 `Value` 数字。保留独立的 2 MiB 读取预算；非法的递归深度或超出浮点范围仍 500。 |
| 中 / 已修 | `GET /settings/storage?include_capabilities=true` | 基线已有完整 capability 对象，不重报为缺字段。基线将 LWS 短缓冲的失败当作参数不存在（可被前置较长 query fragment 触发），可返回 200 却缺对象；Rust 正常读取允许的布尔值。C 现扫描实际参数，保留普通 GET/false 的旧 DTO。 |
| 低 / 已修 | `GET /settings/storage` query 拒绝 | C 以前可接受首个重复字段、遗漏没有等号或过长的值，还使用 JSON `detail`；Rust 的 Axum `Query` 对重复/坏布尔是 400 `text/plain; charset=utf-8`。 |
| 高 / 待发布审查 | `POST /settings/publish/social/accounts/{id}/check` | Rust 配置 sidecar 后直接代理；C 的 `VR_WITH_SAU_CHECK_PROXY` 默认 OFF，默认构建中点击重新检查固定得到 501。开关打开与可信 ingress 限制仍需逐部署验收。 |
| 高 / 待发布审查 | `POST /settings/publish/social/accounts/{platform}` | Rust 已接收 multipart 帐号名 + ≤1 MiB JSON 对象并转发；C 未设 `VIDEOROLL_C_SAU_IMPORT_PROXY=true` 会固定 501 `C SAU account import proxy not enabled`。仅测账号列表或 health 会漏掉。保持原来的凭据入口保护，不在本提交改。 |
| 高 / 待发布审查 | `DELETE /settings/publish/social/accounts/{id}` | Rust 配置 sidecar 后有代理路径；C 仍要求受信 Unix ingress，默认 TCP API 与同网段代理配置可能拿到 501。不可为了兼容直接取消限制。 |
| 中 / 待部署验证 | `GET /system/overview` → `local_render.online/accepting` | 双端现用 `videoroll-rust-worker.service` 和 `videoroll-rust@worker.service` 探针；只换二进制、沿用同 unit 名则正常，若 C 安装改名或由容器/supervisor 启动，worker 正常工作 UI 仍显示未知（有残留 Rust unit 则可能误报离线）。先确定生产 unit 命名/可观察来源。 |
| 中 / 待资源评审 | `GET /system/resources` → Intel GPU | C 接受实际、major=226 的 DRM 字符设备且拒绝链接；Rust 仅检查匹配路径的 metadata 并读 sysfs。对于特殊 `/dev/dri` 挂载/设备链接，C 可报「未找到渲染设备」、Rust 可读出 Intel 型号。保持更严验证，按目标容器/主机形态实测。 |
| 中 / 待资源评审 | `GET /system/resources` → `cuda_readiness` | Rust 读取固定 `/run` 文件；C 要求目录、文件 root 所有、不可由组或其他用户写入、非符号链接。原 sidecar 按非 root 服务账户发布时会产生 `probe_not_available`。原则上修部署/生产者，而非放宽信任。 |
| 中 / 待任务评审 | `GET /tasks/{id}/dubbing_jobs` | Rust `progress` 取 `as_u64()` 再限 96，非 u64 归 0；C SQL 匹配非负整数外观直接限 96，超过 `u64::MAX` 仍显示 96。写入规范化及 SQL 上界修复应以历史异常行回归。 |
| 中 / 待容量决策 | `GET /tasks`、`/{id}`、`assets`、`subtitle_jobs`、`dubbing_jobs`、`publish_jobs`、`playout-assets` | C 公共任务读取 JSON 聚合后设 4 MiB 硬上限，Rust 用 Vec/Value 无这个响应上限。真实历史任务/大 payload/大量资产比分页空库更易触发整个请求 500；不宜裸删除预算，考虑分页/摘要。AI usage 与告警 feed 同样有 C 响应预算。 |
| 低 / 待修 | `GET /tasks`、`/{id}/dubbing_jobs`、`/{id}/publish_jobs`、`/videos/converted` | 旧 C `query_limit` 可首个重复值胜出、缺值/超长静默取默认，`strtoll` 可吞前导空白；Rust typed `Query` 拒绝这些并返回纯文本。C list 的坏 status 还缺 `invalid input: ` 前缀。`subtitle_jobs` 已使用较严格的独立解析器，可作为修复模板。 |
| 低 / 待修 | `GET /operations/alerts` | C 的 `limit` 走 LWS 短缓冲，异常输入可能被当成缺省或返回应用 JSON；重复 `status/limit/task_id` 取第一个，Rust serde 拒绝重复并返回纯文本。正常 `task_id` 已支持 UUID 规范化，数据投影有时间戳等字段。 |
| 低 / 待修 | `POST /operations/alerts/{id}/ack`、`resolve` | C 仅接受 36 字符 UUID，坏 UUID 给 JSON 400 `invalid UUID`；Rust `Path<Uuid>` 接受 compact/braced/URN 并在解析失败时返回纯文本 400。现成 `read_uuid_from_path` 可复用；正常不存在的 UUID 两端均 404。 |
| 低 / 待修 | `POST /operations/alerts/report` | C typed body 错误用自定义 JSON 422；Rust 对无 JSON Content-Type 给 415、语法错误纯文本 400、字段数据错误纯文本 422。业务上下界与重复事件行为另测，不把 extractor 差异当扫描逻辑缺失。 |
| 低 / 待修 | `GET /operations/ai-usage` | 正常 `hours`/`recent_limit` 都支持，业务越界同用 400 JSON；重复、前导空白、超长或非整数的 extractor 路径仍与 Rust 的纯文本 400 不同。 |
| 低 / 待修 | `PUT /operations/ai-usage/pricing` | C 仍使用 `strtod` 接受某些 Rust `f64::from_str` 拒绝的字符串（如前导 ASCII 空白/十六进制），模型键/价格错误降级为通用 JSON 文案；Rust 保留类型、非负/有限性和模型名错误。需独立测试归一化重名、数值字符串、媒体类型与 serde Value 重复键。 |
| 低 / 待修 | `PUT /settings/storage`、`PUT /settings/review`、`PUT /settings/youtube`、`POST /settings/youtube/test`、`PUT /settings/publish/platforms/{platform}` | Rust 用 `Json` extractor 区分 415/400/422、纯文本；这些 C handlers 多直接自行 parse、返回固定 JSON 错误。正常业务错误 `invalid input:` 不应一并改成纯文本；平台 `enabled` 是 typed，storage/review/YouTube 用 Value，需分别覆盖。 |

## 逐路由核对提示、未发现的假阳性

- `GET /settings/youtube`：代理、cookies 统计/文件状态、兼容与并发开关、首页扫描历史和运行态在 C 的 `build_snapshot` 都有投影；首页手动运行路由已接，不能从 `run` 可用推出计划 tick 或不同运行用户下的代理/cookie 可用。真实代理、cookie 文件、并发异步行为由 services/auth 线验收。
- `GET /settings/dubbing`、`GET/PUT /settings/dubbing/native`、`PUT .../batch`、`.../moss-batch`、`.../provider`、`GET .../jobs/summary`：C 已有 deferred 状态与写入；native PUT 非 JSON 媒体类型有 415。运行目录、实际模型/daemon readiness、旧任务与 native jobs 同屏仍需真实服务下验收，不能用空 fixtures 断言全覆盖。
- `/settings/translate` 是 Web 路由，不是 Rust Orchestrator 的 API；API 为 `/api/v1/subtitle/translate/settings`，另有独立 subtitle service 入口 `/subtitle/translate/settings`。不应为迁移虚增 REST alias。
- `GET/PUT /settings/api` 有公有 token 状态、更新时间和 endpoint/method/header；不涉及密钥内容、认证实现或算法更改。`GET/PUT /settings/review` 与 `GET /tasks/{id}/publish_review` 是不同 contract，后者有指纹确认或 standard unchecked；验收重点是旧缓存 / 真实 SRT / 已保存 metadata 的组合。
- `/settings/publish/platforms` 与 social 不是同一能力：列出/启用配置项不代表 sidecar 帐号操作可用。`health`、账号列表 `platform`、登录会话 POST/GET/DELETE 在 C 有接线，需与受信 sidecar 对照响应和坏请求；未把编译保护移除。
- `POST /operations/alerts/scan` 核心查询限定 Rust-owned 最新一代的 failed/unknown 任务，C 同用旧 ledger；孤立的空库 scan 不能证明已有历史数据会重新打开、正确 resolve。
- Rust/C 均未注册 `/operations/overview` 或 `/operations/queue/pause` 字面路由。真实路径是 `GET /api/v1/system/overview` 和 `PUT /api/v1/subtitle/task_queue/pause`；后者 C 有 route、JSON gate 与持久化控制，支持线上 worker 验收，不应补不存在的旧 alias。
- `/system/overview` SQL 的 `local_render` 在 `failures_1h` 后闭合，`paused` 是顶层。Rust/C 都从顶层读计算 `local_render.accepting`，不存在层级差异；需要验收的是 worker unit 实际可观察性。
- `GET /tasks/{id}` 与 `.../assets`、`.../subtitle_jobs`、`.../dubbing_jobs`、`.../publish_jobs`、`.../playout-assets` 都有原任务可见性和 404 分支。原片标题回退不是缺路由（C 有读取 metadata 文件），但仍依赖存储文件路径和运行身份。`publish_meta` 的 404 `publish_meta not saved` 和 `publish_review` 未检查态是两个不同 UI 分支；批次/P2/SAU 行为交由发布审查，不当成空行回归处理。

## 验证与补测边界

- `sh backend/c/tools/build-backend.sh /tmp/vr-review-settings-build` 成功。
- 临时 PG18、隔离网络命名空间、Rust release 与新构建的 C 进程运行 `backend/c/tests/orchestrator_settings_runtime.py`：10 对真实授权 HTTP 请求一致，检查状态码、Content-Type、DTO、数据库版本与队列计数。涵盖 `include_capabilities` 五个字段、前置无关超长参数、空值/坏值/重复、六种费率和旧 C 写入的长小数。
- `backend/c/tests/ai_pricing_get_differential.py` 对 Rust/C 真实 GET 验证缺省/异形值、数值类型、较大合法值、无效全根 JSONB、读不修改数据库、认证；保留单独体积上限。
- 审查未连接生产数据库、未启动真实 worker/SAU/provider、未测真实 GPU 或 systemd 配置；待修项的源码证据不是生产故障证据。建议独立跑生产形态 smoke：实际运行角色、可信 ingress、带历史任务快照（脱敏）、暂停与实时指标、启用/未启用 sidecar 各一组。

## 切流清单：探针、监控和服务名改名

- [ ] **先锁定部署策略**：如只替换执行文件但沿用现有 unit/监听地址，检查 `systemctl show ... -p LoadState,ActiveState,MainPID,ExecStart` 确认探针看的是 C 进程，不是旧 Rust 残留。若换成 `videoroll-c-*`，在切流前明确是保留 systemd 兼容别名还是修改探针；同一节点不要以残留的已加载旧 unit 模拟别名。
- [ ] **Dashboard worker 探针**：Rust `system_resources.rs`、C `index_echo_status.c::vr_worker_unit_state` 都硬编码 `videoroll-rust-worker.service` 和 `videoroll-rust@worker.service`。新名称上线后，没有兼容别名就需改探针指向。用 `GET /api/v1/system/overview` 验证 worker 真实启动/停止分别产生 `local_render.online=true/false`，暂停后 `accepting=false`；不存在的单元应为 null，不能误当 false。
- [ ] **systemd 依赖和启动闸门**：原 `videoroll-rust.target`、`videoroll-rust-web.service`、`videoroll-rust@.service`、worker drop-in 的 `Requires`/`After`/`PartOf` 引用 Rust 名称；NVIDIA preinit 的 `Before` 指向两种 Rust worker 名。重命名时整体改写或验证别名解析及执行次序，带 GPU 的 worker 还要保留 `render`/`video` 权限与预初始化。
- [ ] **HTTP 就绪和存活**：Web 启动等待 `127.0.0.1:18080/ready`；worker 等它加上 Bilibili `18082`、字幕 `18083`、YouTube `18084`、egress `18086`、SAU `18087` 的 `/health`。C orchestrator 原生兼容 `/health`、`/api/v1/health`、`/ready`（含 DB `SELECT 1`），独立 C HTTP 角色兼容 `GET /health`；沿用端口无需改 URL，换 bind/入口则更新 wait-ready、Nginx upstream `127.0.0.1:18080`、sidecar `VIDEOROLL_V2_SOCIAL_PUBLISHER_URL` 等连接配置。不要用只检查 `/health` 成功代替数据库/上游可用性。
- [ ] **外部监控**：仓库能确认的是上述本地 unit、loopback 地址、Nginx upstream 和 sidecar URL；站点实际 Prometheus、黑盒、日志/告警订阅及服务发现不是仓库证据，请运维检查是否按 `videoroll-rust-*` unit、进程名或旧端口匹配，切流和回滚都校验。额外检查认证后的 storage/AI pricing/SAU 功能，而非只看 HTTP health。
