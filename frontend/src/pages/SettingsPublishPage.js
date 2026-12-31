import { publishApi, request } from "../api.js";
import { Button, Field, InlineNotice, Input, PageHeader, Section, SectionHeader, el, pageStyles } from "../components/ui.js";
import { createRequestState, loadSlices } from "../lib/requestState.js";
import { createUnsavedChangesGuard } from "../lib/unsavedChanges.js";
import { beforeLeave } from "../router.js";
import { bilibiliSettings } from "./settings-publish/bilibiliSettings.js";
import { socialAccounts } from "./settings-publish/socialAccounts.js";

const authPath = "/bilibili/auth/settings";
const errorLabels = {
  settings: "哔哩哔哩投稿配置读取失败", auth: "哔哩哔哩登录配置读取失败", platforms: "发布平台读取失败",
  accounts: "SAU 账号服务暂不可用，哔哩哔哩发布设置仍可独立使用",
};

function bilibiliAuth({ signal, feedback, setDirty, showError }) {
  const state = createRequestState(null, { signal });
  let busy = false;
  let auth;
  const status = el("div", { className: "vr-actions" }, "正在读取登录配置…");
  const cookie = Input({ type: "password", autocomplete: "off", spellcheck: "false", onInput: update });
  const save = Button({ children: "保存 Cookies", tone: "primary", onClick: () => change(false) });
  const clear = Button({ children: "清除 Cookies", tone: "danger", onClick: () => change(true) });
  const test = Button({ children: "测试登录", onClick: testLogin });
  const result = el("div", { hidden: true });
  const content = [
    SectionHeader({ title: "Cookies 登录", description: "保存用于 B 站接口调用的完整 Cookie，加密存储，后端不会回显。" }),
    status, Field({ label: "Cookie（仅保存，不回显）", children: cookie, hint: "真实投稿需要 bili_jct（CSRF），请确认 Cookie 中包含该字段。" }),
    el("div", { className: "vr-actions" }, save, clear, test), result,
  ];
  function update() {
    setDirty("cookie", Boolean(cookie.value.trim()));
    cookie.disabled = !auth;
    save.disabled = busy || !auth || !cookie.value.trim();
    clear.disabled = busy || !auth?.cookie_set;
    test.disabled = busy || !(auth?.cookie_set || auth?.sessdata_set);
  }
  async function read() {
    const next = await state.run(async signal => {
      const data = await request(authPath, { signal });
      if (typeof data?.cookie_set !== "boolean") throw new Error("未返回有效的登录配置。");
      return data;
    });
    if (!next || signal.aborted) return;
    showError("auth", next.error);
    if (next.error) {
      if (!auth) status.textContent = "登录配置不可用";
      return;
    }
    auth = next.data;
    result.hidden = true;
    cookie.placeholder = auth.cookie_set ? "已设置（留空不修改）" : "SESSDATA=...; bili_jct=...; ...";
    status.replaceChildren(...[["Bilibili Cookies", auth.cookie_set], ["SESSDATA", auth.sessdata_set], ["bili_jct", auth.bili_jct_set]]
      .map(([label, present]) => el("span", { className: "vr-chip" }, `${label}：${present ? "已设置" : "未设置"}`)));
    update();
  }
  function refresh() { if (!busy) return read(); }
  async function change(remove) {
    if (!auth || busy || signal.aborted) return;
    if (remove && !await feedback.confirm({ title: "清除 Bilibili Cookies", message: "确定清除已保存的 Cookies 吗？清除后真实投稿不可用。未提交的新内容会保留。",
      confirmLabel: "清除", tone: "danger", signal })) return;
    if (busy || signal.aborted) return;
    const submitted = remove ? "" : cookie.value.trim();
    if (!remove && !submitted) return;
    busy = true;
    state.cancel();
    update();
    try {
      await request(authPath, { method: "PUT", json: { cookie: submitted }, signal });
      if (signal.aborted) return;
      if (!remove && cookie.value.trim() === submitted) cookie.value = "";
      result.hidden = true;
      feedback.toast({ kind: "success", title: remove ? "已清除 Bilibili Cookies" : "已保存 Bilibili Cookies" });
      await read();
    } catch (error) {
      if (!signal.aborted) feedback.toast({ kind: "error", title: "登录配置更新失败", message: error.message });
    } finally {
      busy = false;
      if (!signal.aborted) update();
    }
  }
  async function testLogin() {
    if (busy || signal.aborted) return;
    busy = true;
    update();
    result.hidden = true;
    try {
      const me = await request("/bilibili/auth/me", { signal });
      if (signal.aborted) return;
      result.replaceChildren(InlineNotice({ tone: "success", title: "已登录", children: el("code", {},
        `mid=${me.mid} uname=${me.uname}`, me.userid && ` userid=${me.userid}`) }));
      result.hidden = false;
    } catch (error) {
      if (!signal.aborted) feedback.toast({ kind: "error", title: "登录测试失败", message: error.message });
    } finally {
      busy = false;
      if (!signal.aborted) update();
    }
  }
  update();
  return { content, refresh, dispose() { cookie.value = ""; } };
}

export default function SettingsPublishPage({ root, signal, feedback, realtime }) {
  pageStyles(new URL("./SettingsPublishPage.css", import.meta.url), { signal });
  root.classList.add("publish-settings");
  const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm,
    message: "离开当前页面会丢失未保存的投稿设置、Cookie 草稿或所选账号文件。" });
  const dirty = new Set();
  const errors = new Map();
  const notices = el("div", { className: "vr-stack", hidden: true });
  const refresh = Button({ children: "刷新", onClick: resync });
  const platformState = createRequestState(null, { signal });
  const toggles = new Map();
  let platforms;
  let savingPlatform = false;
  let generation = 0;

  function setDirty(group, value) {
    if (value) dirty.add(group);
    else dirty.delete(group);
    guard.setEnabled(dirty.size > 0);
  }
  function showError(group, error) {
    if (error) errors.set(group, error.message);
    else errors.delete(group);
    notices.hidden = !errors.size;
    notices.replaceChildren(...[...errors].map(([key, message]) => InlineNotice({ tone: "warning", title: errorLabels[key], children: message })));
  }
  function platformToggle(id, name) {
    const label = el("span", {}, "启用投稿");
    const input = el("input", { type: "checkbox", disabled: true, "aria-label": `${name}启用投稿`, onChange: () => toggle(id, input.checked) });
    toggles.set(id, { label, input });
    return el("label", { className: "vr-actions" }, input, label);
  }
  function updateToggles() {
    for (const [id, { label, input }] of toggles) {
      input.disabled = savingPlatform || !platforms;
      input.checked = Boolean(platforms?.[id]);
      label.textContent = input.checked ? "已启用投稿" : "启用投稿";
    }
  }
  async function readPlatforms() {
    if (savingPlatform) return;
    const result = await platformState.run(async signal => {
      const data = await publishApi.platformSettings({ signal });
      if (!data?.platforms || typeof data.platforms !== "object") throw new Error("未返回有效的发布平台列表。");
      return data;
    });
    if (!result || signal.aborted) return;
    showError("platforms", result.error);
    if (!result.error) platforms = result.data.platforms;
    updateToggles();
  }
  async function toggle(id, enabled) {
    if (!platforms || savingPlatform || signal.aborted) return;
    savingPlatform = true;
    platformState.cancel();
    for (const { input } of toggles.values()) input.disabled = true;
    try {
      const data = await request(`/settings/publish/platforms/${id}`, { method: "PUT", json: { enabled }, signal });
      if (signal.aborted) return;
      platforms = data.platforms;
      showError("platforms", null);
      feedback.toast({ kind: "success", title: "发布平台设置已更新" });
    } catch (error) {
      if (!signal.aborted) feedback.toast({ kind: "error", title: "平台设置更新失败", message: error.message });
    } finally {
      savingPlatform = false;
      if (!signal.aborted) updateToggles();
    }
  }

  const context = { signal, feedback, setDirty, showError };
  const settings = bilibiliSettings(context);
  const auth = bilibiliAuth(context);
  const social = socialAccounts({ ...context, platformToggle, resync });
  root.append(PageHeader({ title: "投稿与发布", description: "按平台配置投稿启用状态、登录凭据和默认投稿策略。", actions: refresh }),
    notices, ...social.sections,
    Section({ className: "vr-stack", "data-platform": "bilibili", children: [
      SectionHeader({ title: "哔哩哔哩", description: "使用 Bilibili Web/API 投稿。", actions: platformToggle("bilibili", "哔哩哔哩") }),
      settings.subtitle, auth.content,
    ] }), settings.upload, settings.meta);

  async function resync() {
    const current = ++generation;
    refresh.disabled = true;
    refresh.textContent = "刷新中…";
    // Each slice renders immediately, even when the account service is slow.
    const { errors } = await loadSlices(settings.refresh, { auth: auth.refresh, platforms: readPlatforms, accounts: social.refresh });
    if (signal.aborted || current !== generation) return;
    if (errors.core) showError("settings", errors.core);
    for (const [key, error] of Object.entries(errors.optional)) showError(key, error);
    refresh.disabled = false;
    refresh.textContent = "刷新";
  }
  void resync();
  realtime.subscribe(["publishing"], social.onEvent, resync, { signal });
  return auth.dispose;
}
