import { request } from "../api.js";
import { Button, Field, InlineNotice, Input, PageHeader, Section, SectionHeader, Select, TechnicalDetails, el, pageStyles } from "../components/ui.js";
import { createRequestState } from "../lib/requestState.js";
import { createUnsavedChangesGuard } from "../lib/unsavedChanges.js";
import { beforeLeave } from "../router.js";

const workers = {
  unconfigured: "未配置", not_started: "未启动", running: "运行中，等待首次轮询",
  idle: "空闲", busy: "忙碌", paused: "已暂停", fault: "故障", heartbeat_timeout: "心跳超时",
};
const models = { voxcpm2: "VoxCPM2", "moss-tts": "MOSS 8B" };
const endpoint = "/settings/dubbing";

function memoryStatus(native) {
  if (native.gpu_loaded === true) return "模型已驻留";
  if (native.resident_idle_released) return "空闲显存已释放";
  if (native.resident && native.resident_provider && native.resident_provider !== native.tts_provider) {
    return `正在从 ${models[native.resident_provider]} 切换到 ${models[native.tts_provider]}`;
  }
  if (native.resident) return "正在预热 / 执行中";
  return native.busy ? "任务使用中" : "按需加载";
}

function batchValues(native) {
  return native.tts_provider === "moss-tts"
    ? { auto: native.moss_auto_batch ?? true, size: String(native.moss_batch_size ?? 16), idle: String(native.moss_idle_seconds ?? 60) }
    : { auto: native.tts_auto_batch ?? true, size: String(native.tts_batch_size ?? 32) };
}

export default function SettingsYouDubPage({ root, signal, feedback }) {
  pageStyles(new URL("./SettingsYouDubPage.css", import.meta.url), { signal });
  root.classList.add("youdub");
  const state = createRequestState(null, { signal });
  const drafts = new Map();
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm,
    message: "离开会丢失尚未保存的配音批量设置。" });
  let native = null;
  let busy = false;
  let stale = true;

  const notice = el("div");
  const summary = el("div", { className: "youdub-summary" });
  const message = el("p", { className: "vr-muted" });
  const mossOption = el("option", { value: "moss-tts" }, "MOSS-TTS-v1.5 · 8B");
  const provider = Select({ children: [el("option", { value: "voxcpm2" }, "VoxCPM2（默认模型）"), mossOption],
    onChange() {
      const next = provider.value;
      if (next === native.tts_provider || native.active_jobs > 0 || (next === "moss-tts" && !native.moss_installed)) return;
      void write("provider", { provider: next }, `已切换到 ${models[next]}。仅影响新任务，历史任务仍按原模型恢复。`);
    } });
  const enable = Button({ tone: "primary", children: "启用配音", onClick: () => write("native", { enabled: true }, "已启用配音。") });
  const disable = Button({ children: "停用配音", onClick: () => write("native", { enabled: false }, "已停用配音。") });
  const refresh = Button({ children: "刷新", onClick: reload });
  const residentLabel = el("span");
  const residentHint = el("p", { className: "vr-caption" });
  const resident = el("input", { type: "checkbox", onChange() {
    void write("native", { enabled: true, resident: resident.checked }, "已更新 YouDub 驻留设置。");
  } });
  const auto = el("input", { type: "checkbox", onChange: edit });
  const size = Input({ type: "number", min: 1, max: 32, step: 1, required: true, onInput: edit });
  const idle = Input({ type: "number", min: 15, max: 600, step: 1, required: true, onInput: edit });
  const idleField = Field({ label: "驻留空闲释放（15–600 秒）", children: idle,
    hint: "仅释放 GPU 权重，保留 CPU 参考缓存，下次任务自动恢复。" });
  const batchHint = el("p", { className: "vr-caption" });
  const batchLabel = el("span");
  const unsaved = el("span", { className: "vr-caption" });
  const save = Button({ children: "保存批量设置", tone: "primary", onClick: saveBatch });
  const discard = Button({ children: "放弃修改", onClick() {
    drafts.delete(native.tts_provider);
    showBatch();
    updateControls();
  } });
  const advanced = TechnicalDetails({ summary: batchLabel, open: true, children: el("div", { className: "vr-stack" },
    idleField, el("label", { className: "vr-actions" }, auto, "启用自动批量推理"),
    Field({ label: "最大批量大小（1–32）", children: size }), batchHint,
    el("div", { className: "vr-actions" }, save, discard, unsaved)) });
  root.append(PageHeader({ title: "中文配音 · YouDub / VoxCPM2 / MOSS 8B" }),
    Section({ className: "vr-stack", children: [
      SectionHeader({ title: "配音模型选择", actions: refresh }), notice,
      Field({ label: "当前 TTS Provider", children: provider }), summary, message,
      el("p", { className: "vr-caption" }, "切换仅影响新建任务。已有任务按原模型恢复和重试，合成后沿用对齐与混音流程。队列清空后才能切换模型、停用配音或调整驻留。"),
      el("div", { className: "vr-actions" }, enable, disable),
      el("label", { className: "vr-actions" }, resident, residentLabel), residentHint, advanced,
    ] }));

  function mergeBatch(values) {
    const server = batchValues(native);
    const changes = {};
    for (const key of Object.keys(server)) {
      if (Object.hasOwn(values, key) && values[key] !== server[key]) changes[key] = values[key];
    }
    if (Object.keys(changes).length) drafts.set(native.tts_provider, changes);
    else drafts.delete(native.tts_provider);
    return { ...server, ...changes };
  }

  function edit() {
    mergeBatch({ auto: auto.checked, size: size.value, idle: idle.value });
    updateControls();
  }

  function showBatch() {
    // A server-side provider switch must not apply a Vox draft to MOSS or vice versa.
    const draft = mergeBatch(drafts.get(native.tts_provider) ?? {});
    auto.checked = draft.auto;
    if (size.value !== draft.size) size.value = draft.size;
    idleField.hidden = draft.idle == null;
    if (draft.idle != null && idle.value !== draft.idle) idle.value = draft.idle;
  }

  function updateControls() {
    const locked = busy || stale || !native;
    const active = native?.active_jobs > 0;
    const moss = native?.tts_provider === "moss-tts";
    const ready = moss ? native?.moss_installed : native?.installed;
    refresh.disabled = busy || state.state.loading;
    provider.disabled = locked || active;
    mossOption.disabled = native?.moss_installed !== true;
    enable.disabled = locked || !ready || native.enabled;
    disable.disabled = resident.disabled = locked || !native.enabled || active;
    auto.disabled = size.disabled = idle.disabled = locked;
    const dirty = drafts.has(native?.tts_provider);
    discard.disabled = busy || !dirty;
    save.disabled = locked || !dirty || !size.validity.valid || (moss && !idle.validity.valid);
    unsaved.textContent = drafts.size ? `未保存：${[...drafts.keys()].map(id => models[id]).join("、")}（切回对应模型可继续编辑）` : "";
    guard.setEnabled(drafts.size > 0);
  }

  function showStatus({ data, error, loading }) {
    if (loading) return updateControls();
    native = data?.native ?? null;
    const supported = native && ["youdub:voxcpm2", "youdub:moss-tts"].includes(native.engine) && Object.hasOwn(models, native.tts_provider);
    stale = Boolean(error) || !supported;
    notice.hidden = !stale;
    if (error) notice.replaceChildren(InlineNotice({ tone: "warning", children: `状态暂不可用${data ? "，保留上次数据" : ""}；${error.message}` }));
    else if (!data) notice.replaceChildren(el("span", { role: "status" }, "正在获取 YouDub 状态…"));
    else if (!supported) notice.replaceChildren(InlineNotice({ tone: "warning", children: "当前后端不是受支持的 YouDub 引擎，已禁用控制。请检查服务配置。" }));
    if (!supported) native = null;
    summary.hidden = message.hidden = advanced.hidden = !native;
    if (native) {
      const moss = native.tts_provider === "moss-tts";
      const label = models[native.tts_provider];
      const ready = moss ? native.moss_installed : native.installed;
      provider.value = native.tts_provider;
      resident.checked = Boolean(native.resident);
      summary.replaceChildren(...[
        `模型：${ready ? `${native.model || label} 已安装` : "尚未就绪"}`,
        `控制：${native.enabled ? "已启用" : "已停用"}`,
        `任务：${native.active_jobs ?? "未知"} 项`, `配音 Worker：${workers[data.worker?.state] ?? "未知"}`,
        `显存：${memoryStatus(native)}`, `接收任务：${native.accepting_jobs ? "是" : "否"}`,
      ].map(text => el("span", {}, text)));
      message.textContent = native.message ?? "";
      residentLabel.textContent = `任务结束后保留 ${label} 显存驻留`;
      residentHint.textContent = moss ? "MOSS 常驻启动至少需要约 24 GiB 可用显存。共享 GPU 时建议按需加载，批量推理由 Rust GPU 阶段调度控制。"
        : "默认按需加载。驻留需要足够的可用显存。";
      batchLabel.textContent = `${label} 批量语音生成 · 高级性能设置`;
      batchHint.textContent = (moss ? "MOSS 默认 Batch 16；Batch 32 仅建议独占 V100 时使用（实测峰值 27.14 GiB）。参考音频按 SHA256 编码缓存。" : "不同参考音频独立处理。")
        + "按预计语音长度分桶，显存不足时自动缩批，异常片段单独重试。修改仅影响下一次 TTS 阶段。";
      showBatch();
    } else {
      residentLabel.textContent = "任务结束后保留显存驻留";
      residentHint.textContent = "";
      resident.checked = false;
    }
    updateControls();
  }

  function saveBatch() {
    if (save.disabled) return;
    const id = native.tts_provider;
    const moss = id === "moss-tts";
    const json = moss ? { moss_auto_batch: auto.checked, moss_batch_size: size.valueAsNumber, moss_idle_seconds: idle.valueAsNumber }
      : { tts_auto_batch: auto.checked, tts_batch_size: size.valueAsNumber };
    void write(moss ? "moss-batch" : "batch", json, `${models[id]} 批量参数已保存，下次 TTS 阶段生效。`, id);
  }

  async function write(action, json, title, savedProvider) {
    if (busy || stale || !native || signal.aborted) return;
    busy = true;
    state.cancel();
    updateControls();
    try {
      await request(`${endpoint}/${action}`, { method: "PUT", json, signal });
      if (signal.aborted) return;
      if (savedProvider) drafts.delete(savedProvider);
      feedback.toast({ kind: "success", title });
      await read();
    } catch (error) {
      if (!signal.aborted) {
        showStatus(state.state);
        feedback.toast({ kind: "error", title: "配音设置更新失败", message: error.message });
      }
    } finally {
      busy = false;
      if (!signal.aborted) updateControls();
    }
  }

  function read() {
    return state.run(async signal => {
      const data = await request(endpoint, { signal });
      if (!data?.native) throw new Error("未返回配音引擎状态。");
      return data;
    });
  }
  function reload() { if (!busy && !state.state.loading) void read(); }
  state.subscribe(showStatus);
  reload();
  const timer = setInterval(reload, 5000);
  return () => clearInterval(timer);
}
