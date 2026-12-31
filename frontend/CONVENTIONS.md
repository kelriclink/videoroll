# VideoRoll 原生前端开发约定

`frontend/` 是可以直接发布的静态目录。使用现代浏览器的 HTML、CSS、JavaScript ES modules、Fetch、WebSocket、`<dialog>` 和 Popover，不需要安装依赖、编译或打包。相对模块路径必须带 `.js`，不要引入 JSX、包名裸导入、`import.meta.env`、CSS import 断言、CDN 或 Tailwind 指令。

## 1. 先运行，再接页面

在仓库根目录执行：

```sh
python3 -m http.server 8080 --bind 127.0.0.1 --directory frontend
```

- 打开 `http://127.0.0.1:8080/tests/foundation.html`。这个文档在导入实际 `main.js` **之前**替换本页的 Fetch、WebSocket 和轮询计时器。它自动模拟首次设置、工作台成功/部分失败、实时帧、离开守卫、卸载等。应看到 **PASS**；失败时页面给出断言和堆栈。刷新可重跑，不会调用真实业务接口。不要用 `file://` 打开 ES 模块。
- `http://127.0.0.1:8080/#/` 是**真实入口**，没有测试后门；单纯的静态服务不提供 `/api` 或 WS，看到认证加载失败是预期行为。联调要用正确的同源网关或隔离 mock，见 §4。生产只需发布 `index.html` 和 `src/` 的运行文件；无需暴露测试目录。
- 脚本响应要用 JavaScript MIME，样式用 `text/css`。不能把模块或接口的 404 重写成成功的 HTML。哈希路由不用服务器做 SPA 路径回退；前端可挂在子目录，API 默认从站点根路径开始。
- 原生模块没有内容哈希。发布时原子替换同一版 HTML、JS、CSS，网关建议 `Cache-Control: no-cache` 配合 ETag/Last-Modified；不要给固定文件名永久缓存。联调改动公共接口后强制刷新或使用全新浏览器上下文，避免旧模块和新页面混用。

|文件或目录|职责与边界|
|---|---|
|`index.html`|入口、首屏主题、相对路径加载 CSS 和 `type="module"`。|
|`src/main.js`|认证后挂载顶栏、移动抽屉、主导航、反馈与路由；只有播控和工作流使用全高内嵌布局。|
|`src/router.js`|路由白名单、动态导入、设置外壳、离开守卫、加载/缺页/错误、页面生命周期。|
|`src/pages/<Name>Page.js`、同名 `.css`|**各页面的工作区**。复杂功能可拆分到页面专属子目录，保留入口文件。不要把页面状态放在模块全局。|
|`src/api.js`|页面统一请求入口，聚合业务 API、登录、工作台和配置驱动的请求方法。|
|`src/lib/`|传输、URL、六组业务端点、请求状态、WebSocket、表单守卫、展示与业务纯函数。不得反向导入页面。|
|`src/components/`、`src/styles.css`|共用 DOM 原语、反馈、登录、状态徽章、设置布局、热点等与主题令牌。多页面并行时不要各自修改公共层。|
|`tests/foundation.html`|浏览器集成冒烟。数据层的独立回归在 `src/lib/tests/`。|

迁移先看 `src/web/src/App.tsx`、对应旧页面及它引用的 `features/`、`api/`、`lib/`，不能只看侧栏。若协作任务附带前端审查蓝图（本轮开发环境 `/tmp/review-frontend.md`），按其 §2–5 对照页面和写入契约，§6–9 检查事件、已知风险、验收；它不是运行依赖或后端实现保证。

## 2. 路由与页面接口

1. **先查 `src/router.js`**。原版路由均已预注册，直接放入精确同名的页面模块即可，**不用改公共文件**。例：`/tasks/new` → `TaskNewPage.js`，`/tasks/:taskId` → `TaskDetailPage.js`，`/agents` → `AgentPage.js`，`/settings/dubbing` → `SettingsYouDubPage.js`。已注册但模块缺失会显示可恢复的加载失败；未注册的地址显示“页面不存在”。
2. 只有全新路径才协调更新 `routes`；动态路径在 `resolveRoute` 中静态匹配之后解析。需要侧栏入口再更新 `main.js` 的 `groups`，设置页更新 `components/SettingsLayout.js`。不要从 URL 拼任意模块名。`/live` 规范为 `/playout`，`/settings` 规范为 `/settings/auto`，`/settings/bilibili` 与 `/settings/publish` 共用发布页。`/workflow` 不在主侧栏。
3. 默认导出 `function Page({root, params, query, signal, navigate, realtime, feedback, path})`。只解构用到的参数。**直接向 `root` 挂载 DOM**，不是返回 HTML 或元素。可不返回值，或返回一个清理函数；也支持异步返回清理函数。
4. 页面自有 CSS 与入口同目录，挂载时调用 `pageStyles(new URL("./MyPage.css", import.meta.url), { signal })`；不用单独样式就不调用。普通动态内容放在固定容器内局部替换，保留表单焦点、选中行、滚动和展开状态。

|上下文|行为|
|---|---|
|`root`|本次挂载独享的 `.vr-page`，已在 `<main>` 内。设置页自动处于 `SettingsLayout` 的内容区，无须自己再包布局。|
|`path` / `params` / `query`|不含 `#` 和查询的路径、解码后的路径参数（如 `params.taskId`）、哈希内查询 `URLSearchParams`。读 `query.get('status')`，不是 `location.search`。路径段单独 `encodeURIComponent`，不要二次编码业务 API 的 ID。|
|`signal`|页面卸载时立即 abort；传给请求、订阅、全局监听、模态与样式。非可取消的 `await` 后检查 `signal.aborted`，尤其跳转、提示和继续下一步写入前。|
|`navigate(to, options?)`|异步返回是否接受导航，**不等待新页数据**。`to` 用 `/tasks?status=FAILED`；普通跳转和仅 `replace:true` 的查询变化都会卸载重挂。普通链接优先用 `Link` / `ButtonLink`，保留新窗口和修饰键行为。|
|`realtime` / `feedback`|共享订阅器、`toast` 与异步 `confirm`，见 §5。不要为每页再开一条连接或创建全局反馈实例。|

**浅更新**仅用于已在本页自行处理的查询变化，例如切换 Agent run、列表筛选。相同 `path` 下 `shallow:true` 只同步地址和已有 `query` 对象，不执行卸载、离开守卫或数据加载；`replace:true` 避免每次输入都增加历史项。路径不同仍按正常路由处理，浏览器前进/后退会重新挂载，请从 URL 恢复选项。不要直接写 `history` 或用 `shallow` 跨任务保留草稿。

```js
const next = new URLSearchParams(query);
if (status) next.set("status", status);
else next.delete("status");
const to = next.size ? `${path}?${next}` : path;
if (await navigate(to, { replace: true, shallow: true })) {
  // query 已更新；这里重置分页，并主动刷新受影响的数据。
  reload();
}
```

## 3. 可复制的最小页面

以下是列表读页面的结构示例，不是完整任务业务。优先同步创建并挂载骨架，然后发请求。`createRequestState` 会取消被替代的读取，失败时保留上次 `data`，卸载时取消在途读取并移除监听。渲染函数要处理首读、空、失败、刷新失败四种状态。

```js
import { request } from "../api.js";
import { Button, EmptyState, InlineNotice, Link, PageHeader, Section, el, pageStyles } from "../components/ui.js";
import { createRequestState } from "../lib/requestState.js";

export default function TasksPage({ root, query, signal }) {
  pageStyles(new URL("./TasksPage.css", import.meta.url), { signal }); // 存在该文件时使用
  root.classList.add("tasks-page");
  const state = createRequestState(null, { signal });
  const list = el("div", { className: "vr-stack" });
  const refresh = Button({ children: "刷新", onClick: reload });
  root.append(PageHeader({ title: "任务", actions: refresh }), Section({ children: list }));

  function reload() {
    return state.run(requestSignal => request("/tasks", {
      query: { limit: 26, status: query.get("status") }, signal: requestSignal,
    }));
  }
  state.subscribe(({ loading, data, error }) => {
    refresh.disabled = loading;
    if (loading && data) return;
    list.replaceChildren();
    if (error) list.append(InlineNotice({ tone: "warning", children: error.message }));
    if (!data) {
      if (!error) list.append(EmptyState({ children: "加载中…" }));
      return;
    }
    if (!data.length) list.append(EmptyState({ children: "暂无任务。" }));
    for (const task of data.slice(0, 25)) {
      list.append(Link({ to: `/tasks/${encodeURIComponent(task.id)}`, children: task.display_title || task.id }));
    }
  });
  void reload();
}
```

完整示例看 `src/pages/DashboardPage.js` 和 `DashboardPage.css`：

- 纯视图函数 `overviewPanel`、`resourcePanel`、`pipelineJob`、`failedTask`、`videoRow` 等返回节点。页面内部持有状态和容器；不要每帧重建整页。`BilibiliDiscoveryView({ compact: true, signal })` 自己管理读取与刷新；独立热点页传 `{ signal }` 即可显示全量。
- 总览每 5 秒最多一个在途请求，10 秒超时。视频、告警、资源每 30 秒通过 `loadSlices(coreLoader, optionalLoaders)` 并行；只应用 `ok` 的分片，失败提示且保留上次结果。手动刷新和实时重同步复用同一组操作，不触发 B 站强刷。
- 仅订阅 `resources`，`system.resources.sample` 直接更新资源；比较 `sampled_at` 避免迟到的 HTTP 结果覆盖实时值。不要把高频 worker 事件放大成聚合查询。清理函数只负责定时器，信号负责请求、订阅和页面样式。

## 4. API、部署与认证

配置由部署方在加载 `main.js` **前**注入，`lib/urls.js` 初始化时读取一次。只允许公开地址和布尔开关，不放任何凭证。兼容 `VITE_` 前缀的同名配置键，无需构建。例：

```html
<script>
  globalThis.VIDEOROLL_CONFIG = {
    ORCHESTRATOR_URL: "/api",
    RUST_NATIVE_DEPLOYMENT: true,
    RUST_V2_FULL_UI: false,
    RUST_V2_UI: false
  };
</script>
```

**浏览器基址和上游路径不是一回事。** HTTP、下载和 WS 从同一业务基址生成，协议由 `http(s)` 推导为 `ws(s)`。不要探测不同基址、失败后换网关或自动重放写请求。

|场景|浏览器基址与设置|实际路由|
|---|---|---|
|旧 Docker 网关 `src/web/nginx.conf`|默认 `/api`，native 关|`/api/tasks` 去前缀给 `app:8000/tasks`；`/api/ws/events` → `/ws/events`。`/api/v1`、`/api/ready`、`/api/live` 属 Hatchet，**不能硬编码 `/api/v1`**。|
|原生网关 `deploy/rust-native/nginx.conf`|`/api`，`RUST_NATIVE_DEPLOYMENT:true`，两个 V2 开关默认关|普通路径改写为上游 `/api/v1/*`，WS → `/api/v1/ws/events`；明确的 `/api/v1/*` 保留，`/api/v2/*` 返回 404；无 Hatchet。|
|直连 C 或原样代理|显式 `/api/v1` 或完整同契约地址，native 开|`/api/v1/tasks`、`/api/v1/ws/events`。`/api/auth/*` 额外别名不表示 `/api/tasks` 可用。跨域还需服务端允许对应凭证与 Origin，优先同源。|
|全站隔离预览|`RUST_V2_FULL_UI:true`|`RUST_V2_LEGACY_API_URL` 或 `/rust-v2/api/v1` 覆盖业务基址，含认证和 WS。顶栏警告不是写保护；勿实际投稿、勿回落生产。|
|可选测试台|`RUST_V2_UI:true`|仅开启 `#/rust-v2`；其 `rustV2Request` 走 `RUST_V2_API_URL` 或 `/rust-v2/api/v2`，外层认证仍用业务基址。与预览开关独立，两种隔离地址均需配套代理。|

`#/playout` 是 SPA 页面，`FFPLAYOUT_URL` 默认 `/playout/` 是 iframe 服务；`#/workflow` 的 `HATCHET_DASHBOARD_URL` 默认 `/workflow-ui/`，native 模式应显示诊断而非挂载 Hatchet。`/social-login/`、`/social-publish/`、ffplayout 专用根路径和桌面授权资源都不是常规业务端点。

```js
import { request, tasksApi, systemOverview, HttpError } from "../api.js";

const task = await tasksApi.get(params.taskId, { signal });
const snapshot = await systemOverview({ signal });
const alerts = await request("/operations/alerts", { query: { status: "active", limit: 8 }, signal });
// 以下仅示范请求格式：写入前按实际页面校验、确认并防重入。
await request("/settings/youtube", { method: "PUT", json: { proxy }, signal });
await tasksApi.uploadVideo(params.taskId, file, { signal });
const downloadUrl = tasksApi.assetDownloadUrl(params.taskId, assetId);
```

- `api.js` 具名导出 `tasksApi`、`publishApi`、`subtitleApi`、`translateApi`、`desktopApi`、`renderManagementApi`，另有 `systemOverview`、`systemResources`、`authApi`、`dashboardApi`。签名见 `src/lib/api/*.js`；业务方法优先复用，常规选项是末尾 `{ signal, timeoutMs, retries }`，可选业务参数在其前。不要重复实现同一端点。
- 未封装的端点用 `request('/业务路径', options)`。`query` 为对象或 `URLSearchParams`，跳过 null/undefined；`json` 负责序列化及 `Content-Type`，未给 method 时默认 POST；原始 `body` 和 `json` 二选一。上传用 `FormData` + 显式 POST，不手填 multipart boundary。日志可传 `response:'text'` 和 `headers:{ Range:'bytes=-200000' }`。低层 `fetchJson`/`fetchText` 接收**已经拼好的 URL**，不要重复加基址。
- 默认读取超时 30 秒，`timeoutMs:0` 关闭；长写入默认无超时。默认不重试；显式 `retries` 只对可重试读取起效。空响应返回 `undefined`；非 2xx 抛 `HttpError`，保留 `status/statusText/detail/body`，409 读取结构化冲突。写请求断线/取消不等于后端回滚；先查状态，不盲目重发。区分“提交成功”和“业务完成”。
- 管理端默认 `credentials:'include'`，首次 `GET /auth/status` 通过后才挂载；设置密码的 `X-Videoroll-Admin-Bootstrap` 只用于 `/auth/setup`。不在页面保存密码、Cookie、grant、远程 API 密钥或模型密钥，不放进 URL、日志或持久化存储。
- 受控集成可显式调用 `setApiToken(token)`（`x-videoroll-v2-internal-token`）或 `setApiToken(token, 'bearer')`，`setApiToken('')` 清除。令牌仅在内存、限定业务 origin/path，避开共享网关的非业务命名空间并拒绝带认证头的重定向。**不是浏览器登录替代品**；原生 WebSocket、`<a>` 下载、iframe 不携带自定义头，仍依赖有效会话。普通页面不要自行配置全局 token。

## 5. 实时、表单和反馈

```js
// 挂载期：realtime 是页面上下文提供的共享实例。
realtime.subscribe(["resources"], event => {
  if (event.name === "system.resources.sample") showSample(event.data);
}, reload, { signal });
window.addEventListener("resize", resize, { signal });
const timer = setInterval(() => { if (!state.state.loading) void reload(); }, 5000);
return () => clearInterval(timer);
```

主题为 `tasks`、`queue`、`resources`、`agents`、`publishing` 或 `task:<UUID>`。首次订阅自动连接，最后一条取消后释放；第三个参数处理重连/重同步，第四个绑定 `signal`，也可使用返回的取消函数。`realtime.onStatus((status, code) => {}, { signal })` 观察连接状态。不要自行重放写动作；业务按对象 ID 筛选事件。定时器、观察器、媒体对象 URL 等非信号资源用 `return cleanup` 回收。

```js
import { beforeLeave } from "../router.js";
import { createUnsavedChangesGuard } from "../lib/unsavedChanges.js";

// 在 Page 内建立一次，多个独立表单组汇总 dirty 状态。
const guard = createUnsavedChangesGuard({ beforeLeave, signal, confirm: feedback.confirm });
guard.setEnabled(dirty);
// 保存成功后按剩余脏字段重新设置，不要清掉其他组尚未提交的编辑。
```

- `beforeLeave(check, { signal })` 支持同步/异步布尔，返回注销函数。守卫处理整页刷新和 SPA 离开，`signal` 时自动注销。更新操作使用 `busy` 防双击；操作失败恢复按钮，不清草稿。轮询草稿可用 `lib/requestState.js` 的 `createDirtyFieldState`、`editDirtyField`、`applyServerValue` 和保存/冲突辅助，不用服务器快照覆盖本地编辑。
- `await feedback.confirm({ title, message, tone:'danger', confirmLabel:'删除', cancelLabel:'取消', signal })` 返回布尔，取消、Esc、卸载都为 false。破坏性操作确认范围要准确，尤其全局批量、重试投稿和清理。`feedback.toast({kind:'success', title, message})` 适合用户操作结果，`kind` 为 success/error/info/warning。后台轮询错误用页内消息，保留成功数据，避免提示轰炸。

## 6. 共享 UI 与样式

`components/ui.js` 是具名导出。组件接收一个选项对象并返回真实节点，`children` 可为节点、文本、数值或数组。`el(tag, attrs, ...children)` 支持 `className`、`onClick` 等事件函数、标准 HTML 属性名、布尔属性、`aria-*` 和 `data-*`，忽略 null/undefined 和布尔子项，保留数字 0。文本不解析为 HTML；后端数据不得拼进 HTML、动态属性名或事件代码。外链校验协议，使用 `rel="noopener noreferrer"`。

|用途|组件与常用属性|
|---|---|
|操作与链接|`Button({children, onClick, tone, size, disabled})` 默认 `type:'button'`，提交显式 `type:'submit'`；tone=primary/secondary/danger/warning/ghost，size=sm/xs。`Link({to, children})` 是 SPA 链接，`ButtonLink` 用 `to` 或真实 `href`。|
|布局|`PageHeader({title, description, actions})`、`Section({children, className})`、`SectionHeader({title, description, actions})`、`Metric({label, value, detail, tone})`。|
|反馈|`InlineNotice({title, tone, children})` 使用 info/warning/danger/success；`TechnicalDetails({summary, children})` 为原生 details；`EmptyState({children})`。`Modal({title, children, actions})` 返回 dialog，自行挂载、`showModal()`、`close()` 并在卸载移除。|
|表单|`Field({label, hint, children: Input({value, onInput})})`、`Textarea`、`Select({value, children: options, onChange})`。选项用 `el('option',{value},label)`。`SettingsSaveBar({dirty,busy,onSave,onDiscard,extraActions})` 只画当前状态，变化后更新节点。|
|数据表|`TableToolbar({title,description,meta,filters,actions})`、`DataTable({children:[thead,tbody]})` 用原生表结构和横向滚动容器；`PaginationControls({page,pageSize,currentCount,totalItems,hasNext,onPrev,onNext,disabled})` 的 page 从 0 开始，游标列表可不传总数。`MoreMenu({label,children})` 使用原生 popover，子按钮可用 `menuItemClass`。|
|专用组件|从 `components/StatusBadge.js` 默认导入 `StatusBadge({status,compact})`，展示规则来自 `lib/taskPresentation.js`。`ModelChoiceSelect`、`TranslationStyleOptions` 分别从同名模块具名导入。`BilibiliDiscoveryView` 是默认导出。|

样式优先使用 `--vr-bg/panel/inset/border/outline/text/secondary/muted`、`--vr-info/success/warning/danger`（及 `-bg`、`-border`）、`--vr-font`、`--vr-mono`、`--vr-xs/sm`、`--vr-space-1` 至 `--vr-space-6`（4 至 24px）、`--vr-radius` 和 `--vr-panel-radius`。深浅色由根节点 `.dark` 和 `videoroll-theme` 控制，页面不要另存主题。

复用 `.vr-page`（自动）、`.vr-stack`（纵向间距）、`.vr-actions`（横向换行）、`.vr-between`（两端对齐）、`.vr-caption`、`.vr-muted`、`.vr-chip`、`.vr-truncate`、`.vr-clamp`。页面样式即使会卸载也要加页面类前缀，不要重置全局标签。窄屏优先 `min-width:0`、`minmax(0,1fr)` 和局部滚动；检查 375px、768px 和宽屏，主题切换不能丢失表单。

## 7. 每页交付检查

- 运行 §1 的框架冒烟，再用该页自己的 mock 覆盖成功、空白、局部失败、乱序、重试、取消与未保存离开。**框架冒烟不会自动覆盖新增页面**。可以参考其 mock 顺序另建独立测试文档，不要往生产模块加测试分支。
- 通过真实哈希深链和侧栏进入，检查前进、返回、刷新、修饰键新开、切换对象、移动抽屉、键盘与深浅色。离页后不再轮询、无重复订阅/过期 toast，重新进入只加载一次。浏览器控制台无未捕获错误，Network 中模块和样式正常返回。
- 按旧代码核对路径、动词、查询、空体/JSON/上传、响应字段、下载与确认范围。测试不能连生产执行投稿、清理等写操作；不要提交凭证、生成物或调试数据。并行开发仅提交自己的页面、样式、辅助和测试，公共契约变化先协调。
