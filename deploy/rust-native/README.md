# 独立 Rust 部署候选配置

不依赖 Python VideoRoll、Celery、Hatchet 或 Redis 调度。
PostgreSQL/pgvector 沿用原库、原表。历史版本可通过 Git 取回；
不提供自动停止旧服务或改生产库的命令。

Debian 构建机需安装 libssl-dev 以链接 libcrypto；数据库初始化与备份恢复步骤见 [数据库操作说明](../../migrations/README.md)。

## 进程与端口（默认全部回环）

| 角色 | 程序 | 端口 |
|---|---|---|
| Orchestrator/API | videoroll-v2 api | 18080 |
| 工作流、Outbox、扫描、GC | videoroll-v2 worker | 无 |
| Bilibili | videoroll-v2 service bilibili-publisher | 18082 |
| Subtitle | videoroll-v2 service subtitle-service | 18083 |
| YouTube | videoroll-v2 service youtube-ingest | 18084 |
| Egress | videoroll-egress | 18086 |
| SAU 控制及原生消费者 | videoroll-sau | 18087 |
| Web | Nginx | 13001 |

Worker 等待内部服务健康检查后才领取；Web 等待 API readiness。
默认不开启自动扫描和真实平台投稿。原浏览器 /api/* 映射到 /api/v1/*；
原 /api/v1/*、/render-workers/v1/* 保留 URI；实验 /api/v2/* 仅用于本机内部开发及测试，不经正式 Web 网关暴露。
原 Hatchet 诊断入口沿用原处理队列与运维页面，正式构建关闭独立 Rust V2 测试控制台。
外部 TLS 反代与访问控制需独立配置；内部 API/noVNC 不直接暴露公网。

独占 Rust 生产切换后，必须显式启用 `VIDEOROLL_V2_ALLOW_V1_PROVIDER_WRITES=true`
和 `VIDEOROLL_V2_ALLOW_V1_SUBTITLE_SETTINGS_WRITES=true`，否则模型服务、字幕等设置页面会在保存时返回 409。
部署模板已包含这两项；`preflight.sh` 在确认旧应用角色停止后检查它们，缺失时拒绝启动。
升级应保留现有环境文件，并验证已认证的设置写入路径，而非仅检查 GET/health；可提交缺少必填字段的无效请求确认进入参数校验且不修改数据。
不得因此打开测试专用回环、清理或远程渲染控制权限；这些能力独立审核。

工作台使用已认证的 `GET /api/v1/system/overview` 读取原 PostgreSQL 表的全局任务统计、最新工作流代际、有效作业租约、P1/P2 共享编码准入、实时业务进度及 GPU 等待信息，而非从最近 200 条任务的截断列表推算总数。历史失败和当前 Rust 任务分别标注；任务总数与阶段作业数不必相等。今日完成按数据库服务器时区计算。`GET /api/v1/system/resources` 继续提供 CPU、内存和 Intel PMU，并增加 NVIDIA 驱动显存/利用率/温度/功耗、进程角色和磁盘容量。采样失败返回未知，NVIDIA 探测每 10 秒共享缓存；概览每 3 秒共享缓存。本机节点读取已加载 systemd Worker 服务的在线状态和实际租约，不伪造远程注册或心跳；本机调度仍由处理队列控制。

## 第三方边界

下载器使用上游正式发布的 `yt-dlp_linux` 独立可执行文件，安装到
`/opt/videoroll/bin/yt-dlp`（校验发行文件 SHA-256，root 持有、0755）；
Deno 独立安装到 `/usr/local/bin/deno`，确保服务 PATH 可发现。
Rust 通过 `VIDEOROLL_V2_YT_DLP` 直接调用，不依赖旧 Python 虚拟环境。
升级时先以服务用户验证 `--version` 及公开 YouTube 视频的 `--simulate`，
确认 JavaScript 挑战使用 Deno，再原子替换可执行文件。
保留 aria2c、FFmpeg/FFprobe、远程 RenderWorker。SAU 保留
Python/Playwright 浏览器引擎，账号检查、登录、任务执行控制与持久
投递由 Rust 管理；启用前独立配置 CLI、X11/noVNC/websockify 和 cookie
目录，仍使用 scoped grant 的 auth_request。保留 YouDub 的 Python
模型运行时、桥接、VoxCPM2/MOSS-TTS/Demucs，准备完整上游子模块及模型依赖，
不与活跃旧 runtime 共用。保留 ffplayout 服务，原 loopback 8787
反代与媒体导入路径。无需强制将第三方模型/浏览器引擎改写为 Rust。

## 可选 MOSS-TTS-v1.5 配音 Provider

YouDub 的 ASR、Demucs、人声参考切分、音频对齐/混音和视频合成流程保持不变；
TTS 可在 VoxCPM2 与 MOSS-TTS-v1.5（8B）之间切换。
MOSS 权重默认位于 /DATA/videoroll-moss-ab-20261203/models/MOSS-TTS-v1.5，
Audio Tokenizer 默认位于 /DATA/videoroll-moss-ab-20261203/models/MOSS-Audio-Tokenizer；
可通过 MOSS_TTS_MODEL_DIR 与 MOSS_TTS_CODEC_DIR 覆盖。
启动前必须核对配置、索引文件及全部权重分片；不完整时 Provider 不可选。

设置页通过 PUT /api/v1/settings/dubbing/provider 切换，
请求体为 {"provider":"voxcpm2"} 或 {"provider":"moss-tts"}。有排队或执行中的配音任务时拒绝切换。
新任务把 Provider 和模型指纹写入 YouDub source pin；历史任务按原 pin 恢复，
旧版未带 Provider 的 pin 继续使用 VoxCPM2，不会因全局设置变化而换模型。
任务详情页沿用设置页当前 Provider，重试时读取原 pin。

MOSS 默认 Batch 16（V100 实测）；可在设置页调整 1–32。
按预计语音长度分桶，参考音频按 SHA256 缓存（上限 256 MiB），OOM 时递归二分缩批，
单条失败独立重试，生成文件原子写入；恢复时跳过有效且非静音的片段。
MOSS 默认 Batch 16，保留 VoxCPM2 默认 Batch 32。V100 隔离基准（2026-12-04，
三条参考语音重复构造批次，解码每组四条）：Batch 8/16/32 综合吞吐分别为
2.16/4.05/4.75 倍实时，峰值 PyTorch 保留显存为 24.58/24.58/27.14 GiB。
Batch 16 为默认值，Batch 32 仅建议独占显卡时选用；保留已有显式配置。
2026-12-05 V100 共同驻留实测：主模型与 FP32 Audio Tokenizer 实际分配
24.09 GiB；Batch 16/24/32 综合吞吐 5.96/5.59/6.06 倍实时，
24/32 因 OOM 自动拆为 12+12/16+16。默认启用动态 Tokenizer 驻留
（MOSS_CODEC_RESIDENCY=adaptive），保留 MOSS_CODEC_RESIDENCY=window
作为保守回退。普通边界保留 4096 MiB，ASR 占用准入 lane 时保留
10500 MiB；不足则卸载 Tokenizer，主模型不动。生成 OOM 先卸载
Tokenizer 再尝试原批次，仍失败才缩批。TTS 完成后仍卸载 Tokenizer，
主模型遵循原空闲释放配置。FP16 Autocast 的参考 Token 一致率仅
92.67%，显存收益约 15 MiB，故保持 FP32。阶段日志记录计算等待、
执行耗时、PyTorch 分配/保留峰值及空闲显存；YouDub 状态包含各阶段
elapsed_seconds。上述基准是三条参考音频重复构造，不代表长视频实测。
MOSS 可通过 MOSS_TTS_FP16_CACHE_DIR 指定离线派生 FP16 checkpoint；默认
/ISSD/videoroll-model-cache/moss-tts-v1.5-fp16。moss_fp16_cache.py 负责构建，
校验源文件身份、派生文件及转换后的数值，原模型不变。缓存无效时回退原权重；
MOSS_TTS_FP16_CACHE=0 可禁用。服务运行时不创建或更新缓存。

MOSS 8B 使用 FP16。冷加载前要求至少 24,000 MiB 可用显存；
驻留模型执行时至少保留 5,000 MiB 可用显存。MOSS TTS 使用 GPU 独占协作锁，
等待正在执行的 CUDA ASR/Demucs 计算结束后再推理。Demucs 与 MOSS 还持有
整个显存分配生命周期的互斥锁；Demucs 可请求空闲 MOSS 释放权重。默认按需加载，
显式开启驻留时默认空闲 60 秒释放 GPU 权重（可配置 15–600 秒），保留 CPU
Processor/Tokenizer/参考编码缓存。已验证 ASR 与 MOSS 驻留共存及 Demucs
等待、释放、执行和再次加载；Batch 32 不承诺与 ASR 同时驻留。
Hugging Face 自定义模块缓存放在 runtime 的 .hf-modules，避免复用 root-owned
用户缓存。上线后仍需通过真实任务验证 ASR、Demucs、MOSS 和 VAAPI 渲染的整体调度。

## 构建与组装

正式发布使用受支持的 Node 22 和 lockfile 安装依赖，运行 build-web.sh。
Rust 原生历史 Fernet 认证解密依赖系统 OpenSSL 3 libcrypto；构建需
libssl-dev，部署需对应 libcrypto.so.3。原密钥仅在配置绝对路径后读取，
必须属于 videoroll 服务用户、权限 0600，不复制或写回生产历史密文。
Cargo 使用 cargo build --release --locked --bins；CARGO_TARGET_DIR 可设到
空间充足的磁盘。stage-release.sh 接受新绝对目录、Cargo 二进制目录、
Nginx 二进制与 mime.types，生成源码版本及 SHA256SUMS，不安装、不启动。
组装时按 stage-release.sh 的清单复制模型桥接脚本及同目录依赖，
包括 cuda_asr.py 与 gpu_cooperative.py；不要只复制 YouDub 桥接脚本，
否则新 Rust 版本可能调用到旧 CUDA 子进程实现。
应从干净提交构建，确保源码版本与产物一致；YouDub 子模块完整性需核实。
候选 release 放入 /opt/videoroll-rust/releases/<revision>，
审核后由运维设置 /opt/videoroll-rust/current。config/videoroll.env
按模板填写实际数据库/存储/密钥，root-owned 0600，不提交密钥。
创建专用 videoroll 用户/组，确认文件访问权限，复制 nginx.conf
和 systemd/ 下 units 及 worker drop-in。不要覆盖旧 target。
Nginx/MIME 包含在候选 release；系统依赖及 FFmpeg 仍需预先配置。

## 首次切换与日常启动

备份数据库/媒体、保留旧程序与配置；暂停所有旧、新任务生产者、消费者、
远程执行器并核查未完成外部操作。Rust migrate 必须显式执行，不在
systemd 启动时自动改库。通过 task-ownership-audit/adopt 与
outbox-audit/adopt 完成历史迁移。
在同一 native-only 环境下手动运行 standalone-preflight（无 --startup），
校验 migration 版本/checksum、历史所有权、旧工作流、投递账本、未知投稿、
存储目录与内部密钥配置。此检查只读，不证明真实平台回执或外部进程状态。
实际生产还需真实模型、平台和 GPU 测试；之后由运维启动独立 target。
systemd preflight 检查已知旧业务 unit、路径权限、执行文件，
运行 standalone-preflight --startup。日常重启时 Rust 未知投稿保持
隔离，不阻断全局恢复；旧所有权及旧投递仍阻止启动。
不要以 --startup 替代首次切换验收。无法自动探测所有手工启动、
容器或远程旧消费者。回滚前需停止 Rust 并核对外部副作用，依据验证过的
数据库恢复/逆向切换方案操作，不能直接启动旧队列导致重复投稿。

## NVIDIA CUDA 启动与异常恢复

NVIDIA 主机使用 `nvidia-device-preinit.sh` 和
`systemd/nvidia-device-preinit.service`。将脚本安装到
`/usr/local/libexec/videoroll/nvidia-device-preinit.sh`（0755），unit 安装到
`/etc/systemd/system/nvidia-device-preinit.service`（0644），执行 daemon-reload
并 enable。同时安装 `systemd/nvidia-device-preinit.timer` 到
`/etc/systemd/system/`，enable --now 该 timer，启动失败后也会每 60 秒重试。
初始化只补建缺失的计算设备节点（UVM major 从 /proc/devices 获取），不重置、
卸载驱动或覆盖已有节点；启动顺序位于 Rust Worker 前，不阻塞显示管理器。
以 videoroll 服务用户运行实际 PyTorch 张量计算，默认使用
`/DATA/youdub-runtime/venv/bin/python`；其他部署通过 systemd drop-in 的
`VIDEOROLL_GPU_PROBE_PYTHON`、`VIDEOROLL_GPU_PROBE_USER` 覆盖。
GPU 有活动计算进程时不额外创建 CUDA context；保留最近实际探测时间，
超过 5 分钟显示未知。探测结果原子写入 /run/videoroll-gpu-readiness.json。
非 NVIDIA 主机不安装此可选 service/timer。
CUDA ASR 在有语音的窗口内、GPU 锁前后进行就绪检测。YouDub 在推理进程内
执行张量计算，结构化 CUDA 暂不可用错误经专用退出码 46 返回 Rust；常驻
启动错误绑定本次 PID 及日志偏移。Rust 保留任务与已有断点、退还该次
领取的尝试计数，延迟 60 秒重新调度，不累计全局同类错误暂停样本。
其他模型错误仍按原重试和自动暂停策略处理，子进程退出时保留有限日志尾部。
已经手动暂停或已触发旧版全局熔断的队列仍须操作员明确恢复。

## 验证

VIDEOROLL_V2_TEST_NATIVE_DEPLOYMENT_ONLY=true bash rust/scripts/smoke-isolated.sh

仅临时 PostgreSQL 与本地进程；实际启动七个 Rust 角色及 Nginx，
检查旧浏览器 API、V1/V2、Worker 协议、桌面授权、静态页面和切换预检。
测试禁用真实模型与投稿；未安装 systemd 单元或绑定生产端口。

### Intel VAAPI local rendering

For local Intel GPU rendering, set `INTEL_GPU_RENDER_DEVICE` (for example `/dev/dri/renderD128`) in `videoroll.env`. Install the optional `systemd/videoroll-rust@worker.service.d/20-gpu-access.conf` drop-in so the worker receives the `render` and `video` supplementary groups; verify those groups exist on the host. Before enabling local render, check `vainfo --display drm --device <render-node>` and that the deployed FFmpeg exposes `ass`, `overlay_vaapi`, and the selected VAAPI encoder. The renderer preserves the profile GPU setting by default. Optionally set `VIDEOROLL_V2_RENDER_GPU_AUTO=true` to select the configured GPU even for profiles that do not request it. It probes hardware decode at runtime and safely falls back when the device/filter path is unavailable.
