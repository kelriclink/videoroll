import { request } from "../api.js";
import { Button, Field, InlineNotice, Input, Link, PageHeader, Section, SectionHeader, Textarea, el, pageStyles } from "../components/ui.js";
import { createRequestState } from "../lib/requestState.js";
import { RUST_V2_FULL_UI_PREVIEW as preview } from "../lib/urls.js";
import { createUnsavedChangesGuard } from "../lib/unsavedChanges.js";
import { beforeLeave } from "../router.js";

const endpoint = "/settings/youtube";
const groups = {
  parallel: ["parallel_download_enabled", "parallel_download_connections"],
  compatibility: ["compatibility_mode_enabled"],
  scan: ["home_scan_enabled", "home_scan_interval_minutes", "home_scan_limit", "home_scan_long_videos_only", "home_scan_min_duration_seconds"],
  proxy: ["proxy"], cookies: ["cookies_enabled"],
};
const caption = (...children) => el("p", { className: "vr-caption" }, children);
const actions = (...children) => el("div", { className: "vr-actions" }, children);
const panel = (...children) => el("div", { className: "yt-panel" }, children);

function values(data) {
  return {
    parallel_download_enabled: data.parallel_download_enabled ?? true,
    parallel_download_connections: data.parallel_download_connections ?? 8,
    compatibility_mode_enabled: Boolean(data.compatibility_mode_enabled),
    home_scan_enabled: Boolean(data.home_scan_enabled),
    home_scan_interval_minutes: Math.max(1, Number(data.home_scan_interval_minutes ?? 60) || 60),
    home_scan_limit: Math.max(1, Number(data.home_scan_limit ?? 10) || 10),
    home_scan_long_videos_only: Boolean(data.home_scan_long_videos_only),
    home_scan_min_duration_seconds: Math.max(0, Number(data.home_scan_min_duration_seconds ?? 180) || 0),
    proxy: String(data.proxy ?? ""), cookies_enabled: Boolean(data.cookies_enabled),
  };
}

function currentSettings(data) {
  const saved = data.cookies_set;
  return el("div", { className: "yt-grid" },
    panel(caption("proxy"), el("code", {}, data.proxy || "—")),
    panel(caption("YouTube 兼容模式"), data.compatibility_mode_enabled ? "已启用" : "未启用"),
    panel(caption("Cookies"), saved ? `已设置 · ${data.cookies_enabled ? "已启用" : "未启用"}` : "未设置",
      saved && caption(`条目：${data.cookies_count ?? "—"} · 域名：${data.cookies_domains_count ?? "—"}`),
      saved && caption(`登录态：${data.cookies_has_auth ? "看起来有" : "看起来没有"} · 反爬豁免：${data.cookies_has_bot_check_bypass ? "有" : "没有"}`),
      saved && data.cookies_updated_at && caption(`更新时间：${data.cookies_updated_at}`),
      saved && data.cookies_enabled && data.cookies_has_auth === false && InlineNotice({ tone: "warning",
        children: "当前 Cookies 可能缺少 SID/SAPISID 等登录态，遇到登录验证时通常无效。" })),
    panel(caption("Cookies 文件（YOUTUBE_COOKIE_FILE）"), data.cookie_file_configured
      ? `已配置 · ${data.cookie_file_exists ? "文件存在" : "文件不存在"}` : "未配置",
      !data.cookie_file_configured && saved && caption("下载和提取元信息时会将已保存的 Cookies 写入临时文件供 yt-dlp 使用。")));
}

function scanSummary(data, latest) {
  const get = key => data[latest ? `home_scan_last_${key}` : key];
  const count = key => get(key) ?? "—";
  const urls = get("sample_urls");
  const logs = get("log_lines");
  return panel(
    el("strong", {}, latest ? "最近扫描 · 服务器配置" : "本次扫描"),
    latest && el("div", {}, `状态：${data.home_scan_running ? "运行中" : data.home_scan_enabled ? "已启用" : "未启用"} · 长视频过滤：${data.home_scan_long_videos_only ? "开启" : "关闭"}`),
    latest && caption(`最近开始：${count("started_at")} · 最近完成：${count("finished_at")}`),
    el("div", {}, `发现：${count("discovered_count")} · `,
      latest ? `启动：${count("started_count")}` : `新建任务：${data.created_task_ids?.length ?? 0} · 启动流水线：${data.started_pipeline_job_ids?.length ?? 0}`,
      ` · 跳过重复：${count("skipped_duplicates")} · 失败：${count("failed_count")}`),
    caption(`候选统计：原始 ${count("candidate_count")} / 显式 Shorts ${count("explicit_shorts_count")} / 已知时长 ${count("known_duration_count")} / 未知时长 ${count("unknown_duration_count")}`),
    caption(`过滤结果：低于阈值 ${count("below_min_duration_count")} / 保留未知时长 ${count("kept_unknown_duration_count")} / 最终可用 ${count("eligible_count")} / 最短时长 ${(latest ? data.home_scan_min_duration_seconds : data.min_duration_seconds) ?? "—"} 秒`),
    get("error") && el("p", { className: "vr-error" }, get("error")),
    urls?.length > 0 && el("div", {}, caption("扫描样本"), urls.map(url => el("div", {}, url))),
    logs?.length > 0 && el("div", {}, caption(latest ? "最近一次扫描日志" : "本次扫描日志"), el("pre", {}, logs.join("\n"))));
}

export default function SettingsYouTubePage({ root, signal, feedback }) {
  pageStyles(new URL("./SettingsYouTubePage.css", import.meta.url), { signal });
  root.classList.add("youtube-settings");
  const state = createRequestState(null, { signal });
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm,
    message: "离开当前页面会丢失尚未保存的 YouTube 配置草稿。" });
  const busy = new Set();
  const writing = new Set();
  const inputs = {};
  const badges = {};
  const buttons = {};
  let snapshot;
  let dirty = false;
  let reloading = false;

  function check(name, label) {
    const input = inputs[name] = el("input", { type: "checkbox", name, onChange: update });
    return el("label", { className: "vr-actions" }, input, label);
  }
  function number(name, label, min, max, hint) {
    const input = inputs[name] = Input({ type: "number", name, min, max, step: 1, required: true, onInput: update });
    return Field({ label, children: input, hint });
  }
  function heading(group, title) {
    badges[group] = el("span", { className: "vr-chip", hidden: true }, "未保存");
    return SectionHeader({ title, actions: badges[group] });
  }
  function saveButton(group, label) {
    return buttons[group] = Button({ children: label, tone: group === "cookies" ? "secondary" : "primary",
      onClick: () => save(group, payload(group)) });
  }
  const overview = el("div", { role: "status" }, "加载中…");
  const issue = el("div", { hidden: true });
  const refresh = Button({ children: "刷新", onClick: reload });
  const scanHistory = el("div");
  const result = el("div", { hidden: true, role: "status" });
  const scanNow = Button({ children: "立即扫描一次", onClick: runScan });
  const proxy = inputs.proxy = Input({ name: "proxy", placeholder: "http://host:port 或 socks5://host:port", autocomplete: "off", onInput: update });
  const testUrl = Input({ value: "https://www.youtube.com/robots.txt" });
  const test = Button({ children: "测试链接", onClick: testProxy });
  const testResult = el("div", { hidden: true });
  const cookies = Textarea({ rows: 7, autocomplete: "off", spellcheck: "false", placeholder: "# Netscape HTTP Cookie File\n.youtube.com\tTRUE\t/\tFALSE\t0\tVISITOR_INFO1_LIVE\t…", onInput: update });
  const saveCookies = Button({ children: "保存 Cookies", tone: "primary", onClick: () => save("cookies", { cookies_txt: cookies.value, ...payload("cookies") }) });
  const clearCookies = Button({ children: "清空 Cookies", tone: "danger", onClick: async () => {
    if (await feedback.confirm({ title: "清空 YouTube Cookies", message: "确定清空已保存的 YouTube Cookies 吗？未提交的新内容会保留。",
      confirmLabel: "清空", tone: "danger", signal })) void save("cookies", { cookies_txt: "" });
  } });

  const editor = el("fieldset", { className: "vr-stack", disabled: true, hidden: true },
    Section({ className: "vr-stack", children: [
      heading("parallel", "YouTube 大文件多连接下载"),
      caption(preview ? "Rust 使用 yt-dlp 下载 HLS/DASH 分片。只有已验证修复的 yt-dlp 才会将普通 HTTP/HTTPS 资源交给 aria2c；尚未迁移大文件阈值策略。"
        : "≥ 128 MiB 的普通 HTTP/HTTPS 视频使用 aria2c Range 多连接下载，直播、HLS/DASH 和小文件使用 yt-dlp。失败时回退 yt-dlp，保留未完成分片供续传。"),
      check("parallel_download_enabled", "启用多连接下载"),
      number("parallel_download_connections", "每个大文件的并发连接数（1–16）", 1, 16, "推荐 8；过高并发可能遭 CDN 限流。"),
      actions(saveButton("parallel", "保存下载并发设置")),
    ] }),
    Section({ className: "vr-stack", children: [
      heading("compatibility", "YouTube 兼容模式"),
      caption("普通视频下载、元信息和字幕探测改用 player_client=default,web_embedded，适用于登录后出现 The page needs to be reloaded 的情况。官方修复后可以关闭。"),
      caption("兼容模式可能改变格式或画质列表。为避免长时间直播出现 403，不应用于直播录制。"),
      check("compatibility_mode_enabled", "使用兼容性 YouTube 客户端"), actions(saveButton("compatibility", "保存兼容模式")),
    ] }),
    !preview && Section({ className: "vr-stack", children: [
      heading("scan", "首页推荐定时扫描"),
      caption("使用已保存的 YouTube 登录 Cookies 扫描首页推荐。发现新链接后直接按", Link({ to: "/settings/auto", children: "自动模式设置" }), "创建任务并继续生成字幕和投稿。立即扫描使用服务器配置，不会提交当前草稿。"),
      check("home_scan_enabled", "启用定时扫描"),
      el("div", { className: "yt-grid" }, number("home_scan_interval_minutes", "扫描间隔（分钟）", 1, 1440, "1–1440 分钟"),
        number("home_scan_limit", "每次抓取数量", 1, 100, "1–100 条")),
      check("home_scan_long_videos_only", "仅抓长视频"),
      number("home_scan_min_duration_seconds", "最短时长（秒）", 0, 86400, "0–86400 秒。仅抓长视频时会增抓候选并排除 Shorts；0 表示不再按时长筛选，仅对时长已知的候选应用阈值。"),
      scanHistory, actions(saveButton("scan", "保存扫描设置"), scanNow), result,
    ] }),
    Section({ className: "vr-stack", children: [
      heading("proxy", "代理设置"), caption("支持 http://127.0.0.1:7890 和 socks5://127.0.0.1:1080，留空不使用代理。SOCKS5 需要后端支持。"),
      Field({ label: "代理地址", children: proxy }), Field({ label: "测试链接", children: testUrl }),
      actions(saveButton("proxy", "保存代理设置"), test), testResult,
    ] }),
    Section({ className: "vr-stack", children: [
      heading("cookies", "Cookies 设置"),
      caption("粘贴浏览器导出的 Netscape 格式 cookies.txt，供 yt-dlp 下载和提取元信息使用。建议从新会话导出、及时保存并关闭该会话，避免凭据轮换。请确保浏览器与后端代理/IP 一致。"),
      check("cookies_enabled", "启用 cookies"),
      Field({ label: "cookies.txt 内容（留空不修改；清空请点“清空”）", children: cookies }),
      actions(saveCookies, saveButton("cookies", "保存开关"), clearCookies),
    ] }));
  root.append(PageHeader({ title: "YouTube", description: "配置 YouTube 下载和元信息提取。" }));
  if (preview) root.append(InlineNotice({ tone: "warning", children: "Rust 2.0 预览：代理、Cookies、下载并发和兼容模式已接入；首页推荐扫描、封面下载及部分历史参数尚未迁移。" }));
  root.append(Section({ className: "vr-stack", children: [SectionHeader({ title: "当前配置", actions: refresh }), issue, overview] }), editor);

  function value(input) {
    if (input.type === "checkbox") return input.checked;
    return input.type === "number" ? input.valueAsNumber : input.value;
  }
  function payload(group) {
    return Object.fromEntries(groups[group].map(key => [key, value(inputs[key])]));
  }
  function update() {
    refresh.disabled = reloading || busy.size > 0 || state.state.loading;
    editor.disabled = reloading || !snapshot;
    if (!snapshot) return;
    dirty = Boolean(cookies.value.trim());
    const server = values(snapshot);
    for (const [group, button] of Object.entries(buttons)) {
      const changed = groups[group].some(key => value(inputs[key]) !== server[key]);
      const valid = groups[group].every(key => inputs[key].validity.valid);
      dirty ||= changed;
      badges[group].hidden = !changed && !(group === "cookies" && cookies.value.trim());
      button.disabled = busy.has(group) || !changed || !valid;
    }
    // Keep an invalid count editable even when the user just turned parallelism off.
    const connections = inputs.parallel_download_connections;
    connections.disabled = !inputs.parallel_download_enabled.checked && connections.validity.valid;
    clearCookies.disabled = busy.has("cookies") || !snapshot.cookies_set;
    saveCookies.disabled = busy.has("cookies") || !cookies.value.trim();
    scanNow.disabled = busy.has("run") || Boolean(snapshot.home_scan_running);
    scanNow.textContent = busy.has("run") ? "扫描中…" : "立即扫描一次";
    test.disabled = busy.has("test");
    guard.setEnabled(dirty);
  }

  async function read(reset = false) {
    const next = await state.run(async signal => {
      const data = await request(endpoint, { signal });
      if (!data || typeof data !== "object" || Array.isArray(data)) throw new Error("未返回有效的 YouTube 配置");
      return data;
    });
    if (!next || signal.aborted) return;
    issue.hidden = !next.error;
    if (next.error) {
      issue.replaceChildren(InlineNotice({ tone: "warning", children: `YouTube 配置读取失败：${next.error.message}。${snapshot ? "保留上次数据和本地草稿。" : "请重试。"}` }));
      if (!snapshot) overview.textContent = "暂无可用配置。";
      return;
    }
    const previous = snapshot && values(snapshot);
    snapshot = next.data;
    const server = values(snapshot);
    for (const [key, input] of Object.entries(inputs)) {
      if (!reset && previous && (writing.has(key) || value(input) !== previous[key])) continue;
      if (input.type === "checkbox") input.checked = server[key];
      else if (input.value !== String(server[key])) input.value = server[key];
    }
    if (reset) cookies.value = "";
    overview.replaceChildren(currentSettings(snapshot));
    if (!preview) scanHistory.replaceChildren(scanSummary(snapshot, true));
    editor.hidden = false;
  }
  async function reload() {
    if (dirty && !await feedback.confirm({ title: "刷新并放弃未保存修改", message: "重新载入 YouTube 配置会覆盖本页所有未保存的草稿。",
      confirmLabel: "刷新并放弃", cancelLabel: "继续编辑", tone: "warning", signal })) return;
    if (signal.aborted || reloading || busy.size) return;
    reloading = true;
    update();
    try { await read(true); }
    finally { reloading = false; if (!signal.aborted) update(); }
  }
  async function run(key, action) {
    if (busy.has(key) || reloading || signal.aborted) return;
    busy.add(key);
    update();
    try { await action(); }
    catch (error) {
      if (!signal.aborted) feedback.toast({ kind: "error", title: "YouTube 操作失败", message: error.message });
    } finally {
      busy.delete(key);
      if (!signal.aborted) update();
    }
  }
  function save(group, json) {
    return run(group, async () => {
      // Another group's successful PUT may trigger a GET while this one is pending.
      const keys = Object.keys(json);
      for (const key of keys) writing.add(key);
      try { await request(endpoint, { method: "PUT", json, signal }); }
      finally { for (const key of keys) writing.delete(key); }
      if (signal.aborted) return;
      // Acknowledge only the submitted fields. Never retain cookies_txt in the snapshot.
      for (const key of groups[group]) if (Object.hasOwn(json, key)) snapshot[key] = json[key];
      if (json.cookies_txt && cookies.value === json.cookies_txt) cookies.value = "";
      if (Object.hasOwn(json, "cookies_txt")) snapshot.cookies_set = Boolean(json.cookies_txt);
      feedback.toast({ kind: "success", title: json.cookies_txt === "" ? "已清空 YouTube Cookies" : "YouTube 设置已保存" });
      update();
      await read();
    });
  }
  function runScan() {
    return run("run", async () => {
      result.hidden = true;
      const data = await request(`${endpoint}/home_scan/run`, { method: "POST", signal });
      if (signal.aborted) return;
      result.replaceChildren(scanSummary(data, false));
      result.hidden = false;
      await read();
    });
  }
  function testProxy() {
    return run("test", async () => {
      testResult.hidden = true;
      const data = await request(`${endpoint}/test`, { json: { proxy: proxy.value, url: testUrl.value }, signal });
      if (signal.aborted) return;
      testResult.replaceChildren(InlineNotice({ tone: data.ok ? "success" : "danger", title: data.ok ? "OK" : "FAILED", children: [
        `status=${data.status_code ?? "—"} · elapsed=${data.elapsed_ms}ms`, caption(`url: ${data.url}`),
        caption(`proxy: ${data.used_proxy ?? "(none)"}`), data.error && el("p", {}, data.error),
      ] }));
      testResult.hidden = false;
    });
  }
  void reload();
  return () => { cookies.value = ""; };
}
