# 任务 6：单次订阅投递离线验收

基线 af8cf7ec，2026-12-29，Debian GCC 14.2.0。从项目根目录执行：

```sh
sh backend/c/tests/subscription_schedule.sh
```

脚本在独立临时目录串行编译，使用仓库 yyjson 头文件、系统 curl/ICU 头文件及 GNU 链接器的节回收。不读取服务配置，不连接数据库或网络。两个 fixture 宏仅作用于该测试编译单元。白盒测试从已领取的频道开始，调用真实 tick_accept 和 subscription_attempt；替身提供解码后的条目和租约查询结果，遇到写入即失败。

已通过的断言：

- 同页及跨视频页、Shorts 的四条输入去重为两项，保留首次日期，再按日期排序。
- 两次 flat 失败后 RSS 成功，去重且保留 RSS 顺序。
- 空页成功、后续失败仍为空结果；三个阶段全失败则进入可记录故障的状态，两者不混淆。
- 第二阶段丢失租约即停，不合并新条目；即使替身恢复所有权，原 tick 仍拒绝重放。

边界：截至待结算或暂停，不验证实际 SQL、跨进程领取、心跳续约、历史去重、入队、持久检查点、跨轮重试和退避。RSS 是阶段回退，不是重启恢复。未启用原生抓取或调度入口。

## 独立 RSS 输入桥及常驻隔离联验

[RSS 适配器](../src/services/subscription_rss_provider.c)复用下载器运行时设置解析和现有 Atom 解析器。配置选择出的代理必须精确匹配调用方单独授权的 `http://127.0.0.1:端口`；设置本身不能授予代理权限。拒绝已启用 Cookie、已解析 Cookie 或兼容下载器。只接收按频道/列表派生的官方 RSS 意图，经固定回环 CONNECT 并校验 TLS；不发送凭据、不跟随重定向、不直连或回退环境代理、不启动 flat 子进程。建连 3 s、单调传输期限 8 s、最终响应头 32 KiB、正文 2 MiB；过期解析结果丢弃。已验证的源站 4xx/5xx 或坏 XML 可记失败；代理、证书、取消、截断、超限或不支持的 flat 暂停处理，不应写成空订阅。

从仓库根运行 `sh backend/c/tests/subscription_rss_provider.sh`。本轮独立复验退出 0：23 种模式，其中 6 种无网络访问；其余命中 17 次合成 CONNECT 和 14 次 TLS 源站请求，验证频道/列表、分块、去重及原日期。超时约 8.0 s，中途取消约 1.1 s。测试替代 DB 查询，复用真实设置解析、libcurl 和 Atom parser；仅在独立 user/net/mount 命名空间内由回环 mock 响应，不转发到外网、不读取现场配置。

从仓库根运行常驻集成夹具：

```sh
env -i PATH=/usr/bin:/bin LC_ALL=C sh backend/c/tests/subscription_resident_rss.sh
```

[夹具](../tests/subscription_resident_rss.py)在私有网络和挂载命名空间中启动一次性 PostgreSQL 18（本地缓存镜像、Unix socket、真实迁移）；仅回环 CONNECT/TLS，使用测试证书。单独编译的驱动开启 `VR_SUBSCRIPTION_RESIDENT_RSS_FIXTURE_ONLY=1` 和原 B130 测试门禁，按显式 UUID 白名单领取，RSS 只接受带 `fixture` 前缀的来源和视频，flat 仍是合成替身。常规 CMake、安装与 CLI 不接线，也不放宽 B148 flat 或 B153 RSS 授权。

联验覆盖真实 Atom 入队、首次日期、历史去重、空源保留上次非空记录、同进程重读 DB 代理和代理不匹配零拨号。确认源站 503 后，重启仍执行冷却；代理 502、混入非合成标识、暂停、SIGTERM、租约替换或到期均不结算，未入库的视频不会留下任务或下载入队。双进程竞争只由一个进程领取；恢复后仍只有唯一任务和下载入队记录。

暂停只在结算前复查，不保证与外部暂停写入线性化。已领取后遇到不确定结果，领取时间、旧错误和租约栏位可能已被更新，但不写本轮完成字段或成功/失败计数，租约由 TTL 到期而非盲释放。设置未明确禁用 Cookie 时 resolver 可能尝试解析已有测试值后拒绝；不向代理或源站发送凭据。真实来源、部署代理、flat 运行时及首页发现仍需生产前独立验收。
