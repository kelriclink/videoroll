# C 桌面授权

## 浏览器接口

C 主线 API 接受 `POST /api/v1/desktop/grants`。用管理员 Cookie 校验会话，在读取请求体前预检，签发前再次认证。请求体是最多 4096 字节的 JSON。响应保留 Rust 的授权结构，授权有效期 300 秒，最多 8 次 WebSocket 连接。签发响应禁止缓存。

## noVNC 代理接口

使用 C 后端的 `service desktop-authorizer` 命令运行独立进程。它仅接受本地代理的 `GET /desktop/authorize` 和 `GET /api/v1/desktop/authorize`。授权要求管理员 Cookie 和与桌面类型、资源 UUID 一致的授予记录。WebSocket 握手在行锁事务中消耗一次连接配额。静态资源访问不扣减配额。

进程读取 `DATABASE_URL`、`INTERNAL_API_SECRET`、`VIDEOROLL_C_DESKTOP_AUTH_SOCKET` 和 `VIDEOROLL_C_DESKTOP_PROXY_UID`。数据库和 Cookie 签名密钥须与主线 API 一致。套接字路径需要是安全的绝对 `.sock` 路径。进程以非 root 用户运行，复用 C HTTP 套接字的目录权限检查。父目录由该服务用户及其主组持有，启动前为空、无 ACL，权限为 `0750`。套接字的权限为 `0660`。代理进程需要目录遍历和套接字连接权限。

代理须使用专用非 root UID，并且与授权服务 UID 不同。授权进程检查连接的 Unix 套接字和内核报告的对端 UID。接入时，仅从代理的内部授权子请求转发到该套接字。子请求使用无请求体的 GET，代理覆盖 `X-Original-URI`、`X-Desktop-Grant` 和 `X-Desktop-Resource`。关闭该子请求的上游重试。授权已经写入数据库时，响应丢失也可能扣减连接次数。普通 TCP API 不提供桌面校验入口。

## 当前状态

当前生产代理仍走 Rust，生产配置未改。本轮未编译和测试。C HTTP 适配使用 libwebsockets 解析后的路径和头部片段，拒绝 chunked 授权签发及有歧义的头。数据库访问仍是同步的。上线前需要验证正常 noVNC 链路、断开重连、代理来源隔离及边界请求与 Rust 的差异。
