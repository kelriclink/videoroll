# C 构建与隔离基线（2026-12-29）

任务 1，DSH lead。结论仅适用于本次源码快照和本机编译环境。未使用生产环境配置、数据库、资源或账号，未启动队列消费者。**不能由此推断生产切换就绪。**

## 可复跑步骤

从仓库根执行 [基线脚本](../tools/build_baseline.py)。需要 Linux、Python 3.9+、系统编译工具链和本地 Docker socket；预先准备好下列库、Rust 对照缓存及本地 pgvector 镜像。无下载、安装或服务重启步骤。下面是本机实测参数，不同机器应改为本地文件；ZIP 和 UUID 的 rlib 必须来自同一 deps 目录并与 rustc 匹配，bz2 参数指向静态库文件。

	env -u PYTHONOPTIMIZE python3 -u backend/c/tools/build_baseline.py --jobs 3 \
	  --zip rust/target/release/deps/libzip-5f5611c09964990a.rlib \
	  --uuid rust/target/release/deps/libuuid-13972e30c4b3aa0b.rlib \
	  --bz2 rust/target/release/build/bzip2-sys-a1ee31fd572bfcac/out/lib/libbz2.a \
	  --libzip-root backend/c/.deps/libzip-1.11.3-2.dV2nZH/sdk/usr

不传 --libzip-root 只跑系统 libzip；给出该前缀并加 --sdk-only 仅跑 SDK。两种都包含最小构建。前缀为本机 Debian SDK 布局，含 include/zipconf.h；SDK 的准备方式见 [构建说明](../README.md)。测试复用 [构建入口](../tools/build-backend.sh)、[Rust/C ZIP 对照](../tests/whisper_zip_fixture_differential.py) 和 [数据库夹具](../tests/source_recovery_differential.py)。

脚本先复制选定的 C 源码、测试、构建规则、原生脚本、内置技能、Rust 对照源码及 SQL 输入，二次扫描确认快照一致。任一阶段失败退出非零，按控制台指出的日志定位；若复制期间有改动，重新执行。临时目录退出自动清理，隔离容器由夹具关闭。证据目录单独保留，包括 summary.log、manifest.json、编译和测试日志及 FFmpeg 能力列表；临时目录可能被系统回收，长期归档需另存。

## 实测证据

- HEAD：af8cf7ec706020cebab182762893e9cf87f68a55，含共享工作树未提交内容。最终输入清单 SHA-256：93fd7b539b23809a49e4c91c6aa7b63d4e91bf5974c4b242bb241dd067ca71ed。此值是输入标识，不是 Git 提交，也不覆盖之后的并行修改。
- 本机证据：/tmp/vr-baseline-evidence-imzz_l2j；首轮 /tmp/vr-baseline-evidence-3d9l97hs。两轮均退出 0。最终复跑三个独立空目录；两条完整路径均为 Debug、后端库及 ZIP 夹具开启。完整矩阵无跳过项。
- GCC 14.2.0、CMake 3.31.6、Ninja 1.12.1、pkg-config 1.8.1、rustc 1.96.1。系统和 SDK libzip 1.11.3，libwebsockets 4.3.5-unknown、libcurl 8.14.1、OpenSSL 3.5.7、libpq 17.12、ICU 76.1、Expat 2.9.0、zlib 1.3.1。
- FFmpeg/FFprobe 7.1.5，libavformat 61.7.103、libavcodec 61.19.101、libavutil 59.39.100。列出 libx264、libx265、libsvtav1、H.264/HEVC/AV1 的 VAAPI、QSV、NVENC 编码器；硬件加速列表 vdpau、cuda、vaapi、qsv、drm、opencl、vulkan。仅为编译可见能力，未实际启用 GPU。

| 构建 | 编译警告 | 验收 |
| --- | ---: | --- |
| 最小 | 0 | contract-audit 退出 0；217 条 legacy 路由和 74 条内部允许项，不是 304 条 HTTP 行为验收 |
| 系统 libzip | 108 | ZIP 21 例及额外保护用例；三个 GET 探针均 200，JSON 符合约定 |
| 本地 SDK | 108 | 同上，使用独立构建、数据库和存储目录 |

两条完整路径各有误导缩进 59、未使用参数 45、未使用函数 2、过长字符串 1、符号比较 1。两者是同批代码，不能将这两组警告相加视为独立问题。ZIP 用例中原始重名项、带空白文件名及 Unicode 文件名共 3 例 C 按既有策略更严格，并非完全一致。

## 隔离和未验范围

- 本机 pgvector/pgvector:pg18 镜像 ID sha256:63e9cea029fb69c2afb405eadc3e39e40d0619028d7745d203c04fd3352d3f2d。每条完整路径独立起容器，不拉取；数据库和 API 仅回环随机端口，测试账号仅容器内生成的测试用途账号。脚本以白名单构造子进程环境，不继承 DATABASE_URL、平台开关或代理。数据库使用测试引导 SQL 和按文件名排序的 43 个迁移（20261121000001 至 20261205000043），实查 PostgreSQL 18.7、vector 1.0.0。未验证历史数据或 SQLx 账本接管。
- API 仅调用 /health、/api/v1/health、/ready；最后一个探针实际执行 SELECT 1。不启动下载、推理或发布引擎，无平台凭据或付费请求。下游联验需另用 [本地媒体夹具](../tests/native_media_pipeline.py) 的模拟下载/识别、独立媒体目录和合成账号，禁止配置真实发布账号或指向生产数据库。本次不包含媒体全链、生产权限测试、故障切换或外部模型验收。
