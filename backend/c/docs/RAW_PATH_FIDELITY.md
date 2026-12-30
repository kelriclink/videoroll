# 原始路径保真（raw path fidelity）验收

2026-12-30。目标：消除 Rust 正式入口与 C 之间已知的原始路径行为差异——YouTube 来源 8 项 + 视频目录 3 项。结论：**11 项全部消除，C 匹配 Rust（方案 A），不留差异白名单。**

## 根因

LWS 4.3.5 在 HTTP 回调之前已完成百分号解码、点段（`.`/`..`）处理和重复斜杠折叠，原始别名与规范路径在回调处不可区分。Rust 浏览器网关则只在白名单判断时解码，继续用原始 URI 匹配 Axum 静态路由。因此 C 对 `%73ources`、`./sources`、`//sources`、`%2F..%2F` 等别名返回规范列表 200，而 Rust 返回 404。

## 方案与实现

C 采用系统静态 LWS + 链接期 `--wrap=lws_parse`：在原解析器执行前提取有界 GET 路径，不修改输入或返回值。每个连接单独存储路径分类，HTTP 请求完成分类后重置，鉴权通过后才决定是否拒绝。只影响指定静态 GET，不修改 501 分支和业务写入逻辑。

提交：`c6530a5e`（fix(http): preserve raw GET path identity before LWS normalization）、`a502bd9b`（test(http): require exact YouTube and video directory alias responses）。

## ABI 与构建依赖

- 依赖 LWS 4.3.5 私有 ABI（`lws_parse` 符号）、静态库链接、支持 GNU `--wrap` 的链接器。
- 构建时显式检查上述条件；非 GNU ld 环境构建失败并报错，不静默降级。
- 最终二进制经确认包含原始解析器、包装函数和静态 LWS 上下文符号。

## 11 项差异处理结果

下表均为有效鉴权请求；修复前 C 全部返回规范列表 200，修复后均与 Rust 一致。

| 原始路径 | Rust / 修复后 C |
| --- | --- |
| `/api/v1/youtube/%73ources` | 404，空体，无 Content-Type |
| `/api/v1/youtube/sources%2F..%2Fsources` | 404，YouTube 网关拒绝 |
| `/api/v1/youtube/./sources` | 404，YouTube 网关拒绝 |
| `/api/v1/youtube//sources` | 404，YouTube 网关拒绝 |
| `/youtube/%73ources` | 404，Not Found |
| `/youtube/sources%2F..%2Fsources` | 404，Not Found |
| `/youtube/./sources` | 404，Not Found |
| `/youtube//sources` | 404，Not Found |
| `/api/v1/subtitle/agents/%76ideos` | 404，空体，无 Content-Type |
| `/api/v1/subtitle/agents/./videos` | 404，字幕网关拒绝 |
| `/api/v1/subtitle/agents//videos` | 404，字幕网关拒绝 |

## 验证

- YouTube GET：默认及严格模式均通过 **95 对请求**，覆盖分片、连接复用、伪造 URI 请求头、鉴权优先级、空列表及九表快照。
- 视频目录：默认及严格模式均通过 **57 组查询、24 组别名和边界组合**，覆盖错误体、尾斜杠、大小写、编码问号，以及 SQL 超时、并发健康检查、恢复和响应上限。
- 字幕网关 GET：默认回归通过。
- 环境：私有 PG18 + 4 个 traced 角色；Rust 对照二进制为独立 release 构建。

## 遗留：翻译设置 8 项别名（切换决策项，未在本次范围处理）

`/subtitle/translate/settings` 的四种相对路径别名，在浏览器和独立服务各出现一次（共 8 项）：`%73ettings`、`./settings`、`//settings`、`%2F..%2Ftranslate/settings`。独立复核确认：C 返回 200 且响应内容与各自规范路径完全相同；Rust 返回 404。

- 浏览器角色：第一项为空体 404，其余三项为字幕网关 JSON 404。
- 独立服务角色：全部为 `Not Found` JSON 404。

**决策留待切换评审**：收紧 C 到 404（严格对齐 Rust）或保留宽松 200（需确认前端/客户端不依赖 404 语义）。本次未擅自修改。

## 验证范围限制

- 验证范围为**直连后端 HTTP/1**。不能据此证明代理重写之前的路径、HTTP/2 或其他路由已对齐。
- 写路径回归 `youtube_gateway_source_mutations_differential.py` 在 PATCH 非法请求体矩阵（第 201 行）发生超时；正在进行原始 `7e397c78` 构建与当前构建的交叉对照，以判定历史差异或本次回归。**结论待补**（见下节）。

## PATCH 交叉对照结论

**结论：空 body 超时是既有 C bug，与 `--wrap=lws_parse` 变更无关。**

对照方法：分别独立构建原始 `7e397c78`（无 wrap）与当前分支（有 wrap），各起一个 C API 实例（私有端口），对生产库的同一 source 发送 `youtube_gateway_source_mutations_differential.py` 第 191–201 行的 21 个非法 PATCH body（均为 400/422 拒绝，不写库），逐条比对。

| 端 | 空 body PATCH 结果 |
| --- | --- |
| Rust（release 构建） | **400** `Failed to parse the request body as JSON: EOF while parsing a value at line 1 col 0` |
| C 基线 `7e397c78`（无 wrap） | **超时挂起** |
| C 当前分支（有 wrap） | **超时挂起** |

其余 20 个非法 body 在两个 C 二进制上状态码完全一致（14×422 + 6×400，与 Rust 期望相同）。

**判定**：wrap 变更干净——21 个 body 中唯一的行为差异（空 body）在基线上同样存在，非本次引入。空 body 挂起是 C 的既有缺口：C 对 Content-Length 为 0 的 PATCH 未返回 400，而是挂起（疑似按长度读 body 的循环在 0 长度下不收敛）。**记为遗留真缺口，交下一批处理**（修复方向：C 的 body 解析对 0 长度/EOF 返回 Rust 同款 400 文案）。

## 本线最终状态

- 11 项目标差异：全部消除（方案 A，C 匹配 Rust）。
- wrap 机制：验证干净，零回归。
- 遗留：翻译设置 8 项别名（切换决策项）+ 空 body PATCH 挂起（既有 C bug，下一批修复）。
- 验证范围：直连后端 HTTP/1；不含代理重写、HTTP/2。