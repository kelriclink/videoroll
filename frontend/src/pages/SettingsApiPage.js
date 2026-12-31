import { orchestratorUrl, request } from "../api.js";
import { Button, Field, Input, PageHeader, Section, SectionHeader, el, pageStyles } from "../components/ui.js";
import { createRequestState } from "../lib/requestState.js";
import { configItem, mountSaveBar } from "./settings-system/form.js";

const path = "/settings/api";
const caption = (...children) => el("p", { className: "vr-caption" }, children);

function example(url) {
  return [
    `curl -X POST "${url.replace(/["$`\\]/g, "\\$&")}" \\`,
    '  -H "Authorization: Bearer YOUR_TOKEN" \\',
    '  -H "Idempotency-Key: YOUR_STABLE_REQUEST_ID" \\',
    '  -H "Content-Type: application/json" \\',
    `  --data '{"url":"https://www.youtube.com/watch?v=dQw4w9WgXcQ","license":"authorized","auto_publish":true}'`,
  ].join("\n");
}

export default function SettingsApiPage({ root, signal, feedback }) {
  pageStyles(new URL("./SettingsApiPage.css", import.meta.url), { signal });
  root.classList.add("settings-api");
  const state = createRequestState(null, { signal });
  let busy = false;
  let revision = 0;
  const error = el("p", { className: "vr-error", role: "alert" });
  const current = el("div", { className: "api-config" }, "加载中…");
  const refresh = Button({ children: "刷新", onClick: reload });
  const endpoint = el("code", { className: "api-sample" });
  const curl = el("pre");
  const token = Input({ name: "token", type: "password", autocomplete: "new-password", disabled: true, spellcheck: "false",
    onInput: () => {
      revision++;
      token.setCustomValidity("");
      update();
    } });
  const clear = Button({ tone: "danger", disabled: true, onClick: revoke, children: "清空已保存 Token" });
  root.append(
    PageHeader({ title: "远程 API", description: "配置远程管理 Token。外部请求使用 Bearer 鉴权、JSON 请求体和幂等键，按自动模式创建任务并开始处理。" }),
    error,
    Section({ className: "vr-stack", children: [
      SectionHeader({ title: "当前配置", actions: refresh }), current,
      caption("当前远程入口仅支持 YouTube 视频链接，行为等同于网页里的“YouTube 自动模式”。每个逻辑请求必须携带稳定且唯一的幂等键；网络重试时复用同一个键。"),
    ] }),
    Section({ className: "vr-stack", children: [
      SectionHeader({ title: "更新 Token", description: "输入新 Token 后通过页面底部保存栏提交；保存后不会回显明文。" }),
      Field({ label: "Token（8–512 个字符）", children: token, hint: "请自行保管 Token；需要更换时直接输入新 Token 覆盖即可。" }),
    ] }),
    Section({ className: "vr-stack", children: [
      SectionHeader({ title: "调用示例" }),
      caption("仅支持 POST JSON 请求。必填请求头：", el("code", {}, "Authorization: Bearer"), " 和 ", el("code", {}, "Idempotency-Key"),
        "。请求体必填 ", el("code", {}, "url"), "；可选 ", el("code", {}, "license、proof_url、auto_publish"), "。"),
      el("div", { className: "api-sample" }, caption("curl"), curl),
    ] }),
    Section({ className: "vr-stack", children: [
      SectionHeader({ title: "Chrome / Edge 右键扩展" }),
      el("p", {}, "仓库中的 ", el("code", {}, "extensions/videoroll-youtube-submit"),
        " 可以在 YouTube 视频页或缩略图上右键，将视频直接提交到自动模式。扩展设置中的 API 地址填写下面的完整地址，Token 使用本页保存的同一个 Token。"),
      endpoint,
      caption("执行 ", el("code", {}, "./scripts/build_browser_extension.sh"), " 可生成 ", el("code", {}, "dist/videoroll-youtube-submit.zip"),
        "；解压后在浏览器扩展管理页选择“加载已解压的扩展程序”。"),
    ] }));
  const saveBar = mountSaveBar({ root, signal, feedback, message: "离开当前页面会丢失尚未保存的新远程 API Token。",
    dirtyLabel: "有尚未保存的新远程 API Token", extraActions: clear, onSave: save, onDiscard: discard });

  function update() {
    const { data, loading } = state.state;
    refresh.disabled = busy || loading;
    clear.disabled = busy || loading || Boolean(state.state.error) || !data?.token_set;
    token.disabled = !data;
    if (data) saveBar(Boolean(token.value.trim()), busy);
  }

  function showEndpoint(remotePath = "/remote/auto/youtube") {
    const url = new URL(orchestratorUrl(remotePath), location.href).href;
    endpoint.textContent = url;
    curl.textContent = example(url);
  }

  async function reload() {
    error.textContent = "";
    if (!state.state.data) current.textContent = "加载中…";
    const pending = state.run(async signal => {
      const data = await request(path, { signal });
      if (typeof data?.token_set !== "boolean" ||
          (data.token_updated_at != null && typeof data.token_updated_at !== "string") ||
          (data.endpoint_path != null && typeof data.endpoint_path !== "string")) {
        throw new Error("远程 API 配置格式无效");
      }
      const { token_set, token_updated_at, endpoint_path } = data;
      return { token_set, token_updated_at, endpoint_path };
    });
    update();
    const result = await pending;
    if (!result || signal.aborted) return;
    const { data } = result;
    if (result.error) {
      error.textContent = `读取远程 API 配置失败：${result.error.message}${data ? "。显示上次成功读取的数据。" : ""}`;
      if (!data) current.textContent = "暂无可用配置，请刷新重试。";
    } else {
      current.replaceChildren(configItem("远程调用 Token", data.token_set ? "已设置" : "未设置"),
        configItem("最后更新时间", el("code", {}, data.token_updated_at || "—")));
      token.placeholder = data.token_set ? "已设置（输入新 Token 会覆盖旧值）" : "输入新的远程调用 Token";
      showEndpoint(data.endpoint_path || undefined);
    }
    update();
  }

  function discard() {
    token.value = "";
    token.setCustomValidity("");
    error.textContent = "";
    update();
  }

  function save() {
    const value = token.value.trim();
    if (!value) return;
    const length = Array.from(value).length;
    if (length < 8 || length > 512) {
      token.setCustomValidity("Token 必须包含 8–512 个字符。");
      token.reportValidity();
      return;
    }
    return writeToken(value);
  }

  async function revoke() {
    if (clear.disabled) return;
    const ok = await feedback.confirm({ title: "清空远程管理 token", tone: "danger", confirmLabel: "清空", signal,
      message: "清空后外部将无法再调用该接口。" + (token.value.trim() ? "尚未保存的新 Token 也将被清空。" : "") });
    if (ok && !signal.aborted && !clear.disabled) await writeToken("");
  }

  async function writeToken(value) {
    if (busy || !state.state.data || signal.aborted) return;
    const submitted = revision;
    busy = true;
    state.cancel();
    error.textContent = "";
    update();
    try {
      await request(path, { method: "PUT", json: { token: value }, signal, redirect: "error" });
      if (signal.aborted) return;
      if (submitted === revision) discard();
      feedback.toast({ kind: "success", title: value ? "远程 API Token 已保存" : "远程 API Token 已清空" });
      await reload();
    } catch (reason) {
      // A gateway may include the submitted JSON in an error response. Never echo it.
      if (!signal.aborted) error.textContent = `无法确认 Token 更新结果${reason.status ? `（HTTP ${reason.status}）` : ""}，请先刷新核实。`;
    } finally {
      busy = false;
      if (!signal.aborted) update();
    }
  }

  showEndpoint();
  void reload();
  return () => { token.value = ""; };
}
