import { renderManagementApi as api } from "../../api.js";
import { Button, Field, InlineNotice, Input, Link, Metric, SectionHeader, TechnicalDetails, el } from "../../components/ui.js";
import { actions, caption, date, keyedList, text } from "./dom.js";
import { ago, available, duration, executionLabel, fps, speed, telemetry } from "./telemetry.js";

function activeJob(job) {
  const state = caption(), summary = caption(), bar = el("progress", { max: 100, "aria-label": "渲染进度" });
  const task = job.task_id ? Link({ to: `/tasks/${encodeURIComponent(job.task_id)}`, children: `任务 ${job.task_id.slice(0, 8)}` }) : "渲染执行";
  const node = el("div", { className: "rm-job" }, actions(task, state), bar, summary);
  function update(item) {
    const t = telemetry(item);
    text(state, `${executionLabel(item.state)} · ${fps(t.fps)} · ${speed(t.speed)}`);
    bar.hidden = t.progress == null;
    if (!bar.hidden) bar.value = t.progress;
    text(summary, `${bar.hidden ? "—" : `${t.progress}%`} · 预计 ${duration(t.eta)}`);
  }
  return { node, update };
}

function status(w) {
  if (w.stale) return "失联";
  if (!w.enabled) return "已关闭";
  if (w.draining) return "停止接收新任务";
  return w.status === "online" ? "在线" : w.status === "busy" ? "忙碌" : w.status || "未知";
}

export function workerCard({ signal, act, dirty, pair, busy, drafts }, id) {
  let worker;
  const draft = drafts.get(id) ?? {};
  const title = el("span"), platform = el("span"), badge = el("span", { className: "vr-chip" });
  const counters = el("div", { className: "rm-counters" });
  const jobList = el("div", { className: "vr-stack" }), jobs = keyedList(jobList, activeJob), total = caption();
  const deviceList = el("div", { className: "vr-stack" }), devices = keyedList(deviceList, deviceRow);
  const gpu = el("div", { className: "vr-stack" }, caption("GPU 分配"), deviceList);
  const running = el("div", { className: "vr-stack" }, caption("当前任务"), jobList, total);
  const key = Input({ required: true, onInput: edit }), limit = Input({ type: "number", min: 1, max: 32, step: 1, required: true, onInput: edit });
  const drain = Button({ size: "xs", onClick: () => patch({ draining: !worker.draining }) });
  const enable = Button({ size: "xs", onClick: () => patch({ enabled: !worker.enabled }) });
  const save = Button({ size: "xs", tone: "primary", children: "保存节点设置", onClick: saveSettings });
  const reset = Button({ size: "xs", children: "放弃修改", onClick: discard });
  const recover = Button({ size: "xs", children: "生成恢复凭据", onClick: () => pair.create(worker) });
  const revoke = Button({ size: "xs", tone: "danger", children: "吊销节点凭据", onClick: () => act("已吊销节点凭据",
    () => api.revokeWorkerCredential(id, { signal }), { title: "吊销节点凭据", tone: "danger", confirmLabel: "吊销凭据",
      message: `${worker.name} 的现有长期凭据会立即失效。之后需要新的配对凭据才能重新接入。` }) });
  const node = el("article", { className: "rm-card vr-stack", "data-worker": id },
    SectionHeader({ title, description: platform, actions: badge }), counters, running, gpu, actions(drain, enable),
    TechnicalDetails({ summary: "节点设置与恢复", children: el("div", { className: "vr-stack" },
      el("div", { className: "rm-pair" }, Field({ label: "最大并发", children: limit }), Field({ label: "节点身份 ID", children: key })),
      actions(save, reset, recover, revoke), caption("修改节点身份 ID 只应在恢复或重新配对时使用；普通并发调整不需要修改它。")) }));

  function deviceRow() {
    let current;
    const name = el("strong"), info = caption();
    const button = Button({ size: "xs", onClick: () => {
      const { id: deviceId, enabled } = current;
      void act("已更新设备分配", () => api.controlDevice(id, deviceId, enabled === false, { signal }));
    } });
    function update(device) {
      current = device;
      const off = device.enabled === false;
      const label = off ? "停止分配" : device.status === "cooldown" ? "故障冷却" : device.status === "online" ? "可用" : device.status === "busy" ? "忙碌" : device.status || "未知";
      text(name, device.name);
      text(info, `${label} · 当前任务 ${device.active_jobs ?? "—"}`);
      const unsupported = worker.device_control_supported === false;
      text(button, unsupported ? "仅支持整节点调度" : off ? "允许分配新任务" : "停止分配新任务");
      button.dataset.tone = off ? "primary" : "secondary";
      button.disabled = busy() || unsupported || worker.stale || !worker.credential_active || !device.id;
      button.title = worker.stale ? "节点失联" : !worker.credential_active ? "节点凭据未激活" : "";
    }
    return { node: el("div", { className: "rm-card vr-between" }, el("div", {}, name, info), button), update };
  }
  function edit() {
    key.setCustomValidity("");
    if (key.value !== worker.worker_key) draft.worker_key = key.value;
    else delete draft.worker_key;
    if (limit.value !== String(worker.max_concurrency)) draft.max_concurrency = limit.value;
    else delete draft.max_concurrency;
    if (Object.keys(draft).length) drafts.set(id, draft);
    else drafts.delete(id);
    dirty(`worker:${id}`, drafts.has(id));
    save.disabled = reset.disabled = busy() || !drafts.has(id);
  }
  function discard() {
    key.value = worker.worker_key;
    limit.value = worker.max_concurrency;
    edit();
  }
  function patch(body) {
    return act("节点设置已更新", () => api.controlWorker(id, body, { signal }));
  }
  async function saveSettings() {
    key.setCustomValidity(key.value.trim() ? "" : "节点身份 ID 不能为空。");
    if (!key.reportValidity() || !limit.reportValidity()) return;
    const diff = {};
    if (key.value.trim() !== worker.worker_key) diff.worker_key = key.value.trim();
    if (limit.valueAsNumber !== worker.max_concurrency) diff.max_concurrency = limit.valueAsNumber;
    if (!Object.keys(diff).length) return discard();
    const updated = await patch(diff);
    if (!updated || signal.aborted) return;
    worker = { ...worker, ...diff, ...updated };
    discard();
  }
  function update({ item, executions }) {
    worker = item;
    const model = item.capabilities?.gpu_model ?? item.capabilities?.gpu ?? item.resources?.gpu;
    text(title, item.name);
    text(platform, [item.platform, item.architecture, typeof model === "string" && model].filter(Boolean).join(" · ") || "渲染节点");
    text(badge, status(item));
    badge.dataset.state = item.stale ? "offline" : item.draining ? "draining" : item.status;
    counters.replaceChildren(Metric({ label: "运行中", value: item.active_jobs }), Metric({ label: "可用并发", value: `${available(item)} / ${item.max_concurrency}` }),
      Metric({ label: "最后心跳", value: ago(item.last_seen_at) }));
    jobs.sync(executions);
    running.hidden = !executions.length;
    const stats = executions.map(telemetry);
    const frames = stats.reduce((sum, t) => sum + (t.fps ?? 0), 0), rate = stats.reduce((sum, t) => sum + (t.speed ?? 0), 0);
    text(total, frames > 0 || rate > 0 ? `节点合计：${fps(frames)} · ${speed(rate)}` : "");
    const list = Array.isArray(item.resources?.devices) ? item.resources.devices : item.capabilities?.devices;
    devices.sync(Array.isArray(list) ? list : []);
    gpu.hidden = !devices.rows.size;
    text(drain, item.draining ? "恢复接收新任务" : "停止接收新任务");
    text(enable, item.enabled ? "关闭节点" : "启用节点");
    enable.dataset.tone = item.enabled ? "danger" : "primary";
    drain.disabled = busy() || !item.enabled;
    enable.disabled = recover.disabled = key.disabled = limit.disabled = busy();
    revoke.disabled = busy() || !item.credential_active;
    const nextKey = draft.worker_key ?? item.worker_key, nextLimit = draft.max_concurrency ?? String(item.max_concurrency);
    if (key.value !== nextKey) key.value = nextKey;
    if (limit.value !== nextLimit) limit.value = nextLimit;
    edit();
  }
  return { node, update };
}

export function enrollmentPanel({ act, signal, busy, dirty }) {
  let connection, edited = false;
  const address = Input({ placeholder: "https://video.example.com", onInput: controls });
  const label = Input({ placeholder: "例如：A380 渲染机", onInput: controls });
  const endpoint = caption(), result = el("div", { hidden: true });
  const save = Button({ children: "保存地址", onClick: async () => {
    const value = address.value.trim();
    const next = await act("地址已保存", () => api.updateConnection(value, { signal }));
    if (next && !signal.aborted) { edited = false; update(next); }
  } });
  const generate = Button({ tone: "primary", children: "生成一次性配对凭据", onClick: () => create() });
  const node = TechnicalDetails({ summary: "节点接入与恢复", children: el("div", { className: "vr-stack" },
    caption("首次接入节点、服务端记录丢失或需要重新配对时使用；日常渲染无需打开。"),
    actions(Field({ label: "服务器地址", children: address }), save), endpoint, actions(Field({ label: "节点备注", children: label }), generate), result) });
  function controls() {
    edited = !!connection && address.value !== connection.server_url;
    dirty("pair", edited || !!label.value);
    address.disabled = !connection || busy();
    save.disabled = address.disabled || !edited || !address.value.trim();
    label.disabled = generate.disabled = busy();
  }
  function update(next) {
    connection = next;
    if (!edited && next && address.value !== next.server_url) address.value = next.server_url;
    text(endpoint, next ? `节点接口：${next.server_url}${next.worker_api_path} · 协议 ${next.protocol_version ?? "—"}` : "节点接口：—");
    controls();
  }
  async function create(worker) {
    const note = worker ? `恢复 ${worker.name} · ${worker.worker_key}` : label.value.trim();
    const created = await act("已生成一次性配对凭据", () => api.createEnrollment({ label: note, ttl_minutes: 30 }, { signal }));
    if (!created || signal.aborted) return;
    if (!worker) label.value = "";
    controls();
    node.open = true;
    result.hidden = false;
    result.replaceChildren(InlineNotice({ title: "一次性配对凭据", tone: "warning", children: [el("code", {}, created.token),
      caption(`有效期 30 分钟，成功配对后立即失效。到期时间：${date(created.expires_at)}。不要把它当作长期节点凭据保存。`),
      Button({ children: "隐藏凭据", onClick: () => { result.hidden = true; result.replaceChildren(); } })] }));
    result.scrollIntoView({ block: "nearest" });
  }
  return { node, update, create };
}
