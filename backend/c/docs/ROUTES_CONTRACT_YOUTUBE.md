# YouTube 来源列表 GET：8 项路径差异仍阻断切换

2026-12-29，af8cf7ec + 共享工作树的初始对照仅覆盖[审计表](RUST_C_API_AUDIT_20261228.tsv)第 129、290 行的路径判定。浏览器[来源页面](../../../src/web/src/pages/YouTubeSourcesPage.tsx#L82)使用规范路径，默认 `/api/youtube/sources` 经仓库 [Nginx 模板](../../../deploy/rust-native/nginx.conf#L156)映射到 `/api/v1/youtube/sources`；本测试从后端请求目标开始，不验证代理。

以下四行各测两次：浏览器前置 `/api/v1`，独立 youtube_ingest 不加前缀。均为 GET，Rust 全部 404；C 直接匹配原始路径均未选中列表，但经 LWS 后 **8/8 都选中 list_sources**。

| 原始路径 | Rust 浏览器（鉴权后） | Rust 独立（合成有效 HMAC） |
| --- | --- | --- |
| `/youtube/%73ources` | 空体、无 Content-Type | Not Found |
| `/youtube/sources%2F..%2Fsources` | youtube browser operation not found | Not Found |
| `/youtube/./sources` | youtube browser operation not found | Not Found |
| `/youtube//sources` | youtube browser operation not found | Not Found |

非空错误体均为 application/json 的单字段 detail 对象。[浏览器网关](../../../rust/src/browser_gateway_v1.rs#L175)仅用解码路径检查白名单，仍把原 URI 传给[原生静态路由](../../../rust/src/youtube_sources_v1.rs#L581)，因此 %73 被白名单放行后落到 Axum 默认 404。其余三项分别因编码分隔符、点段、空段被网关拒绝。[独立服务](../../../rust/src/legacy_service_v1.rs#L99)在鉴权后按原始段匹配白名单。

[HTTP 回调](../src/http/server.c#L8102)从 LWS 取得的 URI 已与合法列表路径逐字节相同；[分发](../src/http/server.c#L6706)才调用[匹配器](../src/contracts/path_match.c)。在匹配器拒绝它们会同时拒绝正常列表及带查询参数的请求。本轮不改业务逻辑；应在规范化前保留可信原始目标，按角色和原有鉴权顺序判定，并保留上述不同错误体。尤其不能只改通配匹配：双斜杠原文在 C 返回无路由，%73 原文走通配，两者均不能直接保证 Rust 响应体。

## 可信入口门槛（方案，未实施）

[Nginx 模板](../../../deploy/rust-native/nginx.conf#L94)同时包含 `/api/v1` 直传与 `/api/` 重写；桌面鉴权内部子请求的 `X-Original-URI` 不覆盖浏览器来源列表，独立 YouTube 服务也不能依赖该入口。[SAU DELETE](SAU_ACCOUNT_DELETE.md) 的私有 Unix socket 模式仅供参考，不是通用代理；不能信任客户端字段、同回环地址或同 UID，也不应把无关 API、上传和 Worker 改经 Unix socket。

后续须先证明真实第一 HTTP 跳能在重写前分类，包含其上游的 CDN/TLS 路径。只为两个角色的 GET 列表候选传递有界分类；只在原始目标首个字面 `?` 处截断，不传或记录查询，不把 `%3F` 当分隔符。代理必须剥除外部同名字段，C 只从独占 Unix socket、不同非 root UID 且 `SO_PEERCRED` 确认的代理接受唯一证明。分类不得用于身份、授权或选路。浏览器原授权、独立原 HMAC 分别先行；在其后判断原路径，并在合格拓扑中拒绝缺失、无效或重复证明。旧 TCP 或通用路由不得旁路到同一列表处理器，不能用四条 rewrite 替代该保证。

验收须让完整 HTTP 严格测试通过真实试验入口，而不是只直连后端；在隔离 DB 核对鉴权优先级、表中八条响应、规范查询和编码问号、伪造或缺失证明、无关路径与协议、相关源/任务/入队表不变。未验证该拓扑前仍阻断替换。

## 合并后完整 HTTP 复验（2026-12-30）

`58f0ca9c` 的 C 与本地 Rust 对照程序，各启动 API 和 `service youtube-ingest`，仅使用无外网命名空间内的回环 HTTP、私有 PG18 Unix socket 和合成数据。应用以 `source_reader` 登录，默认只读且只授予来源表 SELECT。测试进程单独负责建库、插入三条记录和删除夹具。`strace` 核对执行程序及连接目标，未运行 Worker 或外部工具。

- 76 组请求匹配，包括排序、UTC 精度、扫描状态、空列表、鉴权先后、单条读取拒绝和健康探针。比较状态、Content-Type 和解析后的 JSON（区分值类型）或原始非 JSON 响应，不要求 JSON 字段顺序相同。
- 表中 8 组有效鉴权的 GET 仍不匹配。C 返回 200 **且响应等同于规范列表**；Rust 的 404 体如上。严格模式在空列表和清理验证之后退出 1。
- `youtube_sources`、`tasks`、`ingested_videos`、`pipeline_runs`、`vr2_workflows`、`vr2_events`、`operation_inbox`、`outbox_events`、`app_settings` 各阶段全行快照一致（显式夹具变更除外）。只读角色限制了写入，不能推出生产权限下无写入尝试。

项目根执行，需本地已有 `pgvector/pgvector:pg18`、Docker、`strace`、`ip` 及创建网络和挂载命名空间的权限。脚本自动隔离；不发布数据库端口，不拉取镜像。

~~~sh
python3 -B backend/c/tests/youtube_gateway_get_differential.py --rust "$RUST_BIN" --c "$C_BIN"
python3 -B backend/c/tests/youtube_gateway_get_differential.py --rust "$RUST_BIN" --c "$C_BIN" --require-raw-path-fidelity
~~~

复验二进制 SHA-256：C `1264c8ccdc31e59e7de9ebc0290d5a4602879ea6100c0f82989aeda172db2879`，Rust `6556e079a833b8767f92af5d961aac0a3b88e2d47d6ef87510bed41ec84d0f7e`。本次只验证直连后端，不证明实际第一跳、整个路由或可切换性。

## 初始离线路由复验

项目根执行（需要本地 Cargo 缓存、Python 3.10+、cc、pkg-config、libwebsockets）：

~~~sh
python3 -B backend/c/tests/routes_contract_youtube.py
python3 -B backend/c/tests/routes_contract_youtube.py --require-raw-path-fidelity
~~~

GCC 14.2、LWS 4.3.5、Rust 1.96.1；独占临时目录、Cargo offline -j2。16 个目标：上述 8 项及两组规范、带查询、尾斜杠、编码问号对照。默认报告阻断数，严格模式有阻断即退出 1。Rust 复用真实网关与白名单，内层列表用空数组替代，不测浏览器外层鉴权；C 使用无监听 Unix socketpair、LWS HTTP 回调和实际路由表，只观察处理器选择。未连接数据库、未执行业务写入或入队，不能据此推断完整 HTTP 或事务一致。C 200 来自[既有审计](RUST_C_API_AUDIT_20261228.md#计数口径与验证范围)，非本次响应实测。修复后仍需在隔离环境重跑[双端 HTTP 对照](../tests/youtube_gateway_get_differential.py)的严格模式。
