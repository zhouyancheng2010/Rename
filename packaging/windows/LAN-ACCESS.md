# 局域网访问开关（DEP-015 / WEB-007）

| 项 | 内容 |
|---|---|
| 默认状态 | **关闭**：本机 Hub 只监听 `127.0.0.1`（`--host 127.0.0.1`） |
| 桌面端实现 | `apps/desktop/src/main.js`（读取配置/环境变量、绑定决策、拒绝与回退、状态文件、托盘状态） |
| 脚本 | `scripts/toggle-lan-access.ps1`（Status / Enable / Disable，不修改防火墙、不启停服务） |
| 冒烟测试 | `apps/desktop/scripts/lan-access-smoke.mjs`（5 个场景） |
| 当前限制 | **Hub 层尚未支持非回环绑定**：`engine/src/main.cpp` 的 `IsLoopbackHost` 只接受 `127.0.0.1`、`localhost`、`::1`，其他 `--host` 直接退出码 2。因此当前版本开启开关后，桌面端会记录警告并**回退到 127.0.0.1**，不会真正暴露局域网。 |
| 结论 | 开关已按“默认关闭、显式确认、不静默开放”实现并通过桌面层冒烟；**真正的局域网可用性（WEB-007）未完成**，需 Hub 层接线后再验证 |

> 本文件描述设计与当前实测边界，不代表局域网访问已可用或已通过验收。

## 1. 为什么必须默认关闭

本机 Hub 目前的安全模型只面向回环：

1. **会话 token 内嵌在页面 HTML 中**：`GET /` 返回的 HTML 包含 `<meta name="rh-token" content="...">`；任何能访问该端口的主机都能加载页面并拿到 token，API 鉴权（`X-RH-Token`）随之失效。
2. **没有用户登录/HTTPS**：只有每个 Hub 进程随机生成的会话 token，没有账号、口令、证书或 TLS。
3. **Origin 白名单只允许回环**：`requireAuth` 只接受 `http://127.0.0.1:<port>` 与 `http://localhost:<port>` 的 `Origin`；远程浏览器（如 `http://192.168.x.x:<port>`）的跨源请求会被 403 拒绝，功能不可用，但页面仍会泄露 token。
4. **API 具备本机文件操作能力**：列盘、浏览目录、预览、执行重命名/移动/复制/撤销、读取/写入文件属性。暴露到局域网等于把当前用户权限下的文件操作面开放给网络。

因此，单纯把 `--host` 改成 `0.0.0.0` 是不安全的，也不是“可用的局域网访问”。在 Hub 层完成认证/HTTPS/Origin 改造之前，桌面端与脚本都不得静默开放。

## 2. 实现概览

### 2.1 配置文件

桌面端读取当前 `userData` 目录下的 `lan-access.json`（默认 `%APPDATA%\RenameHub\lan-access.json`；若设置了 `RENAMEHUB_USER_DATA`，则为 `<userData>\lan-access.json`）：

```json
{
  "schema": 1,
  "enabled": true,
  "confirmed": true,
  "bindAddress": "0.0.0.0",
  "requireAuthentication": true,
  "httpsRecommended": true,
  "updatedAt": "2026-12-30T15:49:50.4434383+08:00",
  "updatedBy": "Administrator",
  "note": "Explicit LAN access opt-in. Default is OFF. ..."
}
```

- `enabled=true` 表示请求开启；`confirmed=true` 表示已明确确认；`requireAuthentication` 必须为 `true`，否则桌面端拒绝；`bindAddress` 必须是非回环 IPv4（`0.0.0.0` 或某个 LAN 地址）。
- 缺少文件、字段不全、`confirmed` 不是 `true`、`requireAuthentication` 不是 `true`、`bindAddress` 是回环或非法值：一律按关闭处理（桌面端日志写明拒绝原因）。
- 配置文件由 `toggle-lan-access.ps1` 写入；手工编辑同样受上述校验约束。

### 2.2 环境变量（优先级高于配置文件）

| 变量 | 值 | 说明 |
|---|---|---|
| `RENAMEHUB_LAN_ACCESS` | `1/true/on/yes` 或 `0/false/off/no` | 请求开启/强制关闭；`0` 可覆盖已启用的配置文件 |
| `RENAMEHUB_LAN_CONFIRM` | `1/true/on/yes` | 环境变量方式开启时必须同时提供；否则拒绝 |
| `RENAMEHUB_LAN_BIND` | 非回环 IPv4（如 `0.0.0.0`） | 请求绑定的地址 |

环境变量只对桌面端进程生效，不持久化；`RENAMEHUB_LAN_ACCESS=0` 是应急关闭开关（无需改文件）。

### 2.3 桌面端行为（`apps/desktop/src/main.js`）

- 默认：`--host 127.0.0.1`，与之前完全一致；托盘菜单新增只读状态行“局域网访问：已关闭（默认，仅 127.0.0.1）”。
- 请求开启但未确认/地址非法/未要求认证：**不传非回环 `--host`**，记录 `LAN access requested via <source> but refused (<reason>); staying on 127.0.0.1`。
- 已确认且合法：以 `--host <bindAddress>` 启动自己拉起的 Hub，并记录警告日志（无 HTTPS、token 在页面 HTML 中）；`0.0.0.0` 时桌面端仍通过 `127.0.0.1` 连接，特定 LAN 地址时通过该地址连接。
- 当前 Hub 拒绝非回环绑定（退出码 2）时：桌面端**回退到 `127.0.0.1` 再启动一次**，记录 `LAN bind on <addr> failed ...; falling back to 127.0.0.1`，把 `fallback=true` 与 `fallbackReason` 写入 `lan-access-state.json`，托盘显示“已请求但回退到 127.0.0.1”。回退只发生在“显式请求开启”时，默认路径不会尝试非回环。
- 若已有 Hub 在运行（桌面端直接 attach）：桌面端不控制其绑定地址；状态文件标记 `attached=true`、`reason=attached-existing-hub`，托盘显示“由已运行的 Hub 决定”。
- 每次启动/回退都会写 `%APPDATA%\RenameHub\lan-access-state.json`（不含 token/口令），便于验收与排障。

### 2.4 开关脚本 `scripts/toggle-lan-access.ps1`

```powershell
# 只读状态（默认；不写文件、不启停服务）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1

# 开启（必须显式 -ConfirmLanExposure；默认还需在提示中输入 ENABLE LAN ACCESS）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 `
  -Action Enable -BindAddress 0.0.0.0 -ConfirmLanExposure

# 非交互开启（自动化/受控测试；仍需 -ConfirmLanExposure）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 `
  -Action Enable -BindAddress 0.0.0.0 -ConfirmLanExposure -Force

# 关闭（删除配置文件；环境变量需另行清除）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Disable

# JSON 输出（自动化）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Status -Json
```

- 拒绝回环地址（`127.*`、`localhost`、`::1`）与非法地址；`0.0.0.0` 会额外警告“所有网卡”。
- 开启时打印风险警告：无 HTTPS、无登录、token 在 HTML、当前 Hub 仅回环、建议防火墙/反代、当前版本会回退。
- `-ConfigPath` 可指定其他配置文件（测试用；默认 `%APPDATA%\RenameHub\lan-access.json`）。
- 不修改 Windows 防火墙、不启动/停止 Hub、不写注册表。
- `Disable` 只删除默认路径下的配置文件（或显式 `-ConfigPath`），不会删除目录；若环境变量仍设置会提示清除。

## 3. 行为矩阵（桌面端）

| 配置/环境 | 结果 | 状态文件 | 日志关键字 |
|---|---|---|---|
| 无配置、无环境变量 | 回环，`--host 127.0.0.1` | `requested=false, fallback=false, effectiveHost=127.0.0.1, source=default` | `LAN access: disabled (loopback only)` |
| `RENAMEHUB_LAN_ACCESS=1`（无 CONFIRM） | 回环，不尝试非回环 | `requested=true, confirmed=false, reason=unconfirmed` | `refused (unconfirmed)` |
| 环境变量 1 + CONFIRM=1 + BIND=0.0.0.0 | 当前 Hub 拒绝 → 回退回环 | `requested=true, confirmed=true, fallback=true, effectiveHost=127.0.0.1`；`fallbackReason` 含 Hub 拒绝信息 | `LAN access ENABLED via env`、`LAN bind on 0.0.0.0 failed`、`falling back to 127.0.0.1` |
| 配置文件 enabled/confirmed/requireAuthentication + 0.0.0.0 | 同上（来源 config） | `source=config, fallback=true` | `LAN access ENABLED via config`、回退日志 |
| 配置文件开启 + `RENAMEHUB_LAN_ACCESS=0` | 强制回环 | `requested=false, source=env-disabled` | `LAN access: disabled (loopback only)` |
| 配置缺 `confirmed`/`requireAuthentication`/非法地址 | 回环并记录拒绝 | `requested=true, fallback=false, reason=unconfirmed/invalid-bind-address` | `refused (...)` |
| 已有 Hub 在运行 | attach；不改其绑定 | `attached=true, reason=attached-existing-hub` | 视请求而定 |

## 4. Hub 层待接线清单（当前未实现，必须完成后再宣称 WEB-007 通过）

1. **非回环绑定开关**：`rh-hub.exe` 增加显式参数/配置（如 `--allow-lan --host 0.0.0.0`），默认仍只允许回环；未带显式开关时对非回环 `--host` 继续拒绝（退出码 2）。绑定地址需要校验（仅 IPv4/指定网卡，拒绝多播/广播）。
2. **认证改造**：移除页面 HTML 中的 `rh-token` meta；改为真正的登录/会话（或一次性配对码 + 会话 Cookie），API 强制认证；对远程访问强制要求认证，不能依赖页面内嵌 token。
3. **HTTPS/TLS**：要么 Hub 自身支持 TLS（证书/密钥配置），要么强制要求反向代理终止 TLS 并仅监听反代地址；文档明确“无 HTTPS 不得开启 LAN”。
4. **Origin/CSRF 白名单**：`requireAuth` 的 Origin 白名单需按配置的绑定地址/反代域名动态允许，而不是只允许 `127.0.0.1`/`localhost`；拒绝 `null`/任意第三方 Origin；写操作要求 CSRF 防护。
5. **监听生命周期**：关闭开关后立即停止非回环监听（或重启回环）；启动时在日志/UI 明确提示当前绑定地址与风险；不得静默回退后仍显示“已开启”。
6. **速率限制/审计/锁定**：对登录/配对/API 做速率限制与审计；失败锁定；远程访问记录来源 IP。
7. **服务与桌面端协调**：`rh-service.exe` 拉起 Hub 时的默认参数保持回环；若支持 LAN，需通过同一配置显式传递，服务守护不得自行加 `--host 0.0.0.0`。
8. **测试**：WEB-003（默认只回环）、WEB-004（未授权/伪造 Origin 拒绝）、WEB-007（开关默认关闭、开启需认证/HTTPS、关闭立即停止监听）、真实局域网客户端访问、防火墙/反代场景；Win10 22H2 同样需测。

在完成上述改造前，本仓库中的开关只能作为**配置与启动参数层的安全闸门**：它保证默认回环、显式确认、未确认/非法配置拒绝、Hub 拒绝时回退并留痕；不能保证局域网访问安全可用。

## 5. 已验证内容（2026-12-30，Windows 11 26200 开发机）

### 5.1 `toggle-lan-access.ps1` 行为测试

| 场景 | 结果 |
|---|---|
| 默认 Status | 退出 0；`Config exists=False`、`Effective=OFF`、`effective host=127.0.0.1` |
| Enable 缺 `-ConfirmLanExposure` | 退出 2；提示默认保持 OFF |
| Enable 回环地址 `127.0.0.1` | 退出 2；提示默认已回环 |
| Enable 非法地址 | 退出 2 |
| Enable `0.0.0.0` + 确认 + `-Force`（测试配置路径） | 退出 0；写入 `lan-access.json`（含 `requireAuthentication=true`、`httpsRecommended=true`）；Status 显示请求开启 |
| 配置文件开启 + `RENAMEHUB_LAN_ACCESS=0` | Status 显示 `env-disabled`、`effectiveHost=127.0.0.1` |
| Disable | 退出 0；配置文件删除；Status 回到默认关闭 |
| 交互输入错误确认短语 | 退出 1；不写配置 |
| `-Json` 输出 | 合法 JSON，含 `effectiveHost`/`source`/`reason` |

### 5.2 桌面端冒烟 `apps/desktop/scripts/lan-access-smoke.mjs`

命令：`cd apps\desktop; node scripts\lan-access-smoke.mjs`（隔离端口 18433、独立 userData/hub 数据目录；不改 18420）。

结果：**5/5 通过**，证据 `artifacts/release/lan-access-verification/20261230-075025Z/`：

| 场景 | 结果 |
|---|---|
| `default` | PASS：回环；状态 `requested=false, source=default` |
| `unconfirmed-env` | PASS：`RENAMEHUB_LAN_ACCESS=1` 无 CONFIRM → 拒绝，保持回环 |
| `confirmed-env-fallback` | PASS：显式确认 → Hub 拒绝非回环 → 回退 127.0.0.1；状态 `fallback=true`；stderr 含 `M0 only supports loopback hosts` |
| `confirmed-config-fallback` | PASS：配置文件方式同样触发回退并留痕 |
| `env-disable-overrides-config` | PASS：`RENAMEHUB_LAN_ACCESS=0` 覆盖已启用配置 |

同时验证：回退/拒绝期间未发现非回环监听（用本机 LAN 地址探测 18433 失败）；每次退出后 18433 Hub 停止；既有 18420 Hub 未受影响；未启动桌面端窗口之外的其他进程。

### 5.3 未验证/未测

- **真实局域网访问未验证**：Hub 层尚未支持非回环绑定，无法验证远程主机访问、认证、HTTPS、Origin 白名单、关闭后停止监听。
- 未在 Windows 10 22H2 上验证。
- 未测试防火墙弹窗/入站规则（本实现不会真正绑定非回环）。
- 未测试特定 LAN 地址（如 `192.168.1.10`）绑定；当前 Hub 同样拒绝，桌面端会回退。代码路径已实现（连接地址随绑定地址切换），待 Hub 支持后验证。
- 未在打包后的 `RenameHub.exe` 上重跑 LAN 冒烟（当前测试使用开发模式 Electron + `build\bin\Release\rh-hub.exe`；打包后的 `main.js` 随安装包/便携包发布，需重新打包后复测）。

## 6. 启用 / 关闭 / 回滚步骤

```powershell
# 启用（当前版本仅写入配置；桌面端启动时会回退并记录）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Enable -BindAddress 0.0.0.0 -ConfirmLanExposure

# 重启桌面端后查看状态与日志
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1
Get-Content "$env:APPDATA\RenameHub\logs\desktop.log" -Tail 20
Get-Content "$env:APPDATA\RenameHub\lan-access-state.json"

# 关闭（立即恢复默认；重启桌面端生效）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\toggle-lan-access.ps1 -Action Disable

# 应急：仅对当前桌面进程禁用（环境变量优先级最高）
$env:RENAMEHUB_LAN_ACCESS = '0'
```

- 关闭后请确认 `netstat -ano | findstr :18420` 只显示 `127.0.0.1:18420`。
- 若未来 Hub 支持非回环：启用前必须完成第 4 节认证/HTTPS/Origin 改造；建议仅绑定具体 LAN 地址而非 `0.0.0.0`，并用防火墙限制来源网段、前置 TLS 反代。
- 回滚：删除 `lan-access.json` 或 `Disable`；重启桌面端；不会修改安装、服务或防火墙。

## 7. 限制与未测项（不写成通过）

- WEB-007 的“开启需认证/HTTPS、关闭立即停止监听”尚未完成（Hub 层待接线）。
- 当前开关是“安全闸门 + 配置/启动参数层实现”，不是完整局域网功能。
- 未验证真实远程客户端；未验证 HTTPS/反代；未验证 Win10；未在签名包/打包产物上验证。
- 证据为本地开发证据，不构成 AcceptanceHub 验收或签字。
