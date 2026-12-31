# VideoRoll

VideoRoll 把自有或已获授权的视频做成可审核、可发布的成片。你可以上传本地文件、提交 YouTube 链接或配置来源扫描，在 Web 中检查字幕、翻译和配音，再决定是否投稿或导入播控。

**已有可用实例？** 从[第一条手动任务](docs/FEATURES.md)开始。**准备开发或部署？** 先看下方的构建检查和[文档索引](docs/README.md)。

## 从视频到成片

```text
本地上传 / YouTube / 远程提交
        ↓
     导入或下载 → 选取字幕或识别语音 → 翻译、术语核对、排版
                                           ↓
                                    原声成片 P1 ──→ 可选配音版 P2
                                           ↓               ↓
                                      人工检查、投稿或播控
```

没有可信语音片段时，任务可能复用原片并跳过配音。**成片可播放不等于平台已收稿。** 首次试用请在隔离实例关闭自动投稿，不配置真实平台凭据，先验证一段有对白的短片。

## 选择开发入口

| 要做的事 | 从这里开始 |
| --- | --- |
| 使用工作台、处理队列和发布审核 | [操作手册](docs/FEATURES.md) · [媒体与模型](docs/MEDIA.md) |
| 用脚本或浏览器提交视频 | [远程 API](docs/REMOTE_API.md) · [浏览器扩展](extensions/videoroll-youtube-submit/README.md) |
| 修改 API、队列或媒体处理 | [系统架构](docs/ARCHITECTURE.md) · [C 开发](backend/c/README.md) · [C 测试](backend/c/tests/README.md) · [Rust 与推理](rust/README.md) |
| 建库、升级、切换或回滚 | [数据库](migrations/README.md) · [C 部署](deploy/c/README.md) · [Worker 运维](deploy/workers/README.md) · [Rust 部署](deploy/rust-native/README.md) |

React 前端通过网关调用后端，PostgreSQL 保存工作流和执行记录。仓库同时维护 C 和 Rust 实现，两者的角色、开关和已验证能力不同。切换前要为每条队列指定唯一的消费方，不要把两套部署命令依次执行在同一个库上。

## 在开发机验证源码

下面的命令从仓库根目录开始，不需要业务数据库、模型或平台账号。先用 Make 和 C17 编译器生成最小程序，查看已登记的路由：

```sh
make -C backend/c
backend/c/build/videoroll-c contract-audit --json
```

最小程序不能代替完整后端。按 [C 开发指南](backend/c/README.md)准备库和工具链后，使用独立的 Debug 构建运行离线测试：

```sh
build="$PWD/backend/c/.deps/cmake-backend"
sh backend/c/tools/build-backend.sh "$build" &&
ctest --test-dir "$build" --output-on-failure --no-tests=error
```

前端使用 Node.js 22 和 npm。在独立检出目录安装锁定依赖并检查页面：

```sh
(cd src/web && npm ci && npm run lint && npm test && npm run build)
```

`npm run dev` 在前端目录启动 Vite。默认端口为 3000；[开发代理](src/web/vite.config.ts)转发到 `localhost:8000` 并去掉 `/api`，与原生部署的网关不同。联调前先核对代理和后端路由，不要指向生产实例。

构建成功只验证源码和本机依赖。端到端测试还需隔离数据库、媒体目录及匹配的运行时。不要提交真实环境文件、Cookie、令牌、数据库备份、模型或媒体输出。
