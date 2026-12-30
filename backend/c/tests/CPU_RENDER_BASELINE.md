# Rust / C 同负载 CPU 渲染基线

## 复现

Linux + Python 3.11+、Docker、已本地存在的 `pgvector/pgvector:pg18` 镜像、同机 FFmpeg/ffprobe（带 libx264、libass、AAC）。脚本不构建，也不读取测试外的 DB 配置；两个参数必须指向本地已构建的测试二进制。Docker 用 `--pull=never`，测试实例只映射到 `127.0.0.1` 的临时端口，使用一次性合成素材、隔离库和临时存储，退出时清理。不启动 API、常驻 worker 或发布器。

```sh
python3 -B backend/c/tests/cpu_render_baseline.py \
  --rust-binary /path/to/test/videoroll-v2 \
  --c-binary /path/to/isolated/build/videoroll-c \
  --iterations 3 --warmups 1 --cpu-count 1
```

标准输出为 JSON，进度输出至标准错误；任何命令失败、路由不符、回执错误或产物不一致均非零退出。默认 5 个测量对、1 个预热对。测试保持现有 [C/Rust 差分 fixture](./render_local_differential.py) 的执行入口：Rust `trial-worker --task … --workflow …`、C `render-local-tick TASK WORKFLOW`。两侧都在准备完成后获得同一个输入 inode、同样的固定双语字幕检查点和渲染 profile（H.264/libx264、CRF 20、veryfast、CPU libass 硬字幕、复制 AAC）。源为 360×640、25 fps、3 秒、75 帧合成 MPEG-4 视频和 440 Hz 合成音。

## 测量口径

- 单任务串行，交替 Rust→C 和 C→Rust。每次新 job、新输出，输入、文件页和字体走正常缓存，无清缓存，不是冷启动测试。两侧及子进程固定同一可用 CPU 集合；不改生产 FFmpeg 参数，FFmpeg 仍自动选择线程数，不声称只有一个 FFmpeg 线程。数据库守护进程不受该亲和性约束。
- 墙钟包括 CLI 启动、领取、输入探测、ASS 准备、FFmpeg、产物登记和回执提交；不含建库/迁移、fixture 准备、预热、产物验证。吞吐是测量数/墙钟总和，帧率是总输入帧数/同一总和；p50 用中位数，p95 用最近秩。JSON 中内部 `reported_transcode_s` 仅用于定位，不假定两种 worker 对内部阶段的边界完全一致。
- Linux `wait4` 返回单次已回收 worker 的资源值（含内核归账的已等待子进程），`maxrss` 是最大值，不是进程树同时驻留总和，不拆出 FFmpeg/worker，也不含 DB 服务。要比较并行资源占用，应改用独立 cgroup 的 `memory.peak` 并独立计量 DB。
- 每轮验证工作流成功事件、存储资产、对象引用、大小及回执 SHA-256；比对流类型/编码/尺寸/帧率/时长、完整 `framemd5`（含帧时序）、解码音频（还与输入一致）及 ASS。并不要求 MP4 容器字节逐一相同。

## 一次离线实测

FFmpeg 及 ffprobe `7.1.5-0+deb13u1`，Linux x86_64/KVM，Xeon E5-2680 v4，CPU affinity `[0]`，Python 3.13.5，一次性 PG18；各侧 1 轮预热、3 轮采样。直接复用已有 Rust release 和 C 临时构建产物，未重建共享目录；不把二进制身份等同当前工作树。

| 入口 | 墙钟样本（s） | p50（s） | p95（s） | 渲染任务/s | 输入帧/s | 最大 wait4 RSS（KiB） |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Rust | 1.442 / 1.528 / 1.495 | 1.495 | 1.528 | 0.672 | 50.38 | 114292 |
| C | 1.616 / 1.530 / 1.663 | 1.616 | 1.663 | 0.624 | 46.79 | 113992 |

- 二进制 SHA-256：Rust `f83b39ce57ca59539dc679286255651eb146e7a1eb5fdd4c7828deefb968f12e`；C `8dcef12a4d8b5cff3159eba73e676f4829da82dfb854b586dea98c10fcc46f0a`。
- 退出码 **0**。共 8 次渲染全部通过；每次输出 294557 字节，H.264 `yuv420p` + AAC，3.000 秒/75 帧。帧指纹 SHA-256 `ec2b3fcc1455ba8468a07bbf6fb3864d0eb565c4f93532b9eefff2ecce9bcff4`；ASS SHA-256 `79ecc3ea8f345dfaf0cab286b108d16ce17c09407c9f99f1628f99e2b3aba274`。
- 3 个样本的 p95 即最大值。样本只适用于本机、该短片和上述二进制；不能推断显著性能差异、常驻/并行吞吐、线上性能或完整 Worker 流水线。

## GPU / 字幕优化下一轮必采阶段

固定同一输入、字体及配色、相同编码器/码控/质量和设备；记录 GPU 型号、驱动、FFmpeg 构建、CPU、并行度、冷暖缓存。最少覆盖无字幕、静态多重复字幕、密集/动态 ASS、以及有负载的并发排队四组。

| 阶段 | 必采数据 |
| --- | --- |
| 领取、排队及设备准入 | 占槽前等待、各 GPU 槽占用、与 ASR 重叠、等待和处理分开统计、任务分位延迟/积压 |
| 输入探测与解码 | 探测耗时、视频尺寸/位深/帧率、硬解和软解的实际模式、失败原因；标出软解后上传代价 |
| 字幕解析与缓存 | ASS 生成/解析耗时、输入事件和唯一状态数、动态事件绕过数、冷暖命中及生成耗时、CPU 内存与缓存字节 |
| 上传与合成 | 全帧/字幕带/缓存纹理路径、区域像素/上传字节及次数、上传和 GPU 合成各自耗时、设备内存峰值 |
| 编码、退化、结算 | 实际编码配置、编码/复用/写入耗时、逐次重试和回退耗时、持久结算；分开报告硬解、软解上传、CPU |
| 一致性 | 帧数/时间戳、音频复制与媒体流、字幕可见性、相对同配置对照像素差；不跨不同硬件编码器强求像素哈希完全相同 |

当前 C 路径静态检查：实际 VAAPI overlay 仍是[全帧路径](../src/services/local_render.c#L325-L332)，[字幕缓存入口](../src/services/render_event_cache.c#L679) 有[独立 fixture](./render_event_cache_fixture.c#L11)，不能当成生产编码缓存已接线；[硬解→软解上传→CPU](../src/services/local_render.c#L389-L414) 的退化路径存在，最终 CPU 回退在 [本地渲染路径](../src/services/local_render.c#L465-L474)。本轮未运行 GPU、字幕缓存、故障注入、常驻压力或跨设备负载。
