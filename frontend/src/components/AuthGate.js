import { authApi } from "../api.js";
import { Button, Field, InlineNotice, Input, Section, el } from "./ui.js";

function errorText(error) {
  const text = String(error?.message ?? error).trim();
  return text.length > 400 ? `${text.slice(0, 399)}…` : text;
}

// Do not load a page, subscribe, or request application data until trusted.
export default function AuthGate(root, onTrusted) {
  const panel = Section({ className: "vr-auth vr-stack" });
  root.replaceChildren(panel);

  async function check() {
    panel.replaceChildren(el("p", { role: "status" }, "正在检查设备信任状态…"));
    let status;
    try {
      status = await authApi.status();
    } catch (error) {
      panel.replaceChildren(InlineNotice({ tone: "danger", title: "加载失败", children: errorText(error) }),
        Button({ onClick: check, children: "重试" }));
      return;
    }
    render(status);
  }

  function render(status) {
    if (typeof status?.password_set !== "boolean" || typeof status.trusted !== "boolean") {
      panel.replaceChildren(InlineNotice({ tone: "danger", children: "登录状态响应无效，请检查 API 配置。" }),
        Button({ onClick: check, children: "重试" }));
      return;
    }
    if (status.password_set && status.trusted) return onTrusted();
    const setup = !status.password_set;
    const password = Input({ type: "password", required: true, autocomplete: setup ? "new-password" : "current-password", placeholder: "请输入管理密码" });
    const repeat = Input({ type: "password", required: true, autocomplete: "new-password" });
    const secret = Input({ type: "password", required: true, autocomplete: "off" });
    const error = el("div", { role: "alert", className: "vr-error" });
    const label = setup ? "设置密码" : "登录";
    const submit = Button({ type: "submit", tone: "primary", children: label });
    const form = el("form", { className: "vr-stack" },
      // Fixed single-account login: identify the account to password managers.
      el("input", { type: "text", hidden: true, name: "username", autocomplete: "username", value: "admin" }),
      Field({ label: "管理密码", children: password }),
      setup && Field({ label: "确认密码", children: repeat }),
      setup && Field({ label: "Bootstrap secret", children: secret }), error, submit);
    let busy = false;
    const sync = () => { submit.disabled = busy || !form.matches(":valid"); };
    // Password managers may fill without input events. Recheck before implicit
    // Enter submission and requestSubmit(), without unlocking an in-flight login.
    for (const event of ["input", "change", "focusin", "keydown", "pointerdown"]) form.addEventListener(event, sync);
    sync();
    form.addEventListener("submit", async event => {
      event.preventDefault();
      sync();
      if (submit.disabled) return;
      error.textContent = "";
      if (setup && password.value.length < 8) {
        error.textContent = "密码至少需要 8 个字符";
        return;
      }
      if (setup && password.value !== repeat.value) {
        error.textContent = "两次密码输入不一致";
        return;
      }
      busy = true; sync();
      submit.textContent = "请稍候…";
      let next;
      try {
        next = setup ? await authApi.setup(password.value, secret.value) : await authApi.login(password.value);
      } catch (cause) {
        error.textContent = errorText(cause);
        busy = false; sync();
        submit.textContent = label;
        return;
      }
      form.reset();
      render(next);
    });
    panel.replaceChildren(el("h1", {}, setup ? "设置管理密码" : "管理员登录"),
      el("p", { className: "vr-muted" }, setup ? "首次使用/升级后需要设置管理密码。设置后当前设备将被记住。" : "此设备未被信任，请输入管理密码继续。"),
      form, el("p", { className: "vr-caption" }, "提示：此登录是“设备记住”模式；新设备/清理浏览器数据后需要重新输入密码。"));
    password.focus();
  }

  check();
}
