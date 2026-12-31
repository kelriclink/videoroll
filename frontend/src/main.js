import { authApi, ORCHESTRATOR_URL, setApiToken } from "./api.js";
import AuthGate from "./components/AuthGate.js";
import { createFeedback } from "./components/Feedback.js";
import { Button, ButtonLink, Link, el } from "./components/ui.js";
import { realtime } from "./lib/realtime.js";
import { RUST_V2_ENABLED, RUST_V2_FULL_UI_PREVIEW } from "./lib/urls.js";
import { canLeave, startRouter } from "./router.js";

const groups = [
  ["生产", [["/", "工作台"], ["/tasks", "任务"], ["/videos", "视频成品"],
    ["/youtube/sources", "YouTube 来源"], ["/bilibili/discovery", "B站热点与活动"]]],
  ["制作", [["/queue/render", "处理队列"], ["/agents", "Agent 工作区"], ["/render", "渲染节点"], ["/playout", "播控"]]],
  ["内容", [["/knowledge", "知识库"], ["/dictionaries", "词典"]]],
  ["系统", [["/operations", "运维"], ...(RUST_V2_ENABLED ? [["/rust-v2", "Rust V2 测试控制台"]] : []), ["/settings", "设置"]]],
];

function navigation() {
  return el("nav", { className: "vr-nav", "aria-label": "主导航" },
    ButtonLink({ to: "/tasks/new", tone: "primary", children: "＋ 新建任务" }),
    groups.map(([label, links]) => el("div", {}, el("h2", {}, label),
      links.map(([to, children]) => Link({ to, className: "vr-nav-link", children })))),
    el("div", { className: "vr-connection vr-caption", title: new URL(ORCHESTRATOR_URL, location.origin).href }, "后端已连接"));
}

function themeButton() {
  const button = Button({ className: "vr-icon", onClick() {
    const dark = document.documentElement.classList.toggle("dark");
    try { localStorage.setItem("videoroll-theme", dark ? "dark" : "light"); } catch {}
    update();
  } });
  function update() {
    const dark = document.documentElement.classList.contains("dark");
    button.textContent = dark ? "☀" : "☾";
    button.title = dark ? "切换到浅色模式" : "切换到黑暗模式";
    button.setAttribute("aria-label", button.title);
  }
  update();
  return button;
}

function mountApp() {
  const feedback = createFeedback();
  const logout = Button({ size: "xs", children: "退出", async onClick() {
    logout.disabled = true;
    try {
      if (!await canLeave()) return;
      logout.textContent = "退出中…";
      await authApi.logout();
      stopRouter();
      setApiToken("");
      location.reload();
    } catch (error) {
      feedback.toast({ kind: "error", title: "退出失败", message: error.message });
    } finally {
      logout.disabled = false;
      logout.textContent = "退出";
    }
  } });
  const drawer = el("dialog", { className: "vr-drawer", "aria-label": "主导航" },
    el("div", { className: "vr-between" }, el("strong", {}, "VideoRoll"),
      Button({ size: "xs", onClick: () => drawer.close(), children: "关闭" })), navigation());
  drawer.addEventListener("click", event => {
    if (event.target.closest("a") || (event.target === drawer && event.clientX > drawer.getBoundingClientRect().right)) drawer.close();
  });
  matchMedia("(min-width: 768px)").addEventListener("change", () => drawer.close());
  const header = el("header", { className: "vr-topbar" },
    el("div", { className: "vr-shell vr-between" },
      el("div", { className: "vr-actions" },
        Button({ className: "vr-icon vr-open-nav", "aria-label": "打开导航", onClick: () => drawer.showModal(), children: "☰" }),
        Link({ to: "/", className: "vr-brand", children: "VideoRoll" }), el("small", { className: "vr-tagline" }, "合规处理台")),
      el("div", { className: "vr-actions" }, themeButton(), logout)));
  const outlet = el("main", { tabindex: "-1" });
  const app = el("div", { className: "vr-app" }, header, drawer,
    RUST_V2_FULL_UI_PREVIEW && el("div", { role: "alert", className: "vr-notice", "data-tone": "warning" },
      "Rust 2.0 全页面隔离预览：当前 API 尚未完整迁移。此模式不可用于实际投稿，缺失功能应明确报错。"),
    el("div", { className: "vr-shell vr-layout" }, el("aside", {}, navigation()), outlet));
  root.replaceChildren(app);
  realtime.onStatus((status, code) => {
    const offline = status === "offline" || status === "reconnecting";
    for (const indicator of app.querySelectorAll(".vr-connection")) {
      indicator.classList.toggle("is-offline", offline);
      indicator.textContent = offline ? "实时连接中断" : "后端已连接";
    }
    if (code === 4401 || code === 4403) {
      feedback.toast({ kind: "warning", title: "实时连接未获授权", message: "请检查登录状态和访问权限，保存修改后刷新页面。" });
    }
  });
  const stopRouter = startRouter({ outlet, feedback, realtime, onRoute({ path }) {
    drawer.close();
    app.classList.toggle("vr-embedded", path === "/playout" || path === "/workflow");
    for (const link of app.querySelectorAll(".vr-nav-link")) {
      const to = link.hash.slice(1);
      if (path === to || path.startsWith(`${to}/`)) link.setAttribute("aria-current", "page");
      else link.removeAttribute("aria-current");
    }
    window.scrollTo(0, 0);
    outlet.focus({ preventScroll: true });
  } });
}

const root = document.getElementById("root");
AuthGate(root, mountApp);
