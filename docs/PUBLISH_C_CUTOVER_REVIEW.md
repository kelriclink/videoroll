# 发布域 C 切流审查

基线 `47eec3b8`。本审查区分 HTTP 受理、持久化入队、真正执行、平台回执和批次结算；前两者通过不代表可以切掉旧执行器。

## 切流前提

- **默认 C 构建不能取代 Rust 的发布执行。** 保留 Rust 发布 worker、B 站 P2/字幕后续处理和 Rust SAU 浏览器执行器；C 可以接经验证的控制面/受理入口。C 同名发布常驻角色只处理禁发跳过。纯 C 执行切流必须先接入实际生产链接目标、独立授权和上传/浏览器执行器，不能用编译开关或测试回调代替。对每条队列明确唯一责任方，禁止新旧消费者无计划并跑。
- **常驻 C `outbox-worker` 不能作为 Rust `outbox-dispatcher` 的等价替换。** C 常驻扫描只允许 `rust.publish.batch_finished`；`rust.publish.cleanup` 须另启、另授权 C 清理消费者或保留 Rust 原消费者；渲染回执仍需相应独立消费者。不要以 outbox ack 或进程健康作为平台成功证据。
- 正式验收应覆盖历史库迁移、真实服务 UID 的只读账号检查、P1/P2 大文件与字幕、SAU 三平台登录/检查/创作者中心回执、超时后的核验与重新对账；选择授权的测试账号和用户明确批准的测试投稿，避免自动重投。

## 发现清单

| 级别 | 组件 | C 行为 | Rust 行为 | 影响 / 状态 |
|---|---|---|---|---|
| 阻断 | B 站执行 | [默认构建仅把 wire/worker bridge 编入 opt-in 非安装目标](../backend/c/CMakeLists.txt#L442-L472)，[真实凭据消费无 Worker registry authority](../backend/c/src/services/bilibili_prepared_credentials.c#L710-L729) | [真实覆盖封面、预传、分片、投稿和回执](../rust/src/bilibili.rs#L1585) | 成功受理不意味着上传；待独立授权及接通执行器。 |
| 高 | B 站分片 | [draft 的四分片以上路径在有效并行度大于一时拒绝 multipart init](../backend/c/src/services/bilibili_wire_draft.c#L253-L283)；PUT、init、complete 走固定 HTTPS 及各自参数，但 init 后错误折叠成不确定 | [有界并行 PUT、排序 ETag、按特定 HTTP/传输错误退避](../rust/src/bilibili.rs#L1030-L1219) | 小样本/单片正常不代表长视频可发；待真实 wire 回归。保留未知结果隔离。 |
| 高 | B 站 archive 回执与降级 | [C draft 只接受特定 BV 字符集、数字正 AID 或无 AID；POST 后所有非成功归为 uncertain](../backend/c/src/services/bilibili_wire_draft.c#L339-L391) | [确认描述过长时在同一作业内安全降级后再次提交](../rust/src/bilibili.rs#L1834)，保留已识别限流；[BV 校验及 AID JSON 形态更宽](../rust/src/bilibili.rs#L1222-L1257) | 生产限流/描述拒绝和非典型成功回执会进入不同状态；待区分确定拒绝与传输不明，不能对未知回执盲重试。 |
| 中 | B 站凭据 | [活跃 admission 和实名账号检查用共享兼容解码](../backend/c/src/services/bilibili_prepared_credentials.c#L88-L110)，但 [隔离 owned projection 只认 dbplain/空值](../backend/c/src/services/bilibili_auth.c#L116-L150)，[wire draft 又只认 32 位小写十六进制 CSRF](../backend/c/src/services/bilibili_wire_draft.c#L53-L58) | [普通接口兼容历史 Fernet，发布 CSRF 为 12–80 ASCII 字母数字](../rust/src/bilibili_account_v1.rs#L96-L136)；实名账号必须匹配 Cookie，不能回落到全局账号 | 限于对应入口：读设置/连通测试通过并不能证明 draft/owned 路径可用。共享 Fernet UID 由其他审查负责，未修改；不以放开私有门槛作为修复。 |
| 高 | B 站封面、活动及 P2/字幕 | [真实封面授权恒拒](../backend/c/src/services/bilibili_wire_draft.c#L468-L475)；[wire bridge 主链路只调用封面/视频/创建](../backend/c/src/services/bilibili_worker_wire_bridge.c#L523-L547)；P2/字幕为独立 draft | [投稿前验证活动，自动发现候选再审核并复验](../rust/src/bilibili.rs#L1799-L1817)；[P2 用 owner view 确认 CID，已上传未知状态可凭证据恢复，字幕可后续同步](../rust/src/bili_p2.rs#L448) | 公共活动列表能显示不等于具备创作者资格或会提交 mission；P1 能入队也不代表 P2 或字幕能完成。待执行器和三种路径分别验收。 |
| 阻断 | SAU 独立服务 | [C 启动拒绝 Rust native check/login/publish flags](../backend/c/src/app/config.c#L258-L268)；只提供本地受理或经配置代理、导入仍需外部检查 | Rust [账号凭据检查与物化](../rust/src/sau_check_native_v1.rs#L382)、[浏览器长作业租约和 outbox](../rust/src/sau_worker_native_v1.rs#L250) 实际执行 | 禁停 Rust SAU owner；必须单独覆盖抖音/快手/小红书的真实账号态。 |
| 高 | 普通 SAU 手动发布（非混合） | [创建持久 intent](../backend/c/src/services/social_publish_v1.c#L195-L205)，但 C 常驻 social reconcile 只恢复陈旧 dispatch 并对账，不发送；现有 C handoff 只接离线 fixture | [Rust `social-tick` claim→单次 HMAC sidecar POST→回执/unknown→引用释放](../rust/src/social_publish.rs#L426-L561) | 若停掉 Rust social sender，任务可长期停在 `queued`；代理断连不等于未提交，禁止补发。 |
| 高 | 发布批次结算 | [C 限单个仍 active 的原始混合批次和严格确认回执](../backend/c/src/services/publish_batch_settle.c#L6-L75)，[独立 gated 单次 CLI](../backend/c/src/app/background_worker.c#L30-L62) | [Rust 在回执事务中按目标最新 attempt / outcomes 集合结算，并把无证据的 SAU submitted 算 unknown](../rust/src/bilibili_batch_reconcile_v1.rs#L134-L253) | C CLI 不能代替常驻执行器中的结算；不能把其拒绝扩展成「所有此类回执都应成功」。待对比历史批次、部分失败、人工核验及自动父流程。 |
| 高 | outbox | [C 常驻 tick 只查 `rust.publish.batch_finished`](../backend/c/src/services/outbox_dispatch_native.c#L14-L26)，[cleanup 独立 gate](../backend/c/src/services/outbox_publish_dispatch.c#L119-L131) | [Rust 同轮处理 batch_events 与 render receipts](../rust/src/outbox_dispatcher.rs#L174-L186)，[batch_events 同时认 cleanup 与 batch_finished](../rust/src/publish_batch_events.rs#L298-L310) | 错配后可能长期积压清理/渲染回执，影响留存空间、后续工作流。待明确部署角色。 |
| 高 | AI 审核字幕 | [C 原用 ICU Numeric_Value，误删 `一`、`万一` 等独立字幕行](../backend/c/src/services/publish_review.c#L43-L58)；旧实现对畸形未闭合标记反复扫同一后缀 | [Rust `char::is_numeric()` 排除 Lo 类汉字](../rust/src/publish_review.rs#L157-L186) | 会漏扫违禁词，改变模型输入和缓存指纹。**已修** `b0ac3f82`，保留 Nd/Nl/No 作为纯编号并让括号查找线性。已生成的旧指纹会在按当前内容重新审核时失配；建议核查该范围内已使用的旧批准。 |
| 中 | AI 审核容量/模型服务 | [GET 上限 64 MiB，但在事务内的实际执行只收 2 MiB 原始 SRT](../backend/c/src/services/publish_review.c#L198-L244)；[模型分块核心也限定 2 MiB](../backend/c/src/services/publish_review_model_core.c#L10-L23)，C 配置传输不跟随重定向也不用环境代理 | [Rust 读 64 MiB，照同样的字符滑窗分块并按首拒绝短路](../rust/src/publish_review.rs#L188-L301)，模型为默认 reqwest 客户端 | 长字幕、需企业代理/合法重定向的提供商可能只在生产失败。待资源预算评估和测试；不自动跟随携带凭据的任意重定向。 |
| 中 | SAU 元数据及幂等 | [非混合批次拒绝小数、-0，混合路径已经保留数字词法用于指纹](../backend/c/src/services/publish_all_guard.c#L67-L103) | [普通 SAU 按完整 serde JSON Value 算幂等指纹](../rust/src/social_publish.rs#L174-L186) | 实际带小数的 `platform_options`（如手工配置）会触发 501；待贯穿校验、审核、指纹和存储序列化，不单独撤掉拒绝条件。 |

## 本次验证

- `sh backend/c/tools/build-backend.sh /4t/vr-review-publish-build` 成功。
- [独立 PG18 Rust/C HTTP 回归](../backend/c/tests/publish_review_subtitle_differential.py)：3 组，含汉字数字、全角数字、罗马数字、带圈数字、嵌套/未闭合标记和 128 KiB 长未闭合字幕行；两端命中词、字符数、DTO 及精确 UTF‑8 字节所导出的持久 SHA-256 一致，模型调用为 0。Rust 对照采用现有本地 `/4t/vr-retirement-target/release/videoroll-v2`，未为本次重新编译。
- 未用生产账号、Cookie 或 DB，未实际请求 B 站/抖音/快手/小红书，未进行真实提交、P2 编辑、字幕发表、活动报名或真实模型调用；其余表项属于源代码及默认构建剖面的差距，不是生产故障复现记录。
