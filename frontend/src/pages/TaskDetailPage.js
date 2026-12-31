import { tasksApi } from "../api.js";
import { ButtonLink, InlineNotice, Link, PageHeader, Section, el, pageStyles } from "../components/ui.js";
import StatusBadge from "../components/StatusBadge.js";
import { createTaskController } from "../features/task-detail/controller.js";
import { action, actions, button, caption, details, external, failure, pct, stack } from "../features/task-detail/ui.js";
import { overview } from "../features/task-detail/overview.js";
import { currentWork } from "../features/task-detail/work.js";
import { media, logs } from "../features/task-detail/media.js";
import { subtitle } from "../features/task-detail/subtitle.js";
import { publish } from "../features/task-detail/publish.js";

const tabs = [["overview", "概览", overview], ["media", "媒体与资产", media], ["subtitle", "字幕 / 渲染", subtitle], ["publish", "投稿", publish], ["logs", "日志", logs]];
const stoppable = new Set(["CREATED", "INGESTED", "DOWNLOADED", "AUDIO_EXTRACTED", "ASR_DONE", "TRANSLATED", "SUBTITLE_READY", "RENDERED", "READY_FOR_REVIEW", "APPROVED"]);

export default function TaskDetailPage(context) {
  const { root, signal } = context;
  pageStyles(new URL("./TaskDetailPage.css", import.meta.url), { signal });
  root.classList.add("task-detail");
  const c = createTaskController(context);
  const { data: d, id, watch } = c;
  const back = ButtonLink({ to: "/tasks", children: "全部任务" });
  const refresh = button("刷新", () => c.reload());
  const title = el("span");
  const status = actions(), controls = actions(), error = stack(), notices = stack(), alerts = stack();
  const panels = stack();
  const bar = el("div", { role: "tablist", className: "td-tabs", "aria-label": "任务工作区" });
  c.onDeleted = message => root.replaceChildren(PageHeader({ title: "任务详情", description: id, actions: back }), InlineNotice({ tone: "danger", children: message }));
  c.switchTab = key => {
    c.set("tab", key);
    bar.querySelector(`#td-tab-${key}`).focus();
  };
  c.control = resume => c.write(resume ? "恢复任务" : "停止任务", async () => {
    if (resume ? d.task.status !== "CANCELED" : !stoppable.has(d.task.status)) throw new Error("任务状态已变化，请刷新");
    const task = await (resume ? tasksApi.resume : tasksApi.stop)(id, { signal: c.signal });
    if (task?.id === id) c.set("task", task);
    await c.refresh();
    return resume ? "已请求恢复处理" : "已请求停止处理";
  }, { message: resume ? "将从停止前的阶段恢复此任务。" : "仅停止此任务，保留已生成的文件。", tone: resume ? "warning" : "danger", confirmLabel: resume ? "恢复" : "停止" });
  const badges = [];
  for (const [key, label, mount] of tabs) {
    const badge = el("span", { className: "vr-chip" });
    badges.push(badge);
    bar.append(button([label, badge], () => c.switchTab(key), { id: `td-tab-${key}`, role: "tab", "aria-controls": `td-${key}`, tone: "ghost" }));
    const panel = el("div", { id: `td-${key}`, className: "vr-stack", role: "tabpanel", tabindex: 0, "aria-labelledby": `td-tab-${key}`, hidden: true });
    mount(c, panel);
    panels.append(panel);
  }
  bar.addEventListener("keydown", event => {
    const index = tabs.findIndex(([key]) => d.tab === key);
    const next = { Home: 0, End: tabs.length - 1, ArrowRight: (index + 1) % tabs.length, ArrowLeft: (index + tabs.length - 1) % tabs.length }[event.key];
    if (typeof next !== "number") return;
    event.preventDefault();
    c.switchTab(tabs[next][0]);
  });
  root.append(PageHeader({ title: ["任务详情", title], description: id, actions: [controls, refresh, back] }),
    notices, Section({ className: "vr-stack", children: [status, error, bar] }), alerts, panels);
  watch("tab task", () => {
    panels.hidden = !d.task;
    tabs.forEach(([key], i) => {
      const selected = d.tab === key;
      bar.children[i].setAttribute("aria-selected", String(selected));
      bar.children[i].tabIndex = selected ? 0 : -1;
      panels.children[i].hidden = !selected;
    });
  });
  watch("task assets jobs subtitles", () => {
    if (!d.task) return;
    const counts = [0, d.assets.length, currentWork(d).counts || d.subtitles.filter(item => item.status === "failed").length, d.jobs.length, c.assets("log").length];
    badges.forEach((badge, i) => { badge.hidden = !counts[i]; badge.textContent = counts[i]; });
  });
  let lastStatus, lastError;
  watch("task errors subtitles render", () => {
    const task = d.task;
    if (!task) { status.textContent = d.errors.task ? "任务读取失败，请重试。" : "加载中…"; return; }
    title.textContent = task.display_title ? ` · ${task.display_title}` : "";
    const { heading } = currentWork(d);
    status.replaceChildren(heading ? el("strong", {}, heading) : StatusBadge({ status: task.status }), caption(task.source_type, " · ", task.source_license),
      external(task.source_url, task.source_url) ?? "", task.bilibili_upload ? caption(`B站上传 ${pct(task.bilibili_upload.progress)}`) : "");
    if (lastStatus !== task.status) {
      lastStatus = task.status;
      controls.replaceChildren();
      if (stoppable.has(lastStatus)) controls.append(action(c, "停止任务", () => c.control(false), { tone: "danger" }));
      if (lastStatus === "CANCELED") controls.append(action(c, "恢复任务", () => c.control(true)));
    }
    if (lastError !== task.error_message) {
      lastError = task.error_message;
      error.replaceChildren(failure(lastError, task.error_code) ?? "");
    }
  });
  watch("errors", () => {
    const entries = Object.entries(d.errors);
    notices.hidden = !entries.length;
    if (entries.length) notices.replaceChildren(InlineNotice({ tone: d.errors.task ? "danger" : "warning",
      title: `未能刷新：${entries.map(([key]) => c.names[key]).join("、")}`,
      children: ["保留上次成功的数据。可点击刷新重试。", details(entries.map(([key, message]) => `${c.names[key]}：${message}`).join("\n"))] }));
  });
  watch("alerts", () => {
    alerts.hidden = !d.alerts.length;
    if (d.alerts.length) alerts.replaceChildren(InlineNotice({ tone: "warning", title: `任务告警 · 兼容性回退 / 失败（${d.alerts.length}）`, children: [
      d.alerts.slice(0, 8).map(item => el("div", {}, item.severity === "critical" && "严重 · ", item.title, "：", item.message, caption(item.details?.reason, " ", item.details?.pipeline))),
      Link({ to: "/operations", children: "前往告警中心查看及确认" }),
    ] }));
  });
  c.start();
  return c.dispose;
}
