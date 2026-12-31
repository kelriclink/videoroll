import { tasksApi } from "../../api.js";
import { Input, Select, el } from "../../components/ui.js";
import { createRequestState, loadSlices } from "../../lib/requestState.js";
import { action, actions, blocked, button, caption, card, date, details, download, field, grid, option, progress, rows, section, stack } from "./ui.js";

const kinds = { video_raw: "原视频", video_final: "最终视频", video_dubbed: "中文配音版", metadata_json: "元信息", cover_image: "封面", subtitle_srt: "SRT 字幕", subtitle_ass: "ASS 字幕", log: "日志" };
const statuses = { idle: "等待下载", preparing: "正在准备", downloading: "正在下载", processing: "正在合并与校验", uploading: "正在保存到媒体库", completed: "下载完成", failed: "下载失败" };
function size(bytes) {
  if (!Number.isFinite(bytes) || bytes < 0) return "—";
  const i = Math.min(4, Math.max(0, Math.floor(Math.log2(bytes || 1) / 10)));
  return `${(bytes / 1024 ** i).toFixed(i ? 1 : 0)} ${["B", "KB", "MB", "GB", "TB"][i]}`;
}

export function media(c, panel) {
  const { data: d, id, signal, watch } = c;
  const meta = stack(), status = stack(), list = stack();
  function showMeta(value) {
    if (!signal.aborted && value) meta.replaceChildren(el("strong", {}, value.title), caption(value.uploader, " · ", value.upload_date), details(value, "查看源视频信息"));
  }
  c.downloadSource = async () => {
    if (!c.youtube() || d.download?.active) throw new Error("请检查来源链接或等待当前下载完成");
    const revision = c.draftRevision();
    try {
      const result = await tasksApi.youtubeDownload(id, { signal });
      signal.throwIfAborted();
      showMeta(result.metadata);
      if (result.cover_asset) c.pickCover(result.cover_asset, false);
      try { await c.generateSource(revision); }
      catch (error) { if (!signal.aborted) c.feedback.toast({ kind: "warning", title: "视频已下载，但未生成投稿草稿", message: error.message }); }
    } finally {
      if (!signal.aborted) await c.refresh(["assets", "download", "task"]);
    }
  };
  const getVideo = action(c, "下载视频", () => c.write("视频已下载", c.downloadSource), { tone: "primary" });
  const getMeta = action(c, "获取视频信息", () => c.write("已获取视频信息", async () => showMeta((await tasksApi.youtubeMeta(id, { signal })).metadata)));
  const youtube = section("YouTube 来源", [status, meta], [getMeta, getVideo]);
  watch("task download", () => {
    youtube.hidden = !c.youtube();
    const p = d.download;
    blocked(c, getVideo, p?.active);
    if (!p) { status.textContent = "暂无下载进度"; return; }
    status.replaceChildren(progress(statuses[p.status] ?? p.status, p.progress),
      caption(`${size(p.downloaded_bytes)} / ${size(p.total_bytes)} · ${size(p.speed_bytes_per_second)}/s · 剩余 ${p.eta_seconds ?? "—"} 秒`),
      caption(p.filename, " ", p.download_backend, p.configured_connections ? ` · 连接 ${p.active_connections ?? "—"}/${p.configured_connections}` : ""), p.error ?? "");
  });
  function upload(cover) {
    const label = cover ? "封面" : "原视频";
    const input = Input({ type: "file", accept: cover ? "image/*" : "video/*" });
    const submit = action(c, `上传${label}`, () => c.write(`${label}已上传`, async () => {
      const file = input.files[0];
      if (!file) throw new Error(`请选择${label}`);
      const result = await (cover ? tasksApi.uploadCover : tasksApi.uploadVideo)(id, file, { signal });
      signal.throwIfAborted();
      if (cover) c.pickCover(result, true);
      if (input.files[0] === file) { input.value = ""; update(); }
      await c.refresh(["assets", "task"]);
    }), { disabled: true });
    function update() { blocked(c, submit, !input.files.length); c.mark(label, input.files.length); }
    input.addEventListener("change", update);
    return card(field(`选择${label}`, input), actions(submit));
  }
  const display = rows(list, asset => {
    const final = asset.kind === "video_final";
    const link = d.playout.find(item => item.asset_id === asset.id && item.status === "ready");
    const add = () => c.write("已加入播控", async () => {
      const result = await tasksApi.addToPlayout(id, asset.id, { signal });
      c.set("playout", [...d.playout.filter(item => item.asset_id !== asset.id), result]);
      return result.relative_media_path;
    });
    const remove = () => c.write("删除最终视频资产", async () => {
      if (!c.assets("video_final").some(item => item.id === asset.id)) throw new Error("成品已变化，请刷新");
      await tasksApi.deleteAsset(id, asset.id, { signal });
      await c.refresh(["assets", "playout"]);
    }, { message: `将从存储中删除该成品：${asset.storage_key}。此操作不可撤销。`, tone: "danger", confirmLabel: "删除" });
    return card(el("div", { className: "vr-between" }, el("strong", {}, kinds[asset.kind] ?? asset.kind), caption(size(asset.size_bytes), " · ", date(asset.created_at))),
      el("code", {}, asset.storage_key), actions(download(id, asset), final && (link ? caption("已加入播控 · ", link.relative_media_path)
        : c.available("playout") ? action(c, "加入播控", add) : button("重查播控状态", () => c.load("playout", true))),
      final && action(c, "删除成品", remove, { tone: "danger", disabled: !c.available("assets") })), details(asset));
  }, "暂无媒体资产");
  watch("assets playout errors", () => display(d.assets, [d.playout, c.available("playout"), c.available("assets")]));
  panel.append(youtube, section("上传媒体", grid(upload(false), upload(true))), section("媒体与资产", list, button("刷新资产", () => c.refresh(["assets", "playout"]))));
}

export function logs(c, panel) {
  const { data: d, signal } = c;
  const selection = Select({ "aria-label": "日志文件", children: option("combined", "合并日志"), onChange: () => load(true) });
  const text = el("pre", { className: "td-log", tabindex: 0 });
  const status = caption();
  const state = createRequestState(null, { signal });
  let last = 0, timer, key, queued = false;
  panel.append(section("运行日志", [selection, status, text], button("刷新日志", () => load(false)), "下载、字幕与渲染分别读取最新日志的末尾 200,000 字节。"));
  function load(clear) {
    if (signal.aborted || d.tab !== "logs") return;
    clearTimeout(timer);
    timer = undefined;
    queued = false;
    last = Date.now();
    if (clear) text.textContent = "";
    const logs = c.assets("log");
    const combined = selection.value === "combined";
    const items = combined ? ["youtube_download", "subtitle", "render"].map(name => logs.find(a => a.storage_key.includes(`/${name}_`))).filter(Boolean)
      : logs.filter(a => a.id === selection.value);
    void state.run(async signal => {
      if (!items.length) return "暂无日志（任务开始后会生成日志资产）";
      const read = asset => () => tasksApi.assetText(c.id, asset.id, 200000, { signal });
      if (!combined) return read(items[0])();
      // A rotated download log should not hide the still-readable render and subtitle tails.
      const [first, ...rest] = items;
      const { core, optional } = await loadSlices(read(first), Object.fromEntries(rest.map(a => [a.id, read(a)])));
      return items.map((a, i) => {
        const result = i ? optional[a.id] : core;
        return `===== ${a.storage_key} =====\n${result.ok ? result.value : `读取失败：${result.error.message}`}`;
      }).join("\n\n");
    });
  }
  c.scheduleLog = () => {
    if (d.tab !== "logs" || signal.aborted || timer != null) return;
    if (state.state.loading) { queued = true; return; }
    timer = setTimeout(() => load(false), Math.max(0, 2000 - Date.now() + last));
  };
  state.subscribe(({ loading, error, data }) => {
    status.textContent = loading ? "读取中…" : error ? `日志读取失败：${error.message}` : "";
    if (!loading && !error && data != null && text.textContent !== data) {
      const top = text.scrollTop, left = text.scrollLeft;
      text.textContent = data;
      text.scrollTo(left, top);
    }
    if (!loading && queued) c.scheduleLog();
  });
  c.watch("assets tab", changes => {
    const items = c.assets("log");
    const next = JSON.stringify(items.map(a => [a.id, a.storage_key]));
    const previous = selection.value;
    const changed = key !== next;
    if (changed) {
      key = next;
      selection.replaceChildren(option("combined", "合并日志"), ...items.map(a => option(a.id, a.storage_key)));
      selection.value = items.some(a => a.id === previous) ? previous : "combined";
    }
    if (d.tab !== "logs") { clearTimeout(timer); timer = undefined; queued = false; state.cancel(); }
    else if (changed || changes.has("tab")) load(selection.value !== previous);
  });
  signal.addEventListener("abort", () => clearTimeout(timer), { once: true });
}
