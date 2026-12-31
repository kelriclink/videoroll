import { dashboardApi } from "../api.js";
import { createRequestState } from "../lib/requestState.js";
import { Button, EmptyState, InlineNotice, Link, Section, SectionHeader, el } from "./ui.js";

function formatCount(value) {
  const count = Number.isFinite(value) ? Math.max(0, value) : 0;
  if (count >= 1e8) return `${(count / 1e8).toFixed(1)}亿`;
  if (count >= 1e4) return `${(count / 1e4).toFixed(1)}万`;
  return Math.trunc(count).toLocaleString("zh-CN");
}

function formatTime(iso) {
  if (!iso) return "未更新";
  const date = new Date(iso);
  return Number.isNaN(date.getTime()) ? "时间未知" : date.toLocaleString("zh-CN");
}

// Feed URLs originate off-site. Do not accept script or data URLs.
function webUrl(value) {
  if (!value) return null;
  try {
    const url = new URL(value, location.href);
    if (url.protocol === "https:" || url.protocol === "http:") return url.href;
  } catch { /* Keep the text even if the source URL is malformed. */ }
  return null;
}

function entry(item, ranked) {
  const cover = webUrl(item.cover);
  const href = webUrl(item.url);
  const detail = ranked ? [
    el("p", { className: "vr-truncate vr-caption" }, item.uploader || "UP主未知", item.category && ` · ${item.category}`),
    el("p", { className: "vr-caption" }, `${formatCount(item.views)} 播放　${formatCount(item.likes)} 点赞`),
  ] : [
    item.description && el("p", { className: "vr-truncate vr-caption" }, item.description),
    el("p", { className: "vr-caption" }, `截止 ${formatTime(item.end_at)}　报名资格未核实`),
  ];
  return el("a", { href, target: "_blank", rel: "noopener noreferrer", className: "vr-feed-item" },
    ranked && el("strong", { className: "vr-muted" }, item.rank),
    cover && el("img", { src: cover, alt: "", loading: "lazy", referrerpolicy: "no-referrer" }),
    el("div", {}, el("h3", { className: "vr-clamp" }, item.title), detail),
    href && el("span", { "aria-hidden": true }, "↗"));
}

function feed(data, ranked, compact, loading) {
  const title = ranked ? `热门视频 · ${data?.source === "热门综合" ? "热门综合" : "排行榜"}` : "当前公开活动";
  const label = ranked ? "B站排行榜" : "公开活动";
  const items = data?.items ?? [];
  let notice;
  if (!data && loading) notice = EmptyState({ children: `正在加载${label}…` });
  else if (data?.error) notice = InlineNotice({ tone: "warning", children: [data.error, data.stale && "（以下为历史快照）"] });
  else if (!items.length) notice = EmptyState({ children: `当前暂无可显示的${label}。` });
  return el("div", { className: "vr-stack" },
    el("div", { className: "vr-between" }, el("h3", {}, title), el("span", { className: "vr-caption" }, `更新 ${formatTime(data?.fetched_at)}`)),
    notice, items.slice(0, compact ? 5 : ranked ? 20 : 30).map(item => entry(item, ranked)));
}

export default function BilibiliDiscoveryView({ compact = false, signal }) {
  const state = createRequestState(null, { signal });
  const refresh = Button({ size: "xs", onClick: () => load(true) });
  const contents = el("div", { className: "vr-stack" });
  function load(force) {
    return state.run(requestSignal => dashboardApi.discovery({ signal: requestSignal, force }));
  }
  state.subscribe(({ loading, data, error }) => {
    refresh.disabled = loading;
    refresh.textContent = loading ? "获取中…" : "刷新";
    if (loading && data) return;
    contents.replaceChildren();
    if (error) contents.append(InlineNotice({ tone: "warning", children: `数据请求失败，已保留之前加载的内容。${error.message}` }));
    contents.append(el("div", { className: "vr-feed-grid" },
      feed(data?.ranking, true, compact, loading), feed(data?.activities, false, compact, loading)),
      el("p", { className: "vr-caption" },
        data?.note ?? "公开活动仅供浏览，并不代表已报名、符合活动规则或可在投稿时使用 mission_id。",
        (data?.ranking?.stale || data?.activities?.stale) && " 部分信息来自旧缓存。"));
  });
  void load(false);
  return Section({ className: "vr-stack", children: [
    SectionHeader({ title: "B站热点与活动", description: "B站官方排行榜（失败时使用热门综合）与公开活动目录 · 缓存约 5 分钟",
      actions: [compact && Link({ to: "/bilibili/discovery", children: "查看全部" }), refresh] }),
    contents,
  ] });
}
