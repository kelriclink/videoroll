# 媒体与维护优化核对（基线 126c0b67）

按独立行为计数，32 项：已迁移 24，补上 2，保留差异 6。Rust 路径相对 `rust/src`，C 路径相对 `backend/c/src/services`；仅有 fixture、没有接入运行路径的算差异。已迁移表示表中所述规则，不表示整个模块等价。

|#|Rust 位置|规则与 C 对应|状态|
|---|---|---|---|
|1|media/hardware_admission.rs:90–121|i915 优先读 root 拥有且组/其他不可写的 PCI 样本，否则 debugfs local0 页数转换；`render_admission.c` memory_available|已迁移|
|2|media/hardware_admission.rs:84–105|拒绝未来时间与超过 5 秒的样本（纳秒边界），两个无符号字段，拒绝溢出、负数、粘连与多余内容；`render_admission.c` vr_render_memory_sample|补上|
|3|media/hardware_admission.rs:122–156|未知保留槽位限制；剩余 ASR/渲染至少 512/1024 MiB；总量覆盖 896+在用+候选+256；`render_admission.c` memory_available|已迁移|
|4|media/hardware_admission.rs:129–152|INT8/FP16/渲染占用 2400/4400/1100 MiB，锁内记录，异常值保守估算；`render_admission.c` inspect_lanes/reserve|已迁移|
|5|media/hardware_admission.rs:36,176–185,302,358|同一 rdev 最多 2 ASR/3 渲染，对方在用 1/2 时容量 1/0，对方排队时限 1；`render_admission.c` admit|已迁移|
|6|media/hardware_admission.rs:253,302–330|入队时间加估算（封顶 1200 秒），非阻塞票据锁、清理失主；`render_admission.c` scan_tickets/admit|已迁移|
|7|media/ffmpeg.rs:1190–1196|有效源按时长、像素、帧率、编码权重估算，限制 1–86400 秒；`local_render.c` encode|已迁移|
|8|media/ffmpeg.rs:271–303|软件 AV1 preset 默认 4、限 0–13；音频复制、passthrough、faststart；`local_render.c` software_encode|已迁移|
|9|media/ffmpeg.rs:511–530,564–590|VAAPI AV1 默认 24 上限 63，其他 23/51；preset 映射 1–8；`local_render.c` read_encode_profile/intel_quality|已迁移|
|10|media/ffmpeg.rs:572–585|100–120000 kbps；CBR max/buf 倍率 1/2，VBR 2/4；`local_render.c` vaapi_encode|已迁移|
|11|media/ffmpeg.rs:533–562|AV1 自动且未指定质量时取视频流码率 1.5 倍与像素率 ×0.016 较大值，250k–120M 向上整千；`local_render.c` try_vaapi|已迁移|
|12|media/ffmpeg.rs:472–503,910–916|单帧 VAAPI 预检，失败用软件解码上传；`local_render.c` vaapi_preflight|已迁移|
|13|media/ffmpeg.rs:1229–1237|自适应 VBR 被拒后先用原硬解重试 CQP，再尝试软件解码上传；显式模式不切 CQP；`local_render.c` vr_local_render_retry|补上|
|14|media/render_optimization.rs:127–173,289–294；media/ffmpeg.rs:712|事件缓存要求 ≥90 帧、≤8192 状态、变更率 ≤20%，缓存 64–1024 MiB；字幕带 ≥85% 放弃。`render_event_cache.c` 为离线规划，`local_render.c` 仍实时全帧，未接纹理生产与裁带|保留差异|
|15|media/render_devices.rs:40,67,127–154；media/ffmpeg.rs:1318–1358|NVIDIA 最小空闲默认 8192 MiB，3 秒/8192 字节探测、多卡绑定 UUID、AI 共享锁、两设备竞争；`local_render_policy.c` 仅策略，`local_render.c` 无 NVENC 路径|保留差异|
|16|media/render_devices.rs:157–163；media/ffmpeg.rs:1330–1341,1405|60 秒是策略模式设备失败冷却，不是成功探测缓存；C 单 Intel 路径同 Rust 普通 transcode，不跨任务缓存失败|保留差异|
|17|local_inference.rs:16–17；asr_broker.rs:23–26,177–180|256 KiB/12 MiB 请求响应上限；1800 秒准入等待与执行独立计时；`local_asr_controller.c`、`local_inference_child.c`|已迁移|
|18|local_inference.rs:46–106,610,648–666|OpenVINO 空闲 1–600 秒、GPU 默认至多 30 秒，CUDA 30–900 秒；卸载 12 秒超时、5 秒重试；`local_asr_plan.c`、`local_asr_controller.c`|已迁移|
|19|local_inference.rs:518–569|CUDA beam 1–8、重试 2–5、VAD 0.1–0.95；OpenVINO beam 1–32、tokens 1–2048；`local_asr_plan.c`|已迁移|
|20|asr_broker.rs:250–254|4 窗/15 秒突发、20 秒冷却、3 秒空档、5 秒等待门槛；`local_asr_controller.c` 不等同独立 broker，统计字段不算调度实现|保留差异|
|21|remote_render/routes.rs:431–465；service.rs:7|排除已上传，优先级排序 SKIP LOCKED 取 1、最多 5 次、租约 240 秒；`worker_claim.c`:745–753|已迁移|
|22|remote_render/protocol.rs:121–134；routes.rs:504–544|v2 心跳未传进度保留旧值、续约 240 秒，日志不续约；`render_management.c`:2155–2166，另一 wire 路径为 180 秒|已迁移|
|23|remote_render/routes.rs:37,825–846,1001–1047,1105–1112|上传上限 256 GiB，已登记结果走回执恢复而非再领；`worker_output_upload.c`、`worker_claim.c`、`render_recovery.c`:160–191（回执每批 4，普通清理 100）|已迁移|
|24|maintenance_terminal_storage_v1.rs:13–16,454–476,533|每页 128，任务 32，文件 1000；任务 SKIP LOCKED，表锁 NOWAIT；`terminal_cleanup_{page,run,plan}.c`|已迁移|
|25|maintenance_terminal_storage_v1.rs:53,227–229|清理租约 60–7200 秒，pending 按更新时间和 key 限 1–200；`terminal_cleanup_lock.c`、`terminal_pending.c`|已迁移|
|26|maintenance_terminal_storage_v1.rs:638–677|YouDub 候选 512、任务锁跳忙、90 秒预算；`terminal_youdub.c`、`terminal_cleanup_run.c`|已迁移|
|27|maintenance_workdir_v1.rs:358,379–403|目录年龄 0–86400 秒，维护锁 30–3600 秒；`workdir_maintenance.c`、`workdir_cleanup_lock.c`|已迁移|
|28|maintenance_publish_timeout_v1.rs:12,55,233–238,321|扫描门闩、按更新时间取 100，跳忙任务和 NOWAIT 表锁；`publish_timeout.c`:12–29,80,296|已迁移|
|29|storage_integrity.rs:168–206|三路按 C 排序分别限量再合并，1–500、额外一条判续页、超预算推迟哈希；`storage_integrity.c`:35–42,67,206,320|已迁移|
|30|task_manual.rs:630–634；task_ownership.rs:321,460–509|未指定回执时同任务同类最新，时间并列按 id 降序；`task_resume_recent.c`:25–30、`download_recovery.c`:158–161,248–249、`render_input.c`:44–77,206–223|已迁移|
|31|task_ownership.rs:402–525|完整 Python→Rust 接管（Hatchet 精确核销、许可/发布史、检查点冲突）未见 C 等价入口，`task_control.c`:347,369 仍拒绝未对账历史控制；不能用普通恢复替代接管|保留差异|
|32|maintenance_terminal_storage_v1.rs:708–712,821–831|后台终态扫描页长 128–1024、间隔 60–86400；`terminal_cleanup_run.c` 为显式清理，固定页、总扫描上限 20000，不等于后台循环|保留差异|

## 文件选择结论与验证

规则是**先选最新注册行，再验证**，不是在可读文件里选最新。普通渲染的当前代回执、显式字幕恢复计划按键和证据绑定，不属于查找历史候选。远端 `worker_claim.c`:794–799 同样区分固定输入与最新输入。`local_render.c` 若最新 final 无效可以从 raw 重新处理，但不会再找旧 final；这不同于 Rust 接管遇到冲突时拒绝接管。

`tests/render_local_differential.py` 的 `latest_registered` 在独立 pgvector/pgvector:pg18 中用相同时间、较大 UUID 缺文件的记录覆盖可读旧行：raw/SRT/ASS 失败且不生成 final，final 则复用 raw。另运行 `recovery` 验证暂停、过期租约、提交失败清理及重试。仅运行 C 分支，未运行 Rust 双端或真实 GPU 编码。`tools/build-backend.sh` 后显式构建运行 `vr_render_memory_sample_test`、`vr_render_retry_test`，分别验证计数/时间边界及重试状态序列。
