import { RUST_V2_ENABLED } from "./lib/urls.js";
import SettingsLayout from "./components/SettingsLayout.js";
import { Button, ButtonLink, InlineNotice, TechnicalDetails, el } from "./components/ui.js";

// Allowlist module names; a user-provided hash must never become an import URL.
const routes = new Map([
  ["/", "DashboardPage"],
  ["/agents", "AgentPage"],
  ["/bilibili/discovery", "BilibiliDiscoveryPage"],
  ["/tasks", "TasksPage"],
  ["/tasks/new", "TaskNewPage"],
  ["/videos", "VideosPage"],
  ["/playout", "PlayoutPage"],
  ["/workflow", "WorkflowCenterPage"],
  ["/youtube/sources", "YouTubeSourcesPage"],
  ["/queue/render", "RenderQueuePage"],
  ["/render", "RenderManagementPage"],
  ["/knowledge", "KnowledgeBasePage"],
  ["/dictionaries", "DictionaryPage"],
  ["/operations", "OperationsPage"],
  ["/settings/auto", "SettingsAutoPage"],
  ["/settings/dubbing", "SettingsYouDubPage"],
  ["/settings/youtube", "SettingsYouTubePage"],
  ["/settings/publish", "SettingsPublishPage"],
  ["/settings/bilibili", "SettingsPublishPage"],
  ["/settings/asr", "SettingsASRPage"],
  ["/settings/translate", "SettingsTranslatePage"],
  ["/settings/review", "SettingsReviewPage"],
  ["/settings/storage", "SettingsStoragePage"],
  ["/settings/api", "SettingsApiPage"],
]);
if (RUST_V2_ENABLED) routes.set("/rust-v2", "RustV2Page");

export function resolveRoute(hash) {
  const raw = hash.replace(/^#/, "") || "/";
  const index = raw.indexOf("?");
  const search = index < 0 ? "" : raw.slice(index);
  let path = (index < 0 ? raw : raw.slice(0, index)).replace(/\/+$/, "") || "/";
  if (path === "/live") path = "/playout";
  if (path === "/settings") path = "/settings/auto";
  let page = routes.get(path);
  const params = {};
  const task = path.match(/^\/tasks\/([^/]+)$/);
  if (!page && task) {
    try {
      const id = decodeURIComponent(task[1]);
      if (!/[\\/?#]/.test(id) && id !== "." && id !== "..") {
        params.taskId = id;
        page = "TaskDetailPage";
      }
    } catch { /* malformed escape: render the not-found page */ }
  }
  return { path, page, params, query: new URLSearchParams(search), hash: `#${path}${search}` };
}

const guards = new Set();

export function beforeLeave(check, { signal } = {}) {
  const remove = () => guards.delete(check);
  if (!signal?.aborted) {
    guards.add(check);
    signal?.addEventListener("abort", remove, { once: true });
  }
  return remove;
}

export async function canLeave() {
  for (const check of guards) if (!await check()) return false;
  return true;
}

function fallback(title, message, error) {
  return InlineNotice({ tone: "warning", title, children: el("div", { className: "vr-stack" }, message,
    error && TechnicalDetails({ children: String(error) }),
    el("div", { className: "vr-actions" }, ButtonLink({ to: "/", children: "返回仪表盘" }),
      error && Button({ onClick: () => location.reload(), children: "重新加载" }))) });
}

export function startRouter({ outlet, feedback, realtime, onRoute }) {
  const lifetime = new AbortController();
  let current;
  let position = history.state?.vrPosition ?? 0;
  let pending = false;
  let pageController;

  async function mount(route) {
    pageController?.abort();
    pageController = new AbortController();
    const { signal } = pageController;
    // Separate mount points isolate late writes, even from pages awaiting an
    // unabortable API. A cleanup returned after navigation still runs once.
    const root = el("div", { className: "vr-page" });
    const loading = el("div", { className: "vr-loading", role: "status" }, "页面加载中…");
    root.append(loading);
    outlet.replaceChildren(route.page && route.path.startsWith("/settings/")
      ? SettingsLayout({ path: route.path, children: root }) : root);
    onRoute?.(route);
    if (!route.page) {
      root.replaceChildren(fallback("页面不存在", "此地址没有对应功能，请返回仪表盘继续操作。"));
      return;
    }
    try {
      const { default: Page } = await import(`./pages/${route.page}.js`);
      if (signal.aborted) return;
      loading.remove();
      const cleanup = await Page({
        root, signal, realtime, feedback,
        path: route.path, params: route.params, query: route.query,
        // A late completion from an old page must not redirect the active page.
        navigate: (to, options) => signal.aborted ? Promise.resolve(false) : navigate(to, options),
      });
      if (typeof cleanup === "function") {
        if (signal.aborted) cleanup();
        else signal.addEventListener("abort", cleanup, { once: true });
      }
    } catch (error) {
      if (signal.aborted) return;
      pageController.abort();
      root.replaceChildren(fallback("页面加载失败", "该页面暂不可用，请检查部署或稍后重试。", error));
    }
  }

  // Intercept same-page links before changing history. For browser back/forward
  // the hash has already changed; restore it if a dirty form rejects navigation.
  async function navigate(to, { replace = false, shallow = false, fromHistory = false } = {}) {
    const route = resolveRoute(to);
    if (lifetime.signal.aborted || pending) return false;
    route.hash = new URL(route.hash, location.href).hash;
    if (route.hash === current?.hash) {
      if (location.hash !== current.hash) history.replaceState({ vrPosition: position }, "", current.hash);
      return true;
    }
    // A page that already updated its own filters can mirror them to the URL
    // without losing local drafts. History traversal still mounts a fresh page.
    if (shallow && current?.path === route.path && !fromHistory) {
      if (replace) history.replaceState({ vrPosition: position }, "", route.hash);
      else history.pushState({ vrPosition: ++position }, "", route.hash);
      current.hash = route.hash;
      for (const key of [...current.query.keys()]) current.query.delete(key);
      for (const [key, value] of route.query) current.query.append(key, value);
      return true;
    }
    pending = true;
    let allowed = false;
    try {
      allowed = !current || await canLeave();
    } catch (error) {
      feedback.toast({ kind: "error", title: "无法离开页面", message: error.message });
    } finally {
      pending = false;
    }
    if (lifetime.signal.aborted) return false;
    if (!allowed) {
      // Undo a history traversal, rather than overwriting the preceding page
      // and leaving two copies of the same form in the history stack.
      const target = history.state?.vrPosition;
      if (Number.isInteger(target) && target !== position) history.go(position - target);
      else if (location.hash !== current.hash) history.replaceState({ vrPosition: position }, "", current.hash);
      return false;
    }
    if (replace || fromHistory) {
      if (fromHistory) position = history.state?.vrPosition ?? position + 1;
      history.replaceState({ vrPosition: position }, "", route.hash);
    } else {
      history.pushState({ vrPosition: ++position }, "", route.hash);
    }
    route.hash = location.hash;
    current = route;
    void mount(route);
    return true;
  }

  const options = { signal: lifetime.signal };
  document.addEventListener("click", event => {
    if (event.defaultPrevented || event.button || event.metaKey || event.ctrlKey || event.altKey || event.shiftKey) return;
    const link = event.target.closest?.('a[href^="#/"]');
    if (!link || link.hasAttribute("download") || (link.target && link.target !== "_self")) return;
    event.preventDefault();
    void navigate(link.hash);
  }, options);
  window.addEventListener("hashchange", () => navigate(location.hash, { fromHistory: true }), options);
  void navigate(location.hash, { replace: true });
  return () => {
    lifetime.abort();
    pageController?.abort();
  };
}
