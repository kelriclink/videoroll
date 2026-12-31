import { rustV2Request as api } from "../../api.js";
import { Button, Field, Input, Section, SectionHeader, Textarea, el } from "../../components/ui.js";
import { createRequestState } from "../../lib/requestState.js";
import { actions, caption, date, keyedList, text, warning } from "./dom.js";

const stages = new Map(Object.entries({ download: "下载", subtitle: "字幕与翻译", render: "渲染", dubbing: "中文配音", publish: "投稿", cleanup: "清理" }));
const states = new Map(Object.entries({ pending: "待处理", running: "进行中", awaiting: "等待外部执行结果", succeeded: "完成", failed: "失败", unknown: "外部结果待核实", canceled: "已取消" }));
const subtitleStates = new Map(Object.entries({ pending: "待同步", running: "正在准备", submitting: "正在提交", retry: "稍后重试", unknown: "提交结果待核实", submitted: "已提交字幕草稿", failed: "同步失败" }));
const isUnknownJob = job => job.state === "unknown" && job.stage === "publish";
const isUnknownSubtitle = row => row.state === "unknown" && row.inflight_cid != null;
const segment = encodeURIComponent;

// Keep the evidence form outside the polled list. Bind it to one exact target;
// a different CID/language/checksum must never receive the previous conclusion.
function reviewForm({ signal, feedback, dirty, connected, busy, write }, subtitle, reload) {
  const kind = subtitle ? "subtitle" : "publish";
  let target, current = false, saving = false, candidates = [];
  const scope = caption(), stale = el("p", { className: "vr-error" });
  const accepted = el("input", { type: "checkbox", onChange: controls });
  const receipt = Input({ placeholder: "平台稿件 ID（如 BV...）", "aria-label": "平台稿件 ID", onInput: controls });
  const proof = Textarea({ rows: 3, placeholder: "核对证据与时间（不少于 12 字符）", onInput: controls });
  const save = Button({ tone: "primary", children: subtitle ? "保存核实结论" : "记录核实结果", onClick: submit });
  const cancel = Button({ children: "取消", onClick: reset });
  const node = el("fieldset", { className: "v2-card vr-stack v2-review", hidden: true },
    el("legend", {}, subtitle ? "B站字幕草稿核实" : "B 站 / 外部平台投稿结果核实"), scope, stale,
    el("label", { className: "vr-actions" }, accepted, subtitle ? "已确认草稿存在（不勾选代表确认草稿不存在）" : "已确认平台发布成功"),
    receipt, Field({ label: "核实证据", children: proof }), actions(save, cancel));
  const changed = () => !!target && !!(accepted.checked || receipt.value || proof.value);
  function controls() {
    dirty(kind, changed());
    receipt.hidden = subtitle || !accepted.checked;
    save.disabled = busy() || saving || !current || !connected() || proof.value.trim().length < 12 || (!subtitle && accepted.checked && receipt.value.trim().length < 6);
    text(stale, current ? "" : "核实目标已变化或无法确认，请取消并重新选择。");
  }
  function reset() {
    target = null;
    node.hidden = true;
    accepted.checked = false;
    proof.value = receipt.value = "";
    controls();
  }
  async function canLeave() {
    return !saving && (!changed() || await feedback.confirm({ title: "放弃核实草稿？", message: "切换目标将清空当前核实说明。", tone: "warning", confirmLabel: "放弃修改", signal }));
  }
  const identity = row => subtitle ? JSON.stringify([row.publish_job_id, row.aid, row.inflight_cid, row.inflight_lan || "zh", row.inflight_checksum]) : row.id;
  async function open(row) {
    if (target && identity(target) === identity(row)) return proof.focus();
    if (!await canLeave() || signal.aborted) return;
    reset();
    target = row;
    validate(candidates);
    text(scope, subtitle ? `请先登录 B站创作中心，检查 aid ${row.aid} / cid ${row.inflight_cid} 的 ${row.inflight_lan || "zh"} 字幕草稿。`
      : `作业 ${row.id}。系统不会因超时自动重发。请先在平台创作中心确认实际是否存在稿件，避免重复投稿。确认已发布时须填写至少 6 字符的平台稿件 ID。`);
    node.hidden = false;
    controls();
    proof.focus();
  }
  function validate(rows) {
    candidates = rows;
    if (!target) return;
    current = rows.some(row => (subtitle ? isUnknownSubtitle(row) : isUnknownJob(row)) && identity(target) === identity(row));
    controls();
  }
  async function submit() {
    if (save.disabled || !target || saving || !connected()) return;
    const yes = accepted.checked, evidence = proof.value.trim();
    const json = subtitle ? { cid: target.inflight_cid, lan: target.inflight_lan || "zh", submitted: yes, evidence }
      : { accepted: yes, external_id: yes ? receipt.value.trim() : null, evidence };
    const path = subtitle ? `/bilibili/subtitles/${segment(target.publish_job_id)}/resolve` : `/jobs/${segment(target.id)}/resolve-unknown`;
    const message = subtitle ? `已人工核实 CID ${json.cid} / ${json.lan} 字幕草稿${yes ? "存在" : "不存在"}？系统将据此继续执行，请勿猜测。`
      : `这会更改投稿的最终状态。请确认你已在平台后台核对真实稿件：${yes ? `已发布 ${json.external_id}` : "未发布"}。`;
    saving = node.disabled = true;
    try {
      if (!await feedback.confirm({ title: subtitle ? "核实字幕草稿" : "核实投稿结果", message, confirmLabel: "确认记录", tone: "warning", signal }) || signal.aborted || !current) return;
      await write(path, json, () => { reset(); return reload(); });
    } finally { saving = node.disabled = false; controls(); }
  }
  return { node, open, reset, validate, canLeave };
}

export function timeline(options) {
  const { signal, connected, write, feedback } = options;
  const requests = createRequestState(null, { signal });
  const review = reviewForm(options, false, reload);
  let id, workflow, jobs = [];
  const summary = caption(), issue = el("div", { hidden: true }), grid = el("div", { className: "v2-grid" });
  const pause = Button({ children: "暂停", onClick: () => control("pause") });
  const resume = Button({ children: "继续", onClick: () => control("resume") });
  const cancel = Button({ children: "取消", tone: "danger", onClick: () => control("cancel") });
  const node = el("div", { className: "vr-stack", hidden: true }, actions(summary, pause, resume, cancel), issue, grid, review.node);
  const list = keyedList(grid, () => {
    let row;
    const name = el("strong"), state = el("span", { className: "vr-chip" }), detail = caption(), error = el("p", { className: "vr-error" });
    const check = Button({ tone: "warning", children: "人工核实平台结果", onClick: () => review.open(row) });
    return { node: el("div", { className: "v2-card vr-stack" }, el("div", { className: "vr-between" }, name, state), detail, error, check), update(job) {
      row = job;
      state.dataset.state = job.state;
      text(state, states.get(job.state) ?? job.state);
      text(name, stages.get(job.stage) ?? job.stage);
      text(detail, `重试次数：${job.attempts ?? "—"} / ${job.max_attempts ?? "—"}${job.state === "running" ? ` · 租约截止：${date(job.lease_until)}` : ""}`);
      text(error, job.last_error || "");
      check.hidden = !isUnknownJob(job);
    } };
  });
  function controls() {
    const state = workflow?.state;
    pause.hidden = state !== "running";
    resume.hidden = state !== "paused";
    cancel.hidden = pause.hidden && resume.hidden;
    pause.disabled = resume.disabled = cancel.disabled = options.busy() || !connected() || !!requests.state.error;
    review.validate(requests.state.error ? [] : jobs);
  }
  async function control(verb) {
    const selected = id;
    if (verb === "cancel" && !await feedback.confirm({ title: "取消当前 V2 工作流？", message: "进行中的外部投稿将保留待核实状态。", tone: "danger", confirmLabel: "取消工作流", signal })) return;
    if (signal.aborted || id !== selected || cancel.hidden || cancel.disabled) return;
    await write(`/workflows/${segment(id)}/${verb}`, undefined, reload);
  }
  async function reload() {
    if (!id || !connected()) return;
    const path = `/workflows/${segment(id)}`;
    const result = await requests.run(async signal => {
      const [next, rows] = await Promise.all([api(path, { signal }), api(`${path}/jobs`, { signal })]);
      if (next?.id !== id || !Array.isArray(rows)) throw new Error("工作流快照不匹配");
      return { next, rows };
    });
    if (!result || signal.aborted) return;
    warning(issue, result.error, "工作流读取失败");
    if (!result.error) {
      workflow = result.data.next;
      jobs = result.data.rows;
      text(summary, `工作流：${id.slice(0, 12)} · 状态：${workflow.state} · 当前阶段：${stages.get(workflow.current_stage) ?? workflow.current_stage ?? "未知"}`);
      list.sync(jobs);
    }
    controls();
  }
  function select(next) {
    requests.cancel();
    review.reset();
    id = next;
    workflow = null;
    jobs = [];
    list.sync(jobs);
    node.hidden = !id;
    issue.hidden = true;
    text(summary, "正在读取工作流…");
    controls();
    void reload();
  }
  return { node, select, controls, canLeave: review.canLeave, poll() { if (!requests.state.loading) void reload(); } };
}

export function subtitlePanel(options) {
  const { signal, connected } = options;
  const requests = createRequestState(null, { signal });
  const review = reviewForm(options, true, reload);
  const refresh = Button({ children: "刷新", onClick: reload, disabled: true });
  const issue = el("div", { hidden: true }), status = caption("等待测试接口连接…"), container = el("div", { className: "vr-stack" });
  const node = Section({ className: "vr-stack", children: [SectionHeader({ title: "B站原生字幕同步（独立于投稿）", actions: refresh,
    description: "已发布稿件不会因字幕同步失败而被撤销。遇到结果不明的草稿时，系统不会自动重复投稿字幕。核实的是字幕草稿，不是视频稿件是否发布。" }),
  issue, status, container, review.node] });
  const list = keyedList(container, () => {
    let row;
    const link = el("a", { target: "_blank", rel: "noopener noreferrer", className: "vr-link" });
    const state = el("span", { className: "vr-chip" }), info = caption(), error = el("p", { className: "vr-error" });
    const check = Button({ tone: "warning", onClick: () => review.open(row) });
    return { node: el("div", { className: "v2-card vr-stack" }, el("div", { className: "vr-between" }, link, state), info, error, actions(check)), update(item) {
      row = item;
      link.href = `https://www.bilibili.com/video/${segment(row.bvid)}`;
      text(link, row.bvid);
      state.dataset.state = row.state;
      text(state, subtitleStates.get(row.state) ?? row.state);
      text(info, `稿件 aid：${row.aid} · 应有分 P：${row.expected_parts} · 已提交字幕轨道：${Object.keys(row.submitted ?? {}).length} · 执行次数：${row.attempts}${row.state === "retry" ? ` · 下次重试：${date(row.next_attempt_at)}` : ""}`);
      text(error, row.last_error ?? "");
      check.hidden = !isUnknownSubtitle(row);
      text(check, `人工核实 CID ${row.inflight_cid} / ${row.inflight_lan || "zh"} 字幕草稿`);
    } };
  });
  function controls() {
    refresh.disabled = !connected() || requests.state.loading;
    review.validate(requests.state.error ? [] : requests.state.data ?? []);
  }
  async function reload() {
    if (!connected()) return;
    refresh.disabled = true;
    const result = await requests.run(async signal => {
      const rows = await api("/bilibili/subtitles", { query: { limit: 60 }, signal });
      if (!Array.isArray(rows)) throw new Error("无效字幕任务列表");
      return rows;
    });
    if (!result || signal.aborted) return;
    warning(issue, result.error, "字幕同步列表读取失败");
    text(status, result.data ? "没有待同步或历史字幕任务。" : "字幕任务尚未就绪。");
    status.hidden = !!result.data?.length;
    if (!result.error) list.sync(result.data, row => row.publish_job_id);
    controls();
  }
  return { node, controls, poll() { if (!requests.state.loading) void reload(); } };
}
