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

## 架构

C 后端（backend/c/）是唯一的生产实现：HTTP API、队列消费与媒体处理都在其中，PostgreSQL 保存业务状态和队列。SAU 原生执行是单个服务（videoroll-c-sau-native.service）：从 inbox 领任务、用 execveat 起 SAU CLI、自己收尸并写回执。Web 前端使用 releases/native-frontend 的预构建产物。social-auto-upload/ 是 SAU 引擎源码 submodule（SAU venv 的 editable 安装指向它），为唯一的非 C 代码例外。

## 选择开发入口

| 要做的事 | 从这里开始 |
| --- | --- |
| 使用工作台、处理队列和发布审核 | [操作手册](docs/FEATURES.md) · [媒体与模型](docs/MEDIA.md) |
| 用脚本或浏览器提交视频 | [远程 API](docs/REMOTE_API.md) |
| 修改 API、队列或媒体处理 | [系统架构](docs/ARCHITECTURE.md) · [C 开发](backend/c/README.md) · [C 测试](backend/c/tests/README.md) |
| 建库、升级、切换或回滚 | [数据库](migrations/README.md) · [C 部署](deploy/c/README.md) · [Worker 运维](deploy/workers/README.md) |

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

构建成功只验证源码和本机依赖。端到端测试还需隔离数据库、媒体目录及匹配的运行时。不要提交真实环境文件、Cookie、令牌、数据库备份、模型或媒体输出。
