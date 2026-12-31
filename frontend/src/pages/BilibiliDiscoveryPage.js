import BilibiliDiscoveryView from "../components/BilibiliDiscoveryView.js";
import { PageHeader, pageStyles } from "../components/ui.js";

export default function BilibiliDiscoveryPage({ root, signal }) {
  pageStyles(new URL("./BilibiliDiscoveryPage.css", import.meta.url), { signal });
  root.classList.add("bilibili-discovery");
  root.append(PageHeader({ title: "B站热点与活动",
    description: "浏览 B站实时公开排行榜和当前有效期内的活动。活动详情以B站官方页面为准。" }),
    BilibiliDiscoveryView({ signal }));
}
