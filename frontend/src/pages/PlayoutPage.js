import { ButtonLink, InlineNotice, PageHeader, el, pageStyles } from "../components/ui.js";
import { FFPLAYOUT_URL } from "../lib/urls.js";

export default function PlayoutPage({ root, signal }) {
  pageStyles(new URL("./PlayoutPage.css", import.meta.url), { signal });
  root.classList.add("playout");
  let url;
  try { url = new URL(FFPLAYOUT_URL, location.href); } catch { /* Show configuration guidance below. */ }
  const valid = url && ["http:", "https:"].includes(url.protocol) && !url.username && !url.password;
  root.append(PageHeader({ title: "播控中心", description: "ffplayout 独立播控系统：Player、Media、Playlist、Logging 与 Configure。",
    actions: valid && ButtonLink({ href: url.href, target: "_blank", rel: "noopener noreferrer", children: "新窗口打开" }) }));
  if (!valid) {
    root.append(InlineNotice({ tone: "warning", children: "无法确定 ffplayout 地址。请检查 FFPLAYOUT_URL，默认通过本站的 /playout/ 路径访问。" }));
    return;
  }
  const loading = el("div", { className: "playout-loading", role: "status" }, "正在加载 ffplayout…");
  const error = InlineNotice({ tone: "warning", children: "无法确认 ffplayout 已加载。请尝试新窗口打开，并检查 /playout/ 反代和 ffplayout 容器状态。" });
  error.hidden = true;
  const frame = el("iframe", { title: "ffplayout 播控中心", src: url.href, allow: "autoplay; fullscreen", referrerpolicy: "no-referrer" });
  function finish(ok) {
    clearTimeout(timer);
    loading.hidden = true;
    error.hidden = ok;
  }
  // Cross-origin iframe load does not imply HTTP success. Keep the direct link available.
  const timer = setTimeout(() => finish(false), 20_000);
  frame.addEventListener("load", () => finish(true), { signal });
  frame.addEventListener("error", () => finish(false), { signal });
  root.append(error, el("div", { className: "playout-frame" }, loading, frame));
  return () => { clearTimeout(timer); frame.remove(); };
}
