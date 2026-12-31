# VideoRoll YouTube Submit

在 Chrome 或 Edge 中右键提交单个 YouTube 视频。VideoRoll 会启动自动处理，**可能自动投稿**。只提交有权使用的内容；如需人工审核，请先在服务端关闭自动投稿。

## 安装

1. **拿到 ZIP**：解压到固定目录。**使用源码**：可直接加载 `extensions/videoroll-youtube-submit/`；如需分发，在仓库根目录运行 `./scripts/build_browser_extension.sh`（需要 `zip`），生成 `dist/videoroll-youtube-submit.zip`。
2. 打开 `chrome://extensions/` 或 `edge://extensions/`，启用“开发者模式”，点击“加载已解压的扩展程序”，选择包含 `manifest.json` 的目录。
3. 在 VideoRoll 的“设置 → 远程 API”保存远程调用 Token，妥善保管原值，页面不会回显。复制页面显示的完整接口地址。
4. 点击扩展图标，填写地址和同一个 Token，选择授权类型与自动投稿方式，点击“保存并授权访问”。核对浏览器提示的主机后再允许访问。保存成功不代表 Token 已通过服务端验证。

默认部署可填 `https://video.example.org` 或 `https://video.example.org/api`，扩展会补全为 `https://video.example.org/api/remote/auto/youtube`。使用其他前缀时请填完整接口地址。

## 提交前确认

- 授权类型默认 `authorized`（已授权），也可选 `own`、`cc` 或 `unknown`。请按实际情况选择；扩展不提交授权证明链接。
- 自动投稿默认“按 VideoRoll 自动模式设置”。“强制开启 / 关闭”会发送 `auto_publish: true / false`。C 入口将其写入新工作流，Rust 远程入口不传递该开关，仍按服务端配置处理。**不要仅靠扩展的“强制关闭”阻止投稿。**

## 右键提交与重试

在 YouTube 视频缩略图链接、播放页空白处或播放器上右键，选择“提交到 VideoRoll 自动模式”。如果出现 YouTube 自带菜单，再右键一次。扩展优先提交右键指向的视频链接，其次才是当前页面的视频。

查看页面右上角提示或扩展徽章：`…` 提交中，`✓` 已受理或视频已存在，`!` 失败。已有视频不会重新启动流水线；处理和投稿进度请到 VideoRoll 查看。

- 连接中断、超时（120 秒）、`5xx` 或未提示 `previously failed` 的 `409`：先检查任务，稍后手动右键重试。自首次提交起 23 小时内，同一视频、接口和请求内容会复用保留的幂等键。扩展不会自动重试。
- 成功、`409 previously failed` 或其他 `4xx` 会清除该键。`401` 请检查 Token，`403` 请确认服务端已配置 Token，`429` 请稍后再试。缺少站点权限时重新保存并授权。

## 保护 Token

仅使用可信的 HTTPS 站点。Token 保存在浏览器扩展本地存储中，通过 Bearer 请求头发送，不要写进网址或截图。**留空会沿用旧 Token，即使更改了地址。** 切换站点前先点“清除本地 Token”。这不会撤销服务端凭据；若已泄露，请在 VideoRoll 清空或更换 Token，并更新其他客户端。
