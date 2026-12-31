# 媒体处理服务域 C↔Rust 切换审查（subtitle / translation / youtube-ingest / egress / render）

> 审查人：review-services 子代理（lead 代为收尾，子代理因 API 错误中断）。
> 基线：main 14bb31dd（含坏缓存修复 0d812187）。
> 方法：逐功能完整读 Rust 参照实现 + C 实现，对比契约/状态机/外部工具调用/边界，
> 重点找「只有真跑生产才暴露」的差距。真实 FFmpeg + 隔离 PG18 做渲染对照验证。

## 一、已修复（本轮合入并部署）

### 1. 本地渲染坏缓存永久失败（高，已修 — 0d812187）

- **现象**：本地渲染确定路径上的坏缓存文件（probe 失败，或 MKV 无内嵌 SRT）会让 C
  渲染直接失败，且重试仍失败——坏缓存永远卡在路径上，任务无法推进。Rust 的行为是
  **跳过坏缓存并重新编码**。
- **修复**：保留历史坏叶（不覆盖），使用 lease 隔离的新叶重新编码，并按既有结算
  （settlement）注册结果。生成脚本遗留的 ASS 若**精确匹配**则可重用，否则 fail closed。
- **验证**：`build-backend.sh` 通过；真实 FFmpeg + Docker `pgvector/pgvector:pg18` 的
  `render_local_differential.py` 通过，覆盖 空文件 / 截断 / MKV 缺 SRT / 遗留 ASS 四类
  坏情况；正常四类用例 Rust/C 的解码、音频、receipt、replay 逐字节一致。
- **遗留**：GPU 路径未跑（见下「实机验收」）。

## 二、P1 差距（记录，需实机验收，不在本轮改）

### 2. 本地 GPU 编码策略（高，P1）

- **差距**：C 本地 GPU 仅使用 `INTEL_GPU_RENDER_DEVICE` + VAAPI；未采用 Rust 的
  **持久化多设备探测 / NVENC / 禁用软件回退** 策略。
- **影响**：有 NVIDIA GPU 的节点上，C 会走 Intel VAAPI 或（视配置）软件回退，而 Rust
  会用 NVENC 硬编并持久化多设备选择。禁用软件回退尤其关键——软件回退在慢节点上会把
  渲染拖到超时。
- **为何不在本轮改**：需要真实 GPU 硬件验收（NVENC 会话、多设备枚举、VAAPI 与 NVENC
  并存），无硬件下强改容易引入回归。
- **验收清单**：① NVENC 编码会话真实跑通；② 多设备探测/持久化选择；③ 禁用软件回退
  在慢节点生效；④ VAAPI 与 NVENC 并存时选择顺序与 Rust 一致。

## 三、保留差异（C 更严格，记录不放宽）

### 3. Egress 出口抓取的 header / 超时模型（中，保留）

- **差距**：C 的 egress 仅接受 `accept` / `user-agent` / `accept-language` 三个请求头，
  且**总超时覆盖所有重定向**；Rust 支持安全的自定义 header 与**每跳（per-hop）超时**。
- **仓内调用方核查**（确认无功能差距）：
  - Rust research agent 直接共用 egress 模块，仅用 `Accept`，`redirects=0`，外层有 12s
    限制 + DNS gate 3s；C agent 同样仅用 `Accept`。
  - youtube / index 抓取各走自己的 HTTP 客户端，不依赖 egress 网关。
  - **结论**：仓内无生产调用方依赖 C 不支持的额外 header 或多跳时限。
- **保留理由**：C 更严格 = 更安全（SSRF 面更小）。外部 `/fetch` 客户若依赖自定义
  header 或多跳超时，仍会受影响——记为外部契约差异，不放宽。
- **每跳 vs 总超时**：慢重定向链在 C 会耗尽总超时（Rust 每跳独立计时）。仓内无此
  依赖，记录为潜在外部差异。

## 四、实机验收清单（未验项汇总）

以下依赖真实硬件 / 真实外部服务，隔离测试与双端对照无法覆盖，切流前须实机验收：

| 项 | 依赖 | 说明 |
|---|---|---|
| GPU 编码（NVENC / 多设备 / 禁软件回退） | NVIDIA GPU 节点 | 见第 2 节 |
| CUDA ASR | CUDA GPU | 语音识别模型推理设备路径 |
| 真实 YouTube 下载 | 外网 + yt-dlp + 代理 | 下载/代理/自动发现的真实链路 |
| 真实 B站投稿 | B站账号 + cookie | UPOS 上传 / 投稿 / P2 / 字幕（另见 PUBLISH_C_CUTOVER_REVIEW.md） |
| 真实 SAU 发布 | 抖音/快手/小红书账号 | 浏览器执行（C 拒绝原生 worker 启动 flags，须保留 Rust 执行器） |
| 真实模型 provider | 模型服务端点 | 翻译 / 配音 / AI 审核的真实推理 |

## 五、切流前提（媒体域）

1. 坏缓存修复已部署（0d812187）——渲染不再因坏缓存永久失败。
2. GPU 策略差距（第 2 节）须在切流前实机验收；否则有 NVIDIA GPU 的节点行为与 Rust 不一致。
3. Egress 保留差异（第 3 节）对外部 `/fetch` 客户是契约收紧，切流公告需说明。
4. 实机验收清单（第 4 节）逐项核对——**不能只看 `/health` 200**。