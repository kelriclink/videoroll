# 翻译设置 GET 路径别名：切换评审决策

**建议选 A：严格对齐 Rust 的 404。** 状态：待评审，未改路由。依据[直连 HTTP/1 复核](RAW_PATH_FIDELITY.md#L46)与[差分脚本](../tests/subtitle_gateway_get_differential.py#L79)。这是鉴权通过后的 GET 行为，不代表未鉴权可读，也不推断 PUT、代理改写前路径或 HTTP/2 行为。

下表的“同规范”指响应内容与相同角色访问 `/api/v1/subtitle/translate/settings`（浏览器）或 `/subtitle/translate/settings`（独立服务）一致。“网关”指 JSON `{"detail":"subtitle browser operation not found"}`，“服务”指 JSON `{"detail":"Not Found"}`。

| 角色 | 原始请求路径 | C | Rust |
|---|---|---|---|
| 浏览器 | `/api/v1/subtitle/translate/%73ettings` | 200 同规范 | 404 空体 |
| 浏览器 | `/api/v1/subtitle/translate/./settings` | 200 同规范 | 404 网关 |
| 浏览器 | `/api/v1/subtitle/translate//settings` | 200 同规范 | 404 网关 |
| 浏览器 | `/api/v1/subtitle/translate%2F..%2Ftranslate/settings` | 200 同规范 | 404 网关 |
| 独立服务 | `/subtitle/translate/%73ettings` | 200 同规范 | 404 服务 |
| 独立服务 | `/subtitle/translate/./settings` | 200 同规范 | 404 服务 |
| 独立服务 | `/subtitle/translate//settings` | 200 同规范 | 404 服务 |
| 独立服务 | `/subtitle/translate%2F..%2Ftranslate/settings` | 200 同规范 | 404 服务 |

## 选项与验收

- **A：收紧 C。** 保持现有客户端的错误处理、探测与回退语义，避免同一资源在网关与后端有不同路径解释。代价是必须在路径规范化前可靠地区分原始请求，不能从规范路径反推；已使用 C 别名的调用方需改用规范路径。切换前以原样请求复测八行的状态、媒体类型和响应体，另验规范路径仍为 200、两角色鉴权不变。
- **B：保留宽松 200。** 无需调整当前规范化流程，兼容已使用别名的 C 客户端；代价是永久扩大可读路径集合，依赖 404 的客户端可能不再回退，代理缓存和日志也可能按别名分散。仅在前端和独立服务调用方确认不依赖 404、代理与缓存行为复核通过后，由评审明确接受这八项例外并保留回归。不得据此推广到写入或其他路由。

未完成 A 或书面接受 B 前，八项仍列为切换差异，不计为严格对齐。
