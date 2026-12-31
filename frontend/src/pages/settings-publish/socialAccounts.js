import { desktopApi, publishApi, request } from "../../api.js";
import { Button, Field, InlineNotice, Input, Section, SectionHeader, TechnicalDetails, el } from "../../components/ui.js";
import { activeAccountsForPlatform, loginSessionLabel, storageStateGuidance } from "../../lib/publish.js";
import { createRequestState } from "../../lib/requestState.js";

const social = "/settings/publish/social";
const platforms = new Map([["douyin", "抖音"], ["xiaohongshu", "小红书"], ["kuaishou", "快手"]]);
const inProgress = session => ["starting", "running", "canceling"].includes(session?.state);
const caption = (...children) => el("p", { className: "vr-caption" }, children);

function desktopUrl(session, grant) {
  const url = new URL(session.browser_url, location.origin);
  const path = url.searchParams.get("path");
  const socket = new URL(path, location.origin);
  if (![url, socket].every(item => item.origin === location.origin && item.pathname.startsWith("/social-login/"))
      || grant.desktop_type !== "login" || grant.resource_id !== session.id || !grant.token) {
    throw new Error("登录桌面地址或授权与当前会话不匹配。请重新登录。");
  }
  for (const item of [url, socket]) {
    item.searchParams.set("grant", grant.token);
    item.searchParams.set("resource", grant.resource_id);
  }
  url.searchParams.set("path", socket.pathname + socket.search);
  return url.href;
}

function applyAccountEvent(accounts, { name, data }) {
  if (name === "publish_account.deleted") return accounts.filter(account => account.id !== data.id);
  const index = accounts.findIndex(account => account.id === data.id);
  if (index < 0) return [...accounts, data];
  const next = accounts.slice();
  next[index] = { ...accounts[index], ...data };
  return next;
}

export function socialAccounts({ signal, feedback, platformToggle, showError, setDirty, resync }) {
  const state = createRequestState(null, { signal });
  let accounts = [];
  let loaded = false;
  let failed = false;
  let queued = [];
  const succeeded = new Set();
  const cards = new Map();

  async function refresh() {
    queued = [];
    const result = await state.run(async signal => {
      const items = await publishApi.accounts({ signal });
      if (!Array.isArray(items)) throw new Error("未返回有效的账号列表。");
      return items;
    });
    if (!result || signal.aborted) return;
    showError("accounts", result.error);
    failed = Boolean(result.error);
    if (!failed) {
      // Replay events received after this GET began, including deletes.
      accounts = queued.reduce(applyAccountEvent, result.data);
      loaded = true;
    }
    queued = [];
    for (const card of cards.values()) card.showAccounts();
  }

  function onEvent(event) {
    const data = event.data;
    const id = data?.id ?? event.entity_id;
    if (!id) return;
    if (event.name === "login_session.updated") {
      cards.get(data?.platform)?.setSession({ ...data, id });
    } else if (["publish_account.updated", "publish_account.deleted"].includes(event.name)) {
      const platform = data?.platform ?? accounts.find(item => item.id === id)?.platform;
      if (!platforms.has(platform) && event.name !== "publish_account.deleted") return;
      const change = { name: event.name, data: { ...data, id, platform } };
      if (state.state.loading) queued.push(change);
      accounts = applyAccountEvent(accounts, change);
      if (cards.has(platform)) cards.get(platform).showAccounts();
      else for (const card of cards.values()) card.showAccounts();
    }
  }

  function makeCard(platform, label) {
    let session;
    let busy = false;
    const accountName = Input({ value: "creator", placeholder: "账号名，例如 creator", autocomplete: "off", onInput: update });
    const file = Input({ type: "file", accept: "application/json,.json", onChange: update });
    signal.addEventListener("abort", () => { file.value = ""; }, { once: true });
    const login = Button({ tone: "primary", children: "网页登录", onClick: () => openDesktop(false) });
    const upload = Button({ children: "导入并校验", onClick: importAccount });
    const command = el("code");
    const filePath = el("code");
    const loggedIn = el("div", { hidden: true });
    const list = el("div", { className: "vr-stack" });
    const card = Section({ className: "vr-stack", "data-platform": platform, children: [
      SectionHeader({ title: label, description: "由独立 social-publisher 容器投稿。抖音可在任务详情打开自动化窗口，其他平台使用无头 Chromium。",
        actions: [el("span", { className: "vr-chip" }, "SAU"), platformToggle(platform, label)] }),
      caption("推荐网页登录。扫码后如需短信、安全校验或授权确认，可在临时浏览器窗口中继续操作。"),
      TechnicalDetails({ summary: "使用本地 SAU 文件导入", children: el("div", { className: "vr-stack" },
        caption("在本地 social-auto-upload 目录执行："), command, caption("登录成功后上传："), filePath,
        caption("仅接受 SAU 生成的 Playwright/Patchright storage_state JSON。普通 Cookie 字符串可能缺少 localStorage/origins，不能替代该文件。"),
        caption("文件使用 VideoRoll Fernet 密钥加密保存，网页不回显内容，也不写入共享媒体存储。")) }),
      el("div", { className: "publish-import" }, Field({ label: `${label}账号名`, children: accountName }), login,
        Field({ label: "storage_state JSON", children: file }), upload), loggedIn, list,
    ] });

    function update() {
      const guidance = storageStateGuidance(platform, accountName.value);
      command.textContent = guidance.command;
      filePath.textContent = guidance.path;
      upload.disabled = busy || !file.files.length || !accountName.value.trim();
      login.disabled = busy || inProgress(session) || !accountName.value.trim();
      setDirty(platform, file.files.length > 0);
      for (const button of card.querySelectorAll(".publish-account button, .publish-session button")) button.disabled = busy;
    }
    function showAccounts() {
      const items = activeAccountsForPlatform(accounts, platform);
      list.replaceChildren(...items.map(account => el("div", { className: "publish-account vr-between" },
        el("div", {}, el("strong", {}, account.name),
          caption([`状态：${account.check_state}`, account.last_checked_at && new Date(account.last_checked_at).toLocaleString(),
            account.last_check_message].filter(Boolean).join(" · "))),
        el("div", { className: "vr-actions" },
          Button({ size: "xs", children: "重新校验", disabled: busy, onClick: () => changeAccount(account, false) }),
          Button({ size: "xs", tone: "danger", children: "删除", disabled: busy, onClick: () => changeAccount(account, true) })))));
      if (!items.length) list.append(caption(failed ? "账号列表暂无法读取，请恢复 SAU 服务后刷新。" : loaded ? "尚未导入账号。" : "正在读取账号…"));
    }
    function setSession(next) {
      if (!next?.id || next.platform !== platform) return;
      if (session?.id === next.id) {
        // A delayed POST response must not regress a WebSocket terminal state.
        if (!inProgress(session) || (session.state === "canceling" && inProgress(next) && next.state !== "canceling")
            || (session.state === "running" && next.state === "starting")) {
          session = { ...next, ...session };
          return;
        }
        session = { ...session, ...next };
      } else {
        if (session && Date.parse(next.created_at) < Date.parse(session.created_at)) return;
        session = next;
      }
      loggedIn.hidden = false;
      loggedIn.replaceChildren(InlineNotice({ className: "publish-session", tone: session.state === "failed" ? "danger" : "info",
        title: loginSessionLabel(session), children: el("div", { className: "vr-actions" },
          session.state === "running" && Button({ size: "xs", children: "打开登录窗口", onClick: () => openDesktop(true) }),
          ["starting", "running"].includes(session.state) && Button({ size: "xs", tone: "danger", children: "取消登录", onClick: cancelLogin })) }));
      update();
      if (session.state === "succeeded" && !succeeded.has(session.id)) {
        succeeded.add(session.id);
        void resync();
      }
    }
    async function run(action) {
      if (busy || signal.aborted) return;
      busy = true;
      update();
      try { await action(); }
      catch (error) {
        if (!signal.aborted) feedback.toast({ kind: "error", title: `${label}账号操作失败`, message: error.message });
      } finally {
        busy = false;
        if (!signal.aborted) update();
      }
    }
    function importAccount() {
      const selected = file.files[0];
      if (!selected || !accountName.value.trim()) return;
      const body = new FormData();
      body.append("account_name", accountName.value.trim());
      body.append("file", selected, selected.name);
      return run(async () => {
        await request(`${social}/accounts/${platform}`, { method: "POST", body, signal });
        if (signal.aborted) return;
        if (file.files[0] === selected) file.value = "";
        feedback.toast({ kind: "success", title: `${label}账号已导入，请查看校验状态` });
        await refresh();
      });
    }
    function changeAccount(account, remove) {
      return run(async () => {
        if (remove && !await feedback.confirm({ title: `删除 ${label} 账号`, message: `确定删除账号 ${account.name} 的加密登录状态吗？`,
          confirmLabel: "删除", tone: "danger", signal })) return;
        if (signal.aborted) return;
        const path = `${social}/accounts/${encodeURIComponent(account.id)}`;
        await request(remove ? path : `${path}/check`, { method: remove ? "DELETE" : "POST", signal });
        if (signal.aborted) return;
        feedback.toast({ kind: "success", title: remove ? "已删除账号" : "已提交账号校验" });
        await refresh();
      });
    }
    function cancelLogin() {
      const id = session.id;
      return run(async () => {
        const next = await request(`${social}/login-sessions/${encodeURIComponent(id)}`, { method: "DELETE", signal });
        if (!signal.aborted && session.id === id) setSession(next);
      });
    }
    function openDesktop(reopen) {
      return run(async () => {
        // Open synchronously in the user gesture; do not start a session if blocked.
        const popup = window.open("about:blank", `social-login-${platform}`, "popup,width=1280,height=860,resizable=yes,scrollbars=yes");
        if (!popup) throw new Error("浏览器阻止了登录窗口，请允许弹出窗口后重试。");
        const close = () => popup.close();
        signal.addEventListener("abort", close, { once: true });
        let opened = false;
        try {
          const next = reopen ? session : await request(`${social}/login-sessions/${platform}`, { json: { account_name: accountName.value.trim() }, signal });
          if (signal.aborted) return;
          if (!reopen) setSession(next);
          if (session?.id !== next.id || !["starting", "running"].includes(session.state)) return;
          const grant = await desktopApi.createGrant({ desktop_type: "login", resource_id: next.id }, { signal });
          if (signal.aborted || session.id !== next.id || !["starting", "running"].includes(session.state)) return;
          popup.location.replace(desktopUrl(next, grant));
          opened = true;
        } finally {
          signal.removeEventListener("abort", close);
          if (!opened) close();
        }
      });
    }
    update();
    showAccounts();
    return { card, showAccounts, setSession };
  }
  for (const [id, label] of platforms) cards.set(id, makeCard(id, label));
  return { sections: [...cards.values()].map(item => item.card), refresh, onEvent };
}
