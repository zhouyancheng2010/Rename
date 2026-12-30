# 局域网访问与登录（DEP-015 / WEB-007 / WEB-003）

| 项 | 内容 |
|---|---|
| 默认状态 | **关闭**：本机 Hub 只监听 `127.0.0.1`，页面内嵌一次性 `rh-token`，API 使用 `X-RH-Token`（与既有 UI 测试兼容） |
| 显式开启 | 必须同时给出：非回环 IPv4 绑定地址 + 显式确认短语 `ENABLE LAN ACCESS`（CLI/桌面/脚本/设置页四层都校验） |
| LAN 认证 | 页面不再内嵌 token；全部 API 需登录会话（HttpOnly + SameSite=Strict Cookie）；回环模式旧 `X-RH-Token` 在 LAN 模式被忽略 |
| 登录凭据 | 用户名 `admin` + 首次开启自动生成的 20 位随机密码；仅 PBKDF2-HMAC-SHA256 哈希落盘 `data-dir\lan-auth.json`；一次性明文写 `data-dir\lan-credentials-once.txt`，首次登录成功后自动删除 |
| 传输加密 | **本版本 Hub 不内置 TLS/HTTPS**：`--tls-cert/--tls-key` 会被明确拒绝（退出码 2），不假装支持；局域网为 HTTP，需用户确认风险；支持前置反向代理终止 TLS（`--tls-proxy` + `--allowed-origin`） |
| 关闭 | 设置页/脚本/API 关闭后**立即停止非回环监听**并回 `127.0.0.1`；所有 LAN 会话失效 |
| 脚本 | `scripts/toggle-lan-access.ps1`（Status / Enable / Disable；不修改防火墙、不写注册表、不启停服务） |
| 自动化测试 | `engine/tests/test_lan_access.ps1`（独立端口 18438/18439 + 临时 data-dir，HTTP 级全流程）、`apps/desktop/scripts/lan-access-smoke.mjs`（桌面壳 7 场景）、`scripts/smoke-local-hub.ps1 -Lan` |
| 单元测试 | `engine/tests/test_core.cpp` 新增 `LAN bind and Origin policy`、`LAN auth bootstrap, login, lockout and sessions`、`LAN config file persistence` |

> 本文件描述当前实现与实测边界。未验证项在 §10 单列，不写成通过。

## 1. 安全模型

### 1.1 回环模式（默认，WEB-003 / DEP-008）

- 监听 `127.0.0.1:<port>`（默认 18420）。
- `GET /` 的 HTML 注入每进程随机 `rh-token`（64 hex）；API 要求 `X-RH-Token`。
- 额外加固（不破坏现有测试）：
  - 所有请求校验 `Host`：只允许 `127.*`、`localhost`、`[::1]` 且端口匹配（防 DNS rebinding 读取页面 token）；其它 Host 返回 403 `host_not_allowed`。
  - 若带 `Origin`，只允许 `http://127.0.0.1:<port>` / `http://localhost:<port>` / `http://[::1]:<port>`；跨源返回 403 `origin_not_allowed`。不带 `Origin` 的本地脚本/测试请求保持兼容（`X-RH-Token` 仍是 CSRF 边界）。
  - `GET /api/v1/health` 保持公开（桌面就绪探测、现有测试依赖）。
- 回环模式不启用登录、不生成 LAN 凭据、不监听非回环地址。

### 1.2 LAN 模式（显式开启，WEB-007 / DEP-015）

1. **页面无 token**：`GET /`、`/index.html` 在 LAN 模式下移除 `<meta name="rh-token">` 并清空 `__RH_TOKEN__`；回环客户端访问 LAN 模式的 Hub 也拿不到 token。
2. **会话认证**：除 `/api/v1/auth/status`、`/api/v1/auth/login`、`/api/v1/auth/logout` 外，所有 `/api/v1/*`（含 `/api/v1/health`）都要求 `rh_session` Cookie；`X-RH-Token` 在 LAN 模式一律不被接受。
3. **Cookie**：`rh_session=<64 hex>; Path=/; HttpOnly; SameSite=Strict; Max-Age=<ttl>`；使用 `--tls-proxy` 时追加 `Secure`。会话仅存内存（重启 Hub 即全部失效）。
4. **会话生命周期**：默认绝对 TTL 480 分钟（`--session-ttl-minutes`），空闲超时 120 分钟；`--session-ttl-seconds` 仅用于测试覆盖。过期/登出/关闭 LAN 后立即失效；过期事件写入审计。
5. **凭据**：
   - 用户名 `admin`；密码 20 位随机字符（字母数字、分组连字符，约 118 bit 熵）。
   - `lan-auth.json` 仅保存 `pbkdf2-hmac-sha256`、`iterations=120000`、16 字节随机盐、哈希；不保存明文。
   - 首次开启（CLI 启动、`POST /api/v1/lan/enable` 或设置页）生成一次性明文文件 `lan-credentials-once.txt`；首次成功登录后删除。密码不写入日志、审计、状态文件、脚本 JSON 输出或证据。
   - 凭据文件损坏时**失败关闭**（拒绝 LAN 启动/登录，不静默重置）。
6. **登录限速/锁定**：按客户端 IP 统计；默认 300 秒窗口内失败 5 次 → 锁定 300 秒（`--lan-max-failures`、`--lan-lockout-seconds`、`--lan-failure-window-seconds`）；锁定期间返回 429 `too_many_attempts` + `Retry-After`，即使密码正确也拒绝。锁定状态在内存中，重启 Hub 会清除。
7. **审计**：`data-dir\logs\hub-audit.log`（JSON Lines，追加写）。事件：`lan_enabled`、`lan_disabled`、`lan_bind_failed`、`credentials_generated`、`credentials_consumed`、`login_success`、`login_failure`、`login_locked`、`logout`、`session_expired`、`sessions_invalidated`、`origin_rejected`、`csrf_origin_required`。字段：`timestamp`、`event`、`client_ip`、`user`、`method`、`path`、`detail`。**不记录**密码、token、Cookie。`--tls-proxy` 时 `client_ip` 取 `X-Forwarded-For` 首项。
8. **Host 校验**：LAN 模式绑定 `0.0.0.0` 时允许：回环主机、私有 IPv4（`10/8`、`172.16/12`、`192.168/16`、`169.254/16`、`100.64/10`）、单标签主机名、`.local`/`.lan`/`.home.arpa`、`--allowed-host`；绑定具体 LAN IP 时只允许该 IP + 回环 + 允许列表；公网域名/任意域名拒绝（403 `host_not_allowed`）。防 DNS rebinding。
9. **Origin / CSRF**：
   - 允许来源：回环来源；LAN 模式下 `http://<请求 Host>` 同源；`--allowed-origin`（反向代理，规范化后精确匹配）。
   - 任何请求（含静态页面、`auth/status`、GET API）若带 `Origin` 且不在允许列表 → 403 `origin_not_allowed` 并写 `origin_rejected` 审计；无 `Origin` 的本地脚本/CLI 请求不受影响。
   - LAN 模式下 `POST/PUT/PATCH/DELETE` **必须**带同源 `Origin` 或 `Referer`；两者都缺失 → 403 `csrf_origin_required`；`Origin: null`/第三方来源 → 403。
   - `SameSite=Strict` Cookie 作为第二道防线；无 CORS 响应头。
   - 登录：带 `Origin` 时校验（跨源登录 → 403）；无 `Origin`（curl/脚本/桌面）允许；登录限速与锁定保护。
   - 登出：带 `Origin` 时校验；无 `Origin` 允许（Cookie 失效即可）。
10. **CSP 与响应头**：保持 `default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self' data: blob:; font-src 'self' data:; connect-src 'self'; frame-ancestors 'none'; base-uri 'self'; form-action 'self'`（登录表单在 SPA 内，无内联脚本、无内嵌 token）；追加 `X-Content-Type-Options: nosniff`、`X-Frame-Options: DENY`、`Referrer-Policy: no-referrer`、`Cross-Origin-Resource-Policy: same-origin`、`Permissions-Policy`。
11. **静态资源**：`/`、`/index.html`、`/app.js`、`/app.css`、`/assets/*` 无需登录（登录页需要加载 SPA）；不含文件数据或 token。所有数据/操作 API 需会话。
12. **关闭即停**：`POST /api/v1/lan/disable` 使会话全部失效、删除 `lan-control.token`、持久化 `enabled=false`、停止当前监听并在约 250ms 内重新绑定 `127.0.0.1`；非回环地址立即不可达。回环模式重新提供 `rh-token` 页面。

### 1.3 TLS 真实支持情况（不假装支持）

- 本构建的 `cpp-httplib` **未启用** `CPPHTTPLIB_OPENSSL_SUPPORT`，离线环境也没有 OpenSSL 头/库；因此 **Hub 不能直接提供 HTTPS**。
- `--tls-cert <pem>` / `--tls-key <pem>` 会被参数解析识别，但立即以退出码 2 拒绝，并提示：
  `TLS is not supported by this build ... Terminate TLS at a reverse proxy ... --tls-proxy --allowed-origin https://<public-host>`。
- 因此 LAN 开启后是 **HTTP 明文**。安全闸门要求：
  - 用户必须显式输入确认短语 `ENABLE LAN ACCESS`（CLI/脚本/设置页/桌面配置四层）；
  - 设置页、脚本警告块、Hub 启动日志、`LAN-ACCESS.md` 都明确提示“HTTP 未加密、仅限可信网络、建议防火墙限制来源或前置 TLS 反代”；
  - 不建议把 Hub 端口直接暴露到不可信网络或公网。
- **推荐的反向代理 TLS 方案**（见 §7）：Hub 仍以 LAN 模式运行（登录必需、无内嵌 token），反向代理终止 TLS 并转发到 Hub；`--tls-proxy` 使会话 Cookie 带 `Secure` 并信任 `X-Forwarded-For`；`--allowed-origin https://<public-host>` + `--allowed-host <public-host>` 让 Host/Origin 校验通过；防火墙只放行反代端口并阻止局域网直接访问 Hub 端口。
- 反向代理方案未做端到端实测（本机无证书/代理环境）；`--tls-proxy` 的 Host/Origin/Cookie 逻辑有单元测试与 `--allowed-origin` 参数校验测试，但不等同于真实验收。

## 2. 配置与数据文件

| 路径 | 用途 | 是否含明文秘密 |
|---|---|---|
| `%APPDATA%\RenameHub\lan-access.json`（可用 `-ConfigPath` / `RENAMEHUB_USER_DATA` 覆盖） | 桌面端启动请求/安全闸门配置 | 否 |
| `<data-dir>\lan-access.json` | Hub 持久化的显式 opt-in（运行时开关/启动参数/脚本写入；无 `--host` 启动时生效） | 否 |
| `<data-dir>\lan-access-state.json` | Hub 当前运行态：`mode`、`bind_address`、`port`、`auth_required`、`tls`、`tls_proxy`、`updated_at`（绑定失败时含 `fallback`/`fallback_reason`） | 否 |
| `<data-dir>\lan-auth.json` | 登录凭据（用户名、PBKDF2 参数、盐、哈希） | 否（仅哈希） |
| `<data-dir>\lan-credentials-once.txt` | 首次开启的一次性用户名/密码；首次成功登录后自动删除 | **是**（一次性） |
| `<data-dir>\lan-control.token` | 本机控制令牌（64 hex），仅回环对端 + `X-RH-Local-Control` 头可用于立即关闭 LAN（供脚本使用）；关闭/回环启动时删除 | 是（本机文件） |
| `<data-dir>\logs\hub-audit.log` | 安全审计 JSON Lines | 否 |
| `<data-dir>\logs\` 其它 | Hub/桌面日志（stdout/stderr、desktop.log）；不含密码/token | 否 |

`<data-dir>`：桌面端启动 Hub 时为 `<userData>\data`（通常 `%APPDATA%\RenameHub\data`）；直接启动 Hub/服务时为 `%LOCALAPPDATA%\RenameHub\data`；桌面开发模式通常为 `build\dev-data` 或 `RENAMEHUB_DATA_DIR`。`toggle-lan-access.ps1` 默认会探测哪个目录已有 Hub 的 `lan-access-state.json`（否则优先桌面布局），也可用 `-DataDir` 显式指定。

`lan-access.json` 结构（桌面与 Hub 共用）：

```json
{
  "schema": 1,
  "enabled": true,
  "confirmed": true,
  "bindAddress": "0.0.0.0",
  "requireAuthentication": true,
  "httpsRecommended": true,
  "updatedAt": "2026-12-30T11:00:00.000Z",
  "updatedBy": "lan-enable-api"
}
```

- 只有 `enabled=true && confirmed=true && requireAuthentication=true && bindAddress` 是非回环合法 IPv4 时才视为有效 opt-in。
- 缺少文件、字段不全、未确认、`requireAuthentication!=true`、回环/非法地址：一律按关闭处理。
- `RENAMEHUB_LAN_ACCESS=0` 是桌面端应急关闭开关（仅当前桌面进程，不持久化）；`RENAMEHUB_LAN_ACCESS=1` 必须同时 `RENAMEHUB_LAN_CONFIRM=1` 与 `RENAMEHUB_LAN_BIND=<非回环 IPv4>`，否则拒绝并保持回环。

## 3. Hub CLI 参数

```
--host <address>               默认 127.0.0.1；非回环地址必须搭配 --allow-lan
--allow-lan                    显式允许绑定非回环 IPv4（默认关闭）
--lan-confirm <phrase>         必须为 "ENABLE LAN ACCESS"（与 --allow-lan 同时出现）
--loopback-only                忽略持久化 LAN 配置，强制 127.0.0.1
--port <port>                  默认 18420
--data-dir <path>              默认 %LOCALAPPDATA%\RenameHub\data
--web-root <path>              默认 <exe-dir>\web
--tls-cert <pem>               本构建不支持；明确报错退出（退出码 2）
--tls-key <pem>                本构建不支持；明确报错退出（退出码 2）
--tls-proxy                    前置 TLS 反代：Cookie 加 Secure、信任 X-Forwarded-For；需 --allowed-origin/--allowed-host
--allowed-origin <origin>      额外允许的 Origin（可重复；规范化后精确匹配，如 https://renamehub.example.com）
--allowed-host <host>          额外允许的 Host 主机名（可重复；反代用）
--session-ttl-minutes <n>      会话绝对 TTL（默认 480）
--session-ttl-seconds <n>      会话 TTL 秒级覆盖（仅测试/调试）
--lan-max-failures <n>         触发锁定的失败次数（默认 5）
--lan-lockout-seconds <n>      锁定时长（默认 300）
--lan-failure-window-seconds <n> 失败计数窗口（默认 300）
```

启动模式解析（`main.cpp`）：

1. `--host` 为回环地址 → 回环模式（忽略持久化 LAN 配置，不修改它）。
2. `--host` 为非回环 IPv4 → 必须同时有 `--allow-lan` 且 `--lan-confirm` 精确等于 `ENABLE LAN ACCESS`，否则退出码 2；成功后持久化 `<data-dir>\lan-access.json` 并进入 LAN 模式。
3. `--allow-lan` 但 `--host` 缺失/回环 → 退出码 2。
4. `--loopback-only` → 强制回环（与 `--allow-lan` 同时出现时退出码 2）。
5. 未给 `--host`：读取 `<data-dir>\lan-access.json`，有效则进入 LAN 模式（使用其中 `bindAddress`），否则回环。
6. 显式 LAN 启动绑定失败（如地址不属于本机）→ 打印错误并退出码 1（不静默换地址）；桌面壳会回退到回环并记录 `fallback`。
7. 运行期 `POST /api/v1/lan/enable` 预校验地址必须是 `0.0.0.0` 或本机已分配 IPv4；不合法返回 422 `invalid_bind_address`；重绑定失败（极小概率）会回退回环、写 `lan_bind_failed` 审计并持久化关闭。
8. `--tls-proxy` 只能用于 LAN 模式（回环模式页面内嵌 token，经反代会泄露，故拒绝并退出码 2）。

## 4. 三层开关（设置页 / 桌面端 / 脚本）

### 4.1 设置页（`SettingsView.vue`）

- “设置 → 局域网访问”卡片：
  - 状态：已关闭（仅本机回环）/ 已开启（需登录）；绑定地址、端口、认证方式、传输加密（明确“无（HTTP，仅限可信网络）”）、一次性凭据是否待首次登录。
  - 开启：先展示风险说明（文件操作 API 暴露、无 HTTPS、一次性凭据），输入绑定地址（默认 `0.0.0.0`，也可填本机 LAN IPv4）与确认短语 `ENABLE LAN ACCESS`；按钮在短语完全匹配前禁用。
  - 成功后弹窗**仅一次**显示用户名/密码（同时写入 `data-dir\lan-credentials-once.txt`），要求用户保存；确认后页面重新加载进入登录页。
  - 关闭：二次确认 → 调 `POST /api/v1/lan/disable` → 立即停止非回环监听并回环；页面重新加载取回回环 token。
- 登录页（`App.vue`，LAN 模式未登录时替代主界面）：
  - 用户名/密码；错误提示（凭据错误、锁定与剩余秒数、来源校验失败、网络错误）；首次登录提示读取 `lan-credentials-once.txt`；HTTP 风险提示；登录成功后进入工作台；顶部栏出现“退出登录”。
  - 每 8 秒轮询 `/api/v1/auth/status`：会话过期/被关闭/在别处登录会同步登录页；不刷新页面。
  - 登录页不依赖任何内嵌 token；`api.ts` 未改动，LAN 模式 `localToken` 为空，浏览器自动携带同源 Cookie。

### 4.2 桌面端（`apps/desktop/src/main.js`）

- 启动决策：
  - 桌面 `lan-access.json` 显式 `enabled+confirmed+requireAuthentication+非回环绑定` 或环境变量三件套 → 传 `--allow-lan --lan-confirm "ENABLE LAN ACCESS" --host <bind>`。
  - `RENAMEHUB_LAN_ACCESS=0` 或桌面配置存在但未启用/非法 → 传 `--host 127.0.0.1 --loopback-only`（应急关闭优先）。
  - 桌面无配置且无环境变量 → 读取 `<data-dir>\lan-access.json`；有效则跟随持久化 opt-in（来源 `hub-persisted`）并传 LAN 参数，否则回环。
  - 桌面端传 `--loopback-only` 时不会删除 Hub 持久化 opt-in（临时覆盖）。
- 启动后读取 `/api/v1/auth/status` 对齐真实状态；每 3 秒轮询一次；模式/绑定变化时更新 `lan-access-state.json`、托盘文案并重新加载窗口（绑定到具体 LAN IP 时切换 URL）。
- 绑定失败回退：Hub 以退出码 1 退出时，桌面记录 `LAN bind on <addr> failed ... falling back to 127.0.0.1`，以 `--host 127.0.0.1 --loopback-only` 重启，状态文件 `fallback=true`、`fallbackReason` 记录原因；托盘显示“已请求但回退到 127.0.0.1”。
- 已有 Hub 在运行时 attach，不改其绑定；状态标记 `attached=true`，托盘显示由已运行 Hub 决定。
- 托盘文案：已关闭（默认，仅 127.0.0.1）/ 已开启（绑定 X，需登录）/ 已请求但回退 / 由已运行 Hub 决定。
- 资源管理器右键选择转发：回环模式仍读页面 token；LAN 模式读取 Electron 窗口会话中的 `rh_session` Cookie 并带 `Origin` 转发（未登录时跳过转发，仅打开工作台）。

### 4.3 脚本（`scripts/toggle-lan-access.ps1`）

```powershell
# 只读状态（配置 + 实时 Hub 状态）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Status -Json

# 开启（默认交互输入 ENABLE LAN ACCESS；-Force 跳过交互用于自动化）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 `
  -Action Enable -BindAddress 0.0.0.0 -ConfirmLanExposure

# 开启并立即应用到正在运行的 Hub（无需重启桌面端）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 `
  -Action Enable -BindAddress 0.0.0.0 -ConfirmLanExposure -Force -Json

# 关闭（删除桌面配置；若 Hub 在 LAN 模式且能找到 data-dir\lan-control.token，则立即停非回环监听）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Disable

# 开发/自定义数据目录
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 `
  -Action Enable -BindAddress 0.0.0.0 -ConfirmLanExposure -DataDir .\build\dev-data -ConfigPath .\build\dev-profile\lan-access.json
```

- 参数：`-Action Status|Enable|Disable`、`-BindAddress`、`-ConfigPath`、`-DataDir`（默认自动探测 Hub 数据目录：优先已有 `lan-access-state.json` 的桌面/本机目录，其次 `%APPDATA%\RenameHub\data`，再 `%LOCALAPPDATA%\RenameHub\data`）、`-Port`（默认 18420）、`-ConfirmLanExposure`、`-Force`、`-NoApply`、`-Json`。
- `Enable`：先校验确认开关/地址/确认短语，写桌面配置，同时写 `<data-dir>\lan-access.json` 持久化 opt-in（因此即使桌面配置缺失，直接启动 Hub（不带 `--host`）也会进入 LAN）；若 Hub 在回环模式运行，则从回环页面读取 token 调 `POST /api/v1/lan/enable`（带确认短语与绑定地址），成功后 Hub 立即切 LAN；若 Hub 未运行或 `-NoApply`，配置在下次桌面/Hub 启动时生效。Hub 以 422/500 明确拒绝时回滚刚写的桌面配置与 Hub 持久化配置。
- 凭据输出：交互模式（非 `-Force` 且非 `-Json`）在控制台显示一次用户名/密码并提示一次性文件路径；`-Force`/`-Json` 只显示文件路径，**绝不把密码写进 JSON 输出**。
- `Disable`：删除桌面配置，并把 `<data-dir>\lan-access.json` 写为 `enabled=false`（确保下次启动无论桌面配置是否存在都保持回环）；若 Hub 未运行，清理陈旧的 `lan-control.token`；若 Hub 在 LAN 模式，读取 `-DataDir\lan-control.token` 调 `POST /api/v1/lan/disable`（仅本机对端——回环或本机网卡 IP——+ 控制令牌，无需浏览器会话），Hub 立即停非回环监听并回环；若绑定具体 LAN IP 导致 `127.0.0.1` 不可达，脚本会读取 `<data-dir>\lan-access-state.json` 中的 `bind_address` 并通过该地址发送关闭请求；若找不到控制令牌（数据目录不一致）则提示重启桌面端或在设置页关闭。
- 不修改防火墙、不写注册表、不启动/停止服务。
- 恢复出厂/忘记密码：停止 LAN → 删除 `<data-dir>\lan-auth.json` 与 `lan-credentials-once.txt` → 重新开启 LAN（或重启 LAN 模式）会生成新的一次性凭据。

## 5. API 一览

| 方法 | 路径 | 鉴权 | 说明 |
|---|---|---|---|
| GET | `/api/v1/auth/status` | 公开 | 返回 `mode`、`auth_required`、`authenticated`、`username`、`setup_pending`、`bind_address`、`port`、`tls`、`tls_proxy` 及版本/uptime；回环模式 `authenticated=true` |
| POST | `/api/v1/auth/login` | 公开（带 Origin 时校验） | JSON `{username,password}`；成功设 `rh_session` Cookie；失败 401 `invalid_credentials`；锁定 429 `too_many_attempts` + `Retry-After` |
| POST | `/api/v1/auth/logout` | 可选 Cookie | 失效会话、清 Cookie |
| GET | `/api/v1/health` | 回环公开；LAN 需会话 | 健康信息 |
| GET | `/api/v1/lan/status` | 回环 token / LAN 会话 | 当前 LAN 状态、绑定、允许来源、一次性凭据状态 |
| POST | `/api/v1/lan/enable` | 回环 token / LAN 会话（仅回环模式可调用） | JSON `{confirm:"ENABLE LAN ACCESS", bind_address?}`；首次生成凭据并**仅本次响应**返回 `credentials`；成功后异步重绑定（约 250ms），客户端应轮询 `auth/status` |
| POST | `/api/v1/lan/disable` | LAN 会话 + 同源 Origin；或回环对端 + `X-RH-Local-Control` | 立即停非回环监听、失效会话、清控制令牌、持久化关闭；回环模式调用为幂等关闭 |
| 其它 `/api/v1/*` | | 回环 `X-RH-Token`；LAN 会话 Cookie（写操作还需同源 Origin/Referer） | 与既有接口一致 |

- `POST /api/v1/lan/enable` 的 `credentials` 只在生成新密码时出现且仅一次；不写入日志/审计/状态文件。
- 重绑定期间旧监听会关闭约 250ms；客户端应重试/轮询 `/api/v1/auth/status`。

## 6. 启用 / 关闭 / 回滚步骤

### 6.1 设置页（推荐普通用户）

1. 打开 `http://127.0.0.1:18420/#/settings`。
2. “局域网访问”卡片 → “开启局域网访问…” → 选择绑定地址（默认 `0.0.0.0`）→ 输入 `ENABLE LAN ACCESS` → 确认开启。
3. 弹窗只显示一次用户名/密码；立即保存；点击“我已保存，重新加载登录”。
4. 页面重新加载到登录页，用凭据登录；顶部栏可退出登录。
5. 局域网设备访问 `http://<本机 LAN IP>:18420/`，同样进入登录页。
6. 关闭：设置页 → “关闭局域网访问” → 确认；页面自动重新加载回本机回环。

### 6.2 脚本 / 命令行

```powershell
# 1) 开启（立即生效；交互确认）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 `
  -Action Enable -BindAddress 0.0.0.0 -ConfirmLanExposure
# 凭据在控制台显示一次，并写入 <data-dir>\lan-credentials-once.txt

# 2) 查看状态
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Status

# 3) 关闭（立即停非回环监听）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Disable
```

或直接启动 Hub（独立端口示例）：

```powershell
.\rh-hub.exe --host 0.0.0.0 --allow-lan --lan-confirm "ENABLE LAN ACCESS" `
  --port 18420 --data-dir "$env:LOCALAPPDATA\RenameHub\data" --web-root .\web
```

### 6.3 防火墙与风险提示

- 默认不要放行 Hub 端口。确需局域网访问时，建议只允许指定网段/主机：

```powershell
# 示例：仅允许 192.168.5.0/24 访问 18420/TCP（按实际网段调整；需管理员）
New-NetFirewallRule -DisplayName "RenameHub LAN 18420" -Direction Inbound -Protocol TCP `
  -LocalPort 18420 -RemoteAddress 192.168.5.0/24 -Action Allow -Profile Private
# 关闭 LAN 后可删除该规则
Remove-NetFirewallRule -DisplayName "RenameHub LAN 18420"
```

- 不要在公共 Wi-Fi/不可信网络开启；不要直接把 18420 端口映射到公网。
- 本版本 LAN 为 HTTP 明文；如必须跨不可信网段，请使用 §7 反向代理 TLS。
- 优先绑定具体 LAN IP（而非 `0.0.0.0`），减少暴露面。
- 使用后及时在设置页或脚本关闭；关闭后确认 `netstat -ano | findstr :18420` 只剩 `127.0.0.1:18420`。

### 6.4 回滚

- 设置页“关闭局域网访问”，或 `toggle-lan-access.ps1 -Action Disable`，或删除 `<data-dir>\lan-access.json` 并以 `--host 127.0.0.1 --loopback-only` 重启。
- 应急：桌面进程设置 `RENAMEHUB_LAN_ACCESS=0`（仅当前进程）；或直接结束 `rh-hub.exe`（进程退出即释放端口）。
- 回滚不会修改安装、服务、防火墙或注册表；`lan-auth.json` 保留，下次开启仍用同一密码（删除该文件可重置凭据）。

## 7. 反向代理 TLS（可选，文档化方案）

Hub 自身不终止 TLS；在反代终止 TLS，Hub 仍以 LAN 模式运行（登录必需、无内嵌 token）：

```text
浏览器 --HTTPS--> 反向代理（证书） --HTTP--> 127.0.0.1:18420 (rh-hub LAN 模式)
```

Hub 启动参数示例：

```powershell
.\rh-hub.exe --host 0.0.0.0 --allow-lan --lan-confirm "ENABLE LAN ACCESS" `
  --tls-proxy --allowed-origin https://renamehub.example.com `
  --allowed-host renamehub.example.com --port 18420 ...
```

- `--tls-proxy`：会话 Cookie 追加 `Secure`；`client_ip` 取 `X-Forwarded-For` 首项（仅当反代覆盖该头时可信）。
- `--allowed-origin`/`--allowed-host`：允许反代域名作为 Host 与 Origin；未配置时 `--tls-proxy` 直接拒绝启动。
- 防火墙：仅允许反代端口（如 443）；**阻止**局域网直接访问 Hub 端口 18420（同机反代时仅允许 `127.0.0.1` 访问 18420）。
- Caddy 示例：

```caddy
renamehub.example.com {
    reverse_proxy 127.0.0.1:18420
}
```

- nginx 示例（保留 Host、传递 X-Forwarded-For）：

```nginx
server {
    listen 443 ssl;
    server_name renamehub.example.com;
    ssl_certificate     /etc/ssl/renamehub.crt;
    ssl_certificate_key /etc/ssl/renamehub.key;
    location / {
        proxy_pass http://127.0.0.1:18420;
        proxy_set_header Host $host;
        proxy_set_header X-Forwarded-For $remote_addr;
    }
}
```

- 注意：反代必须覆盖（而非追加）`X-Forwarded-For` 为真实客户端地址；否则限速/审计归因不可信。
- 该方案未在本机做端到端实测（无证书/反代环境）；仅验证了 `--tls-proxy` 参数校验与 Host/Origin 策略单元测试。

## 8. 测试与验证

### 8.1 单元测试（`engine/tests/test_core.cpp`）

```powershell
ctest --test-dir build -C Release -R rh_core_tests --output-on-failure
# 或直接：
.\build\bin\Release\rh_core_tests.exe --test-case="LAN*"
```

覆盖：绑定地址校验、私有/回环/单标签主机、Origin 规范化、Host/Origin 允许与拒绝（回环/LAN/具体 IP/反代）、Cookie 解析、PBKDF2 凭据落盘（无明文）、一次性文件生成与首次登录删除、错误密码/锁定/解锁、会话校验/过期/登出、审计事件与无秘密、配置读写与损坏文件失败关闭。

### 8.2 HTTP 级集成测试（`engine/tests/test_lan_access.ps1`）

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\engine\tests\test_lan_access.ps1 `
  -HubExe .\build\bin\Release\rh-hub.exe -WebRoot .\build\web
```

- 独立端口 18438/18439 + 临时 data-dir；不触碰 18420/18081；不打印/不落盘密码、token、Cookie；结束后删除临时 data-dir。
- 场景：
  - A 默认回环：token 注入、`/health` 公开、无 token 401、`X-RH-Token` 可用、错误 Host/Origin 拒绝、LAN 地址不可达、端口释放。
  - B 显式 LAN 启动：非回环监听、页面无 token、无会话 401、旧 token 被忽略、一次性凭据生成、PBKDF2 落盘、错误 Origin 登录 403、3 次失败锁定 429 + `Retry-After`、锁定期间正确密码仍拒绝、解锁后登录成功、Cookie HttpOnly/SameSite=Strict/Path、一次性文件删除、会话访问 API、错误 Origin POST/缺 Origin POST/错误 Origin GET 拒绝、同源 Origin/Referer 通过、登出失效、会话关闭 LAN、非回环监听立即消失、LAN 地址不可达、回环 token 恢复、旧会话失效、配置/控制令牌/审计断言。
  - C 运行期从回环 API 开启（错误确认短语/回环地址/非本机地址 422、返回一次性凭据、非回环监听出现、页面无 token、登录可用、`lan-control.token` 立即关闭且无需浏览器会话、会话失效、回环恢复）。
  - D 会话过期（`--session-ttl-seconds 2`）。
  - E 绑定本机具体 LAN IP（如 `192.168.5.117`）：仅该地址监听、回环不可达、页面无 token、登录可用、通过 LAN 地址 + `X-RH-Local-Control` 立即关闭并释放该地址。
  - F CLI 安全闸门：非回环无 `--allow-lan`、缺确认短语、错误短语、`--tls-cert/--tls-key`、`--tls-proxy` 无 allowed-origin、非法地址均退出 2；非本机地址绑定失败退出 1；无残留监听。

### 8.3 桌面壳冒烟（`apps/desktop/scripts/lan-access-smoke.mjs`）

```powershell
cd apps\desktop
node scripts\lan-access-smoke.mjs
```

- 隔离端口 18433 + 独立 `userData`/Hub data-dir；不触碰 18420（若 18420 正在运行则同时验证其未受影响）。
- 场景：默认回环；未确认 env 拒绝；确认 env 开启 LAN（非回环绑定成功、401、登录、Cookie API、错误 Origin/缺 CSRF 拒绝、关闭后非回环监听消失、桌面状态同步回环）；确认配置开启 LAN；跟随 Hub 持久化 opt-in；`RENAMEHUB_LAN_ACCESS=0` 覆盖配置；非本机地址绑定失败回退回环并记录 fallback。
- 证据写入 `artifacts/release/lan-access-verification/<timestamp>/`（不含密码/token/Cookie；临时 data-dir 在用例结束删除）。

### 8.4 既有测试回归

- `scripts/smoke-local-hub.ps1`：回环断言保持；`-Lan` 追加 LAN 冒烟（独立 `-LanPort`，默认 18439）。
- `apps/web/scripts/ui-*.mjs`：回环模式 token/API 行为不变，预期不回归（由 lead 在统一构建后复跑）。
- `npx vue-tsc --noEmit`（`apps/web`）：通过。

### 8.5 本轮实测结果

本轮在独立构建目录 `build/agents/lan`、独立端口（18438/18439/18433）与临时 data-dir 完成；最终结果仍以 lead 统一构建/复跑为准：

| 测试 | 命令 | 结果 |
|---|---|---|
| C++ 单测（全量） | `rh_core_tests.exe` | 38/38 用例、669/669 断言通过 |
| LAN 单测子集 | `rh_core_tests.exe --test-case="LAN*"` | 3/3 用例、114/114 断言通过 |
| HTTP 集成测试 | `powershell -File engine\tests\test_lan_access.ps1 -HubExe ... -WebRoot ...` | **134/134 检查通过**（A–F 场景，证据 `build\lan-access-test\20261230-203139\`） |
| 桌面壳 LAN 冒烟 | `node apps\desktop\scripts\lan-access-smoke.mjs` | **7/7 场景通过**（证据 `artifacts\release\lan-access-verification\20261230-121218Z\`；运行时 18420 未运行，未做“不影响既有 Hub”探测） |
| 本机 Hub 冒烟 | `powershell -File scripts\smoke-local-hub.ps1 -Port 18438 -Lan -LanPort 18439 -HubExe ... -WebRoot ...` | `SMOKE_PASS=yes`；回环断言 + LAN 断言通过（`lan_passed=true`、`lan_port_released=true`） |
| 开关脚本 | `toggle-lan-access.ps1` Status/Enable/Disable（含 `-Json`、具体 LAN IP 绑定、无 Hub 场景） | 全部通过；`-Json` 输出为纯 JSON 且不含密码；Disable 立即停非回环监听 |
| 设置页/登录页 UI（临时 Playwright 校验，未入库） | 独立脚本（`build\lan-access-test\ui-check.mjs`，Edge headless） | **18/18 检查通过**：回环无登录门禁、设置页 LAN 状态、确认短语门禁、一次性凭据弹窗、LAN 登录页无 token、错误密码提示、登录成功、HttpOnly 不可读、退出按钮、设置页关闭后回环恢复；仅有预期的 401（错误密码）与重绑定瞬间 `ERR_CONNECTION_REFUSED` 控制台噪声 |
| 既有 UI 冒烟 | `node apps\web\scripts\ui-smoke.mjs`（新构建 + 本 Hub） | `UI_SMOKE_OK`（`PAGE_ERRORS=0`） |
| 类型检查 | `cd apps\web; npx vue-tsc --noEmit` | 通过（无输出） |

说明：并行工作树中 `ui-i18n.mjs` 在 “English live preview” 步骤因预览摘要为 `3 Ready 1 Conflict`（期望 `2 Ready`）失败，属于非 LAN 的 i18n/预览条目数问题（其他 agent 正在改动工作台/i18n），与本改动无关，待 lead 统一构建后复跑确认。

## 9. 安全边界与操作建议

- 任何能登录的人都能以当前 Windows 用户权限浏览/操作本机磁盘；请仅在可信设备/网络使用 LAN 模式。
- 凭据文件与一次性文件位于用户数据目录；建议限制目录 ACL（仅当前用户）；首次登录后确认 `lan-credentials-once.txt` 已删除。
- 不要截图/复制密码到工单、日志或证据；`lan-auth.json` 只含哈希，但 `lan-credentials-once.txt` 是明文，应尽快消费。
- 锁定/会话状态在内存中：重启 Hub 会清除锁定并让所有会话失效；重启后需重新登录。
- 审计日志为本地文件，不自动轮转；长期开启时注意磁盘占用。
- 单个管理员账号（`admin`）；没有多用户/角色/密码修改界面；忘记密码按 §4.3 重置。
- `--tls-proxy` 仅在反代正确覆盖 `X-Forwarded-For` 时可信；直连时不要启用。
- 本版本没有内置 HTTPS；`--tls-cert/--tls-key` 明确失败，不会静默降级。

## 10. 未完成 / 未验证 / 已知限制

1. **无内置 HTTPS/TLS**：`--tls-cert/--tls-key` 被拒绝；LAN 为 HTTP。反向代理 TLS 方案仅文档化 + 参数/策略单测，未做真实证书/反代端到端验证。
2. 未在 Windows 10 22H2 上实测；仅在 Windows 11 26200 开发机验证。
3. 未用第二台物理主机/手机做真实远程客户端访问；测试通过本机 LAN 接口 IP（`192.168.5.117`）验证非回环绑定与访问。
4. 未在签名/打包后的 `RenameHub.exe` 上重跑 LAN 冒烟（使用开发模式 Electron + 构建的 `rh-hub.exe`）；最终打包后需复测。
5. 具体 LAN IP 绑定已由 `test_lan_access.ps1` 场景 E 与 `toggle-lan-access.ps1` 实测（含通过 LAN 地址 + 控制令牌关闭）；但未在打包后的桌面壳上验证该路径。
6. 反向代理场景（`--tls-proxy` + `--allowed-origin`/`--allowed-host`）未做真实浏览器登录端到端测试。
7. 未实现多用户、角色、密码修改 UI、会话持久化、锁定状态持久化、审计轮转。
8. 设置页新增 LAN 区域使用组件内中英双语文本（未改 `i18n.ts`，避免与 i18n 任务冲突）；完整 i18n 覆盖由 i18n 任务统一收口。
9. 桌面端 LAN 状态轮询间隔 3 秒；从脚本/外部开启或关闭后，桌面状态/页面最多约 3 秒同步（设置页操作立即生效）。
10. 关闭 LAN 后，已打开的旧页面需要重新加载才能取回回环 token（设置页/桌面自动重载；手工打开的旧标签页需手动刷新）。
11. 设置页/登录页 UI 通过临时 Playwright 脚本验证（18/18），该脚本位于 `build\lan-access-test\ui-check.mjs`、未纳入仓库测试套件；如需长期回归建议由 UI 测试任务补充 `ui-lan-*.mjs`。

## 11. 关键代码位置

- Hub 认证/会话/Origin 策略：`engine/include/renamehub/hub_auth.hpp`（header-only，未改 `engine/CMakeLists.txt`）。
- Hub 路由/运行时重绑定/CLI：`engine/src/main.cpp`。
- 桌面端开关/状态/回退/轮询：`apps/desktop/src/main.js`。
- 登录页与 LAN 门禁：`apps/web/src/App.vue`、`apps/web/src/health.ts`。
- 设置页 LAN 区域：`apps/web/src/views/SettingsView.vue`。
- 开关脚本：`scripts/toggle-lan-access.ps1`。
- 测试：`engine/tests/test_core.cpp`、`engine/tests/test_lan_access.ps1`、`apps/desktop/scripts/lan-access-smoke.mjs`、`scripts/smoke-local-hub.ps1`。
