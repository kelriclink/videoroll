import { Button, ButtonLink, InlineNotice, PageHeader, TechnicalDetails, el, pageStyles } from "../components/ui.js";
import { HATCHET_DASHBOARD_URL, RUST_NATIVE_DEPLOYMENT } from "../lib/urls.js";

export default function WorkflowCenterPage({ root, signal }) {
  pageStyles(new URL("./WorkflowCenterPage.css", import.meta.url), { signal });
  root.classList.add("workflow-center");
  const back = ButtonLink({ to: "/operations", children: "返回运维" });
  if (RUST_NATIVE_DEPLOYMENT) {
    root.append(
      PageHeader({ title: "工作流诊断（Rust）", description: "原生 PostgreSQL 工作流、租约与事件诊断，不依赖旧调度平台。" }),
      InlineNotice({ title: "Rust 原生调度", children: "日常任务执行、等待阶段与错误详情请使用原处理队列及任务详情页面。" }),
      el("div", { className: "vr-actions" }, ButtonLink({ to: "/queue/render", children: "处理队列" }), back));
    return;
  }

  let url;
  try { url = new URL(HATCHET_DASHBOARD_URL, location.href); } catch { /* 下方给出配置说明。 */ }
  const valid = url && ["http:", "https:"].includes(url.protocol) && !url.username && !url.password;
  root.append(PageHeader({ title: "工作流诊断（高级）",
    description: "用于排查执行器、工作流事件和底层重试。日常任务操作请使用“任务”和“处理队列”页面。",
    actions: [back, valid
      ? ButtonLink({ href: url.href, target: "_blank", rel: "noopener noreferrer", children: "新窗口打开" })
      : Button({ disabled: true, children: "新窗口打开" })],
  }));
  if (!valid) {
    root.append(InlineNotice({ title: "工作流诊断控制台未配置或地址无效", tone: "warning", children: [
      "生产任务不受影响。需要底层执行诊断时，再配置 Hatchet Dashboard 地址。",
      TechnicalDetails({ children: ["在启动前设置 ", el("code", {}, "VIDEOROLL_CONFIG.HATCHET_DASHBOARD_URL"),
        "（兼容 ", el("code", {}, "VITE_HATCHET_DASHBOARD_URL"), "），默认路径为 /workflow-ui/。"] }),
    ] }));
    return;
  }

  const loading = el("div", { className: "workflow-loading", role: "status" }, "正在加载 Hatchet Dashboard…");
  const error = InlineNotice({ tone: "warning", title: "无法确认 Hatchet Dashboard 已正常显示",
    children: "请尝试新窗口打开，并检查 Hatchet Dashboard 地址、反向代理以及浏览器 frame/CSP 策略。" });
  error.hidden = true;
  const frame = el("iframe", { title: "Hatchet 工作流控制台", src: url.href,
    allow: "clipboard-read; clipboard-write; fullscreen", referrerpolicy: "no-referrer" });
  // 跨域 iframe 的 load 不保证 HTTP 成功，始终保留直达链接。
  function finish(ok) {
    clearTimeout(timer);
    loading.hidden = true;
    error.hidden = ok;
  }
  const timer = setTimeout(() => finish(false), 20_000);
  frame.addEventListener("load", () => finish(true), { signal });
  frame.addEventListener("error", () => finish(false), { signal });
  root.append(error, el("div", { className: "workflow-frame" }, loading, frame));
  return () => { clearTimeout(timer); frame.remove(); };
}
