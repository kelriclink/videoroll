import { renderManagementApi } from "../api.js";
import { Button, Field, InlineNotice, Input, Section, SectionHeader, Select, el, pageStyles } from "./ui.js";

const grid = (...items) => el("div", { className: "gpu-grid" }, items);
const option = (value, label = value) => el("option", { value }, label);

/** Independent versioned form. setJobs updates occupancy, never the editable policy. */
export function LocalDeviceProfiles({ signal, feedback, onDirty = () => {} }) {
  pageStyles(new URL("./LocalDeviceProfiles.css", import.meta.url), { signal });
  const reload = Button({ children: "重新读取", onClick: () => run(false) });
  const save = Button({ tone: "primary", children: "保存 GPU 配置", onClick: () => run(true) });
  const unsaved = el("span", { className: "vr-chip", hidden: true, role: "status" }, "GPU 参数未保存");
  const status = el("div", { className: "vr-caption" }, "正在读取设备策略…");
  const notice = el("div", { hidden: true });
  const form = el("fieldset", { className: "vr-stack" });
  const node = Section({ className: "gpu-profiles vr-stack", children: [
    SectionHeader({ title: "独立 GPU 渲染参数", description: "自动处理和渲染管理共用，单独保存。自动模式底部保存和恢复默认均不影响这里。", actions: [unsaved, reload, save] }),
    notice, status, form,
  ] });
  let view, draft, jobs;
  let dirty = false, busy = false, conflict = false;
  const counts = { intel: el("span"), nvidia: el("span") };
  node.saveButton = save;
  node.setJobs = next => {
    jobs = next;
    if (!draft) return;
    for (const key of Object.keys(counts)) {
      const backend = key === "intel" ? "vaapi" : "nvidia";
      const assigned = jobs?.filter(job => job.state === "running" && job.render_progress?.backend === backend).length;
      counts[key].textContent = `${assigned == null ? "并发上限" : `已分配 ${assigned} /`} ${draft[key].slots ?? "—"} 路`;
    }
  };

  function update() {
    dirty = !!view && JSON.stringify(draft) !== JSON.stringify(view.profiles);
    onDirty(dirty);
    form.disabled = reload.disabled = busy;
    save.disabled = busy || !view || conflict || (!dirty && view.configured);
    unsaved.hidden = !dirty;
    node.setJobs(jobs);
  }

  function toggle(obj, key, label) {
    return el("label", { className: "vr-actions" }, el("input", { type: "checkbox", checked: obj[key],
      onChange: e => { obj[key] = e.target.checked; update(); } }), label);
  }
  function number(obj, key, label, min, max, required = false) {
    return Field({ label, children: Input({ type: "number", min, max, required, value: obj[key],
      onInput: e => { obj[key] = e.target.value === "" ? null : e.target.valueAsNumber; update(); } }) });
  }
  function device(key) {
    const p = draft[key];
    const intel = key === "intel";
    const depth = Select({ value: p.bit_depth ?? "", children: [option("", "跟随源视频"), option(8, "8 bit"), option(10, "10 bit")],
      onChange: () => { p.bit_depth = depth.value ? Number(depth.value) : null; update(); } });
    const quality = el("span");
    function sync() {
      depth.disabled = p.codec === "h264";
      quality.textContent = !intel && p.rate_control === "auto" ? "自动失败回退 QP（默认 23）" : "质量值（留空自动）";
    }
    function select(name, label, choices) {
      return Field({ label, children: Select({ value: p[name] ?? "", children: choices, onChange: e => {
        p[name] = e.target.value || null;
        if (!intel && p.codec === "h264") depth.value = p.bit_depth = 8;
        sync(); update();
      } }) });
    }
    sync();
    return el("div", { className: "gpu-device vr-stack" },
      el("div", { className: "vr-between" }, el("strong", {}, intel ? "Intel Arc A380 · VAAPI" : "NVIDIA Tesla V100 · NVENC"), toggle(p, "enabled", "接收任务")),
      el("div", { className: "vr-caption" }, counts[key]),
      grid(number(p, "slots", "并发槽", 1, 3, true),
        select("codec", "编码格式", [option("task", "跟随任务"), intel && option("av1", "AV1"), option("h264", "H264"), option("hevc", "HEVC")]),
        !intel && Field({ label: "输出色深", hint: "10 bit 使用 HEVC Main10", children: depth }), number(p, "quality", quality, 0, intel ? 63 : 51),
        select("preset", "预设", [option("", "自动"), (intel ? ["ultrafast", "fast", "medium", "slow", "0", "4", "8", "13"] : ["p1", "p2", "p3", "p4", "p5", "p6", "p7"]).map(v => option(v))]),
        select("rate_control", "码率控制", [option("auto", "自动（自适应）"), ...["cqp", "vbr", "cbr"].map(v => option(v, v.toUpperCase()))]),
        number(p, "bitrate_kbps", "目标码率 kbps", 100, 120000)));
  }
  function apply(next) {
    if (next?.version == null || !next.profiles?.intel || !next.profiles?.nvidia) throw new Error("设备策略响应不完整，请重新读取。");
    view = next;
    draft = structuredClone(view.profiles);
    conflict = false;
    status.textContent = `${view.configured ? "设备策略已保存" : "尚未保存，仍使用原策略"} · 版本 ${view.version} · 节点并发上限 ${view.node_capacity ?? "—"} · 禁用只影响新领取的任务。`;
    form.replaceChildren(grid(device("intel"), device("nvidia")), grid(
      toggle(draft, "allow_device_codec", "未锁定编码的任务允许采用设备首选编码"), toggle(draft, "software_fallback", "允许 CPU 回退"),
      Field({ label: "NVIDIA 设备 UUID（单卡可留空）", children: Input({ value: draft.nvidia_uuid,
        onInput: e => { draft.nvidia_uuid = e.target.value || null; update(); } }) }),
      number(draft, "nvidia_min_free_mib", "NVIDIA 准入最低空闲显存 MiB", 1024, 32768, true)));
  }
  async function run(write) {
    if (busy || signal.aborted) return;
    if (write && (save.disabled || ![...form.elements].every(input => input.reportValidity()))) return;
    if (!write && dirty && !await feedback.confirm({ title: "重新读取 GPU 配置", message: "将丢弃未保存的 GPU 修改，其他设置不受影响。", confirmLabel: "重新读取", tone: "warning", signal })) return;
    if (busy || signal.aborted) return;
    busy = true; update();
    try {
      if (write && draft.nvidia.codec === "h264") draft.nvidia.bit_depth = 8;
      const next = write ? await renderManagementApi.saveLocalDeviceProfiles(view.version, draft, { signal })
        : await renderManagementApi.localDeviceProfiles({ signal });
      if (signal.aborted) return;
      apply(next);
      notice.hidden = true;
      if (write) feedback.toast({ kind: "success", title: "已保存 GPU 配置" });
    } catch (error) {
      if (signal.aborted) return;
      if (write && error.status === 409) conflict = true;
      if (!view) status.textContent = "尚未读取设备策略。";
      notice.hidden = false;
      notice.replaceChildren(InlineNotice({ tone: "danger", title: conflict ? "设备策略版本已变化，请先重新读取。" : "GPU 配置操作失败", children: error.message }));
    } finally {
      busy = false;
      if (!signal.aborted) update();
    }
  }
  void run(false);
  return node;
}
