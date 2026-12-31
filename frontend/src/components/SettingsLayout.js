import { el, Link, Section } from "./ui.js";

const groups = [
  ["生产流水线", "任务来源、编排与媒体处理", [
    ["auto", "自动处理", "业务阶段、渲染与并发策略", "01"],
    ["youtube", "YouTube", "下载、代理与自动发现", "02"],
    ["asr", "语音识别", "ASR 模型、设备与时间轴", "03"],
    ["translate", "翻译与 AI", "模型服务、推理与字幕风格", "04"],
    ["dubbing", "中文配音", "TTS、参考音频与显存策略", "05"],
  ]],
  ["内容与投稿", "发布平台与内容审核", [
    ["publish", "发布", "账号、分区与投稿参数", "06"],
    ["review", "审核", "内容质量与发布条件", "07"],
  ]],
  ["系统管理", "存储资源与外部访问", [
    ["storage", "存储", "目录、资源清理与容量", "08"],
    ["api", "接口", "API 访问与集成", "09"],
  ]],
];

export default function SettingsLayout({ path, children }) {
  const current = path === "/settings/bilibili" ? "/settings/publish" : path;
  let breadcrumb;
  const navigation = el("nav", { className: "vr-section vr-stack", "aria-label": "设置导航" },
    groups.map(([label, description, items]) => el("div", {},
      el("strong", { className: "vr-caption" }, label), el("p", { className: "vr-caption" }, description),
      el("div", { className: "vr-settings-links" }, items.map(([key, title, detail, number]) => {
        const to = `/settings/${key}`;
        if (current === to) breadcrumb = el("div", { className: "vr-between vr-caption" },
          el("span", {}, "设置中心 / ", el("strong", {}, title)), detail);
        return Link({ to, className: "vr-settings-link", "aria-current": current === to ? "page" : null,
          children: [el("small", {}, number), el("span", {}, title, el("small", {}, detail))] });
      })))));
  return el("div", { className: "vr-stack" },
    Section({ className: "vr-stack", children: [
      el("small", { className: "vr-caption" }, "VideoRoll / Configuration"), el("h1", {}, "设置中心"),
      el("p", { className: "vr-muted" }, "管理生产策略、模型、账号与系统资源。部分配置仅影响后续任务；具体页面的应用范围为准。"),
    ] }),
    el("div", { className: "vr-settings" }, navigation,
      el("div", { className: "vr-settings-content vr-stack" }, breadcrumb, children)));
}
