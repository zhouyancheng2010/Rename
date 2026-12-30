# RenameHub — 企业级文件重命名与整理平台

> 工作名 **RenameHub**（正式品牌待定）。  
> AcceptanceHub 项目：`RENAME`（外部开发角色：`dev`）。

## 当前状态

| 项 | 状态 |
|---|---|
| 阶段 | M0 进行中 |
| 日期 | 2026-12-29 |
| 代码 | C++ 引擎/本机 Hub、Go 控制台（会话/审计/用户管理）、Vue 3 + Element Plus 工作台（金舟式左侧工具导航 + 右侧属性面板，含文件/文件夹/混合重命名、时间属性、提取、新建文件夹）、Electron 桌面壳、Windows 服务守护与资源管理器右键组件、五种交付形态（Docker/Web、MSI、NSIS、单文件便携、ZIP 便携）均已构建并完成本机验证；安装包对服务/右键的集成、性能基线、AcceptanceHub 候选待做 |
| 验收平台 | 已注册 dev 账号并确认 `RENAME` 项目成员；项目当前无候选、无工单 |
| 大型目录基准 | `H:` 为本地 NTFS 机械盘，卷容量 927.73 GB，已用约 798.8 GB；仅作只读性能参照 |

## 已确认口径

- 前端：Electron 壳 + Vue 3 + TypeScript + Element Plus；Web 与桌面共用一套 SPA。
- 文件执行引擎：C++20，独立进程，不把文件操作放进 Electron/Node。
- 中央控制面：Go，编译为自包含可执行文件；普通用户电脑不需要安装 Go、Java、.NET、Node 或 Python 环境。
- 交付形态共 5 种：Docker/Web、MSI、NSIS、单文件便携、ZIP 便携。
- 本机 Web：由本机 C++ Hub 提供本地服务，浏览器可列出并操作任意当前用户有权限的本地磁盘；默认只监听 `127.0.0.1`。
- 远程/集团 Web：中央 Go 服务处理容器挂载目录，或通过已授权 Agent 处理端点目录；跨机器 Web 不能直接读取另一台电脑的本地磁盘。
- 资源管理器右键：先做经典 Windows 菜单；Windows 11 一级菜单的 MSIX/稀疏包作为后续增强。
- 操作系统：Windows 10 22H2 x64 与 Windows 11 x64 纳入 V1.0（Win10 22H2 需 ESU/风险确认）；Windows 7/8/8.1/XP 不支持，不另立传统客户端。
- 性能：支持 500GB 以上大型目录，界面不冻结；500GB 是容量，扫描/预览瓶颈还取决于文件数量、目录深度和介质类型。
- 安全默认：预览与执行使用同一 C++ 规则引擎；默认不覆盖、不删除；批量操作不承诺整批原子回滚，提供逐项日志与事务日志。

## 基线文档

| 文档 | 内容 |
|---|---|
| [01-产品需求说明书_PRD_V1.0.md](docs/01-产品需求说明书_PRD_V1.0.md) | 用户、场景、范围、五形态、性能与非功能需求 |
| [02-功能覆盖矩阵_V1.0.csv](docs/02-功能覆盖矩阵_V1.0.csv) | 参考产品逐项能力对照与建议版本归属 |
| [03-技术架构与关键决策_V1.0.md](docs/03-技术架构与关键决策_V1.0.md) | C++/Go/Electron 分层、进程、协议、安全与打包 |
| [04-M0验证计划_V1.0.md](docs/04-M0验证计划_V1.0.md) | 五形态安装、右键、服务、守护与性能基线 |
| [05-AcceptanceHub接入与证据规范_V1.0.md](docs/05-AcceptanceHub接入与证据规范_V1.0.md) | 项目管理、候选命名、证据与验收约束 |
| [外部项目AI使用指引_V1.0.md](docs/外部项目AI使用指引_V1.0.md) | 平台方指定的项目管理与验收指引 |

## 目录规划

```text
apps/       Electron 桌面壳与共享前端资源
engine/     C++20 规则引擎、文件事务、Windows/Linux 适配
services/   Go 中央控制面与本地 Web/Hub 接口
packaging/  MSI、NSIS、单文件、ZIP、Docker 打包
tests/      单元、集成、契约、安装与服务验证
scripts/    构建、打包、证据与基准脚本
docs/       需求、架构、验收与参考文档
```

M0 当前已实现的最小切片：

- C++20 规则引擎：支持 19 类规则——去除前缀、去除后缀、去除首尾空白、查找替换、正则替换、添加前缀、添加后缀、大小写转换、序号编号（数字/字母/随机字符/时间/UUID，可仅用编号；新增随机种子、随机长度、按父目录重置计数）、日期前缀/后缀、模板命名、按分隔符拆分重组、父目录命名、导入名称表、按旧名映射（`旧名=>新名`）、按位置删除、简繁体转换、中文转拼音（全拼/首字母）、修改扩展名；模板变量新增 `{ancestor}`、`{depth}`、`{relpath}`、`{counter}`、`{uuid}` 及 `{meta:...}`（含 `title/author/subject/created/modified/taken/make/model/width/height/artist/album/track/year/duration/codec/frame_rate/font_family/font_subfamily/font_full_name/gps/gps_latitude/gps_longitude`，支持 `|默认值` 与 `:日期格式`）；支持通配符包含/排除、扩展名、大小、修改时间、只读/隐藏、名称正则包含/排除多维筛选；规则按流水线顺序执行，可组合、可排序、可停用；文件和文件夹可混合处理，文件夹按整体名称参与规则。
- 元数据读取：PDF Info 字典、Office OOXML `docProps/core.xml`（经系统 `tar.exe` 解包）、图片 EXIF/GPS + XMP/IPTC + Windows Shell 属性、MP3 ID3v2/v1 与时长、FLAC/OGG Vorbis/Opus 标签与时长、MP4/M4V/MOV（含 iTunes 标签）与 MKV/WebM 技术标签、TTF/OTF/TTC 字体名称、离线 GPS 城市反查；新增模板变量字段 `description/keywords/copyright/gps_city/gps_region/gps_country`；损坏/不支持文件安全返回空字段。
- 计划器：文件身份快照、绝对路径/文件名校验、目标已存在冲突、重复目标拦截；支持“覆盖原文件 / 移动至 / 另存至”三种保存方式，另存/移动目标目录校验、文件夹不允许移入自身；冲突策略支持默认失败 / 跳过 / 自动加序号 / 备份后替换；预览中可逐项手动修改新名称并重新校验。
- 执行：C++ 直接重命名、默认不覆盖、逐项状态、SQLite 事务/任务历史、撤销；移动支持跨卷（先复制后删源，失败回滚），另存撤销只删除副本并校验副本未被修改；文件夹递归复制并保留修改时间；备份后替换会把原目标备份到数据目录 `backups/<任务号>`，撤销时恢复；复制可选 SHA-256 校验（不一致删除副本并报错）；时间属性支持创建/访问/修改时间与只读/隐藏属性；批量新建支持空文件夹与空文件；Hub 启动时把上次中断的 `running` 任务安全收尾（未完成项标记 `interrupted`），执行/撤销用跨进程互斥锁串行化。**任务队列/控制**：异步执行、暂停/继续/取消/重试、优先级、幂等键、最大尝试次数自动重试、失败/取消项重试、活动任务保护；旧 `jobs.db` 自动迁移（新增队列列与索引）。**Windows 文件语义**：长路径（`\\?\`）、Unicode/中文/emoji、仅大小写改名（规划、执行与撤销端到端）、junction/symlink 防护、ADS/ACL 复制保留或降级报告、只读/锁文件、保留名/大小写冲突校验；正则长度/复杂度/超时保护；扩展拉丁大小写。
- 本机 Hub：回环 HTTP、本机会话 token、健康检查、盘符/目录浏览、路径类型查询、递归扫描、预览/执行/撤销 API、任务队列与控制 API（`POST /api/v1/jobs/{id}/pause|resume|cancel|retry|priority`、`/jobs/queue`、`/jobs?state=&priority=`）、时间与文件属性读写、名称提取导出 CSV/TXT/XLSX（`POST /api/v1/extract`，默认 CSV）、批量新建文件夹/空文件 API、收集最新版本 `POST /api/v1/collect/preview|apply`。
- 自动化：`engine/src/automation.cpp` + `automation_runtime.cpp` 提供 interval/cron 调度、目录快照 diff/防抖、防循环、Webhook 签名与重试、事件/站内通知记录、JSON 持久化；Hub 启动时按配置自动运行，API `/api/v1/automation/status|config|start|stop|run|events|watches/{id}/pause|resume`；工作台“自动化”页管理定时任务/目录监视/Webhook/事件。自动触发的任务进入同一队列，可在任务记录查看、暂停、取消、重试、撤销。
- 收集/展平内核与界面：`engine/src/collector.cpp` 按正则分组收集最新版本、展平/保留相对路径、冲突规划；GUI 已提供“收集最新版本”“展平整理”“批量移动/复制”三页。
- Vue 3 + Element Plus 工作台（参照金舟布局）：顶部标题栏 + 左侧工具导航（文件重命名、文件夹重命名、文件+文件夹、文件时间属性、文件夹时间属性、提取文件名称、提取文件夹名称、批量新建文件夹、收集最新版本、展平整理、批量移动/复制、任务记录、设置）+ 中间批量列表/空状态拖放区 + 右侧属性面板 + 底部状态栏；列表支持排序（手动/名称/自然顺序/修改时间/大小）与抽样（仅前 N 项），排序/抽样同步作用于实时预览、执行与提取；文件重命名面板含 模板/自定义/插入/替换/删除/清理/导入 七个页签，场景模板已内置在“模板”页签；面板固定显示“当前规则”（来源：模板「xxx」/手动设置，含条数与规则明细，支持上移/下移/停用/启用），套用模板=把模板的规则一次性填入当前规则并实时预览，到其他页签修改设置会改为手动规则（模板取消，不叠加）；编号设置（数字/字母/随机/时间/UUID、随机种子、按父目录重置）、大小写、简繁体、拼音、扩展名、按分隔符拆分重组、高级筛选（扩展名/大小/修改时间/只读/隐藏/名称正则）；“包含子文件夹”开关配合 Hub 递归扫描；底部“保存方式”支持覆盖原文件/移动至/另存至（可校验 SHA-256），“冲突处理”支持默认失败/跳过/自动加序号/备份后替换；**预览不再弹出独立对话框**：列表实时显示 原名称/新名称/状态/说明，可直接在“新名称”列编辑单项并重新校验，顶部实时摘要与执行规则/来源；执行前仅弹出轻量确认框，执行后可撤销；文件+文件夹模块可把文件和文件夹改成同一名称（如 `001-报告.pdf` 与 `001-报告` → `报告.pdf` 与 `报告`）；导入支持 CSV/TXT/XLSX/JSON（单列按顺序、两列按旧名映射）；提取支持 CSV/TXT/XLSX；支持资源管理器带入选择、拖拽添加、任务记录（含清空记录）；设置页含本机服务状态/刷新、中英文切换（壳层/导航/设置页）、主题、数据/日志目录与诊断；桌面端通过 Electron 原生对话框、浏览器端通过本机 Hub 的 `--pick` 子进程打开真正的 Windows 资源管理器文件/文件夹选择框；默认浅色、蓝色强调色（`#2563eb`/深色 `#60a5fa`），顶栏可切换浅色/深色/中英文。
- Electron 桌面壳：单实例、系统托盘、无边框菜单栏、自动连接或启动本机 Hub；关闭窗口默认最小化到托盘。
- 局域网访问开关（默认关闭）：桌面端/`scripts/toggle-lan-access.ps1` 需显式确认且要求认证；当前 Hub 层仅接受回环，非回环绑定会拒绝并回退 `127.0.0.1`（WEB-007 完整局域网/HTTPS 尚未接线，详见 `packaging/windows/LAN-ACCESS.md`）。
- 资源管理器右键：`RenameHubShellExt.dll`（`IExplorerCommand`）注册“使用 RenameHub 重命名”，多选/文件夹/驱动器路径写入选择文件并启动桌面端，工作台自动带入选择；`--selection-file` 同时支持第二实例转发。0.1.0 已修复 COM 引用计数缺陷（旧版会在首次卸载后使计数变负，下一次加载返回悬空工厂指针并导致 Windows 11 25H2 Explorer 崩溃）；修复后生命周期回归测试通过，安装包默认注册经典右键（HKLM，per-machine），也可用 `scripts/renamehub-service.ps1 -Action UnregisterContextMenu` 关闭并清理。
- Windows 服务：`rh-service.exe` 注册 `RenameHubAgent`（延迟自动启动、LocalSystem、失败重启），持续探测 `127.0.0.1:18420`，异常时以当前登录用户身份拉起本机 Hub；支持 `install/uninstall/status`。
- 任务 API：`GET /api/v1/jobs/{id}` 返回逐项结果与新旧文件名，任务记录页可查看详情并撤销。
- Go 控制台：PostgreSQL、健康检查、管理员登录/会话、`/auth/me`、退出登录；账号存储在 PostgreSQL `users` 表，口令仅保存 bcrypt 哈希（不可逆）；管理台包含概览、会话管理、审计日志（搜索/事件筛选/CSV 导出）、用户（新建账号/重置口令）、系统信息、Agent 管理；支持 RBAC（admin/operator/auditor）、登录失败锁定（`RH_LOGIN_MAX_FAILURES`/`RH_LOGIN_LOCK_MINUTES`）、审计哈希链（`GET /api/v1/audit/verify`，追加式触发器）、Agent 注册码/令牌/心跳/吊销（`RH_AGENT_REGISTRATION_TTL_HOURS`）；可选自助注册（`RH_ALLOW_SELF_REGISTRATION=1`，新账号固定为 operator）；忘记口令只能重置：管理员在“用户”页重置（旧会话立即失效），唯一管理员可在服务器运行 `rh-server -reset-password <账号> -new-password <新口令>`（或设置 `RH_NEW_PASSWORD`）。**企业能力**：组织/成员/项目隔离、用户路径范围（scope）及 Agent/任务强制校验、审批与四眼（计划哈希绑定、一次性消费）、离线许可证（HMAC/Ed25519 验签与功能位）、规则/模板中心库与版本历史、报表 CSV/JSON 导出、备份/校验/下载与保留策略、任务队列/优先级/重试/取消与 Agent 领取/回执、TOTP MFA（二步登录）、身份提供方配置（OIDC/SAML/LDAP 仅配置与状态，登录流程未实现）、审计事件扩展；控制台新增组织、审批、许可证、规则/模板、任务、报表、备份与保留页面（admin/operator/auditor 可见性与只读控制）；接口与浏览器测试通过。
- 验证：C++ CTest 8 个目标（core/rules_v2/metadata_v2/collector/automation/automation_runtime/safety/shell_ext_lifecycle）全部通过；Go 单元+PostgreSQL 集成测试（含企业集成）通过；UI 测试（audit/rules/mixed/advanced/rule-order/edit/picker/live-preview/selection/smoke/automation/virtual-list/rule-drag/i18n/drag-fallback、control-plane-ui、企业控制台页面冒烟、collect/flatten/move-copy 冒烟）通过；性能基准见 `artifacts/bench/`；安装/卸载与打包 E2E 见下文。

仍属于 V1.0 已知边界/缺口（详见 `artifacts/release/V1.0-gap-list.md` 与 `M0-D11-known-issues.md`）：OIDC/SAML 登录跳转回调、LDAP bind 登录与 SSO 账号映射未实现（仅有身份提供方配置/状态）；MFA 恢复码/WebAuthn 未做；备份无自动恢复（生成/校验/下载/保留清理）；许可证席位/端点仅展示未强制计数；500GB+ 全量执行/百万条目/全盘无界遍历未实测；Win10 22H2 未实测；暂停/取消仅在项边界生效；自动化无邮件/IM 通知通道；JS 沙箱、AI 规则助手、Win11 一级右键菜单、完整局域网/HTTPS 访问、代码签名/法务许可证复核未完成；重复文件查找/哈希校验/批量删除/压缩/内容替换等金舟类扩展未在矩阵内。资源管理器右键已修复 COM 引用计数缺陷并通过生命周期/注册/调用验证；360 等安全软件可能拦截安装包/服务/更新 exe（`MSI 1603` 的已确认原因之一），安装前请退出主动防御或加信任区。

### VS Code 一键构建与启动

打开项目后：

- `Ctrl+Shift+B`：运行默认构建任务 **RenameHub: 一键构建全部（前端 + C++ + Go）**。
- `F5` / 左侧“运行和调试”：默认选择第一项 **RenameHub: 一键启动（推荐）**。它会自动启动 C++ Local Hub 并用 Edge 打开工作台，不需要 Docker，也不需要手动启动后端。
  - 只有需要 Go 控制面和 PostgreSQL 时，才选 **RenameHub: 一键启动（含 Go 控制面 + PostgreSQL）**（需要 Docker Desktop）。
  - 需要桌面壳时选 **RenameHub: 启动 Electron 桌面端**。
  - 需要调试 C++ 测试时选 **RenameHub: 调试 C++ 单元测试**。
  - 下拉里的 `Node.js...`、`Python Debugger...`、`CMake 调试程序...` 是 VS Code 内置项，不是本项目的配置，不用选。
- `Ctrl+Shift+P` → `Tasks: Run Task`：
  - **RenameHub: 一键启动全部（前端 + C++ + Go + PostgreSQL）**：需要 Docker Desktop；启动本机 Vue 工作台、Go 控制面和 Docker PostgreSQL，并打开浏览器。
  - **RenameHub: 仅启动本机 Web（前端 + C++ 后端）**：不需要 Docker，只启动 Vue 工作台和 C++ Hub。
  - **RenameHub: 启动桌面端（Electron）**：启动 Electron 桌面壳；本机 Hub 已在运行时直接连接，否则自行启动。
  - **RenameHub: 启动 Vite 开发服务（调试）**：高级选项，启动 Vite 热更新开发服务器，适合改前端时使用；脚本为 `scripts/dev-web.ps1`。
  - **RenameHub: 停止全部**：停止本机进程和项目 PostgreSQL 容器。

脚本位置：

- `scripts/build-all.ps1`
- `scripts/start-all.ps1`
- `scripts/dev-web.ps1`
- `scripts/build-cpp.ps1`
- `scripts/start-desktop.ps1`
- `scripts/build-docker-bundle.ps1`
- `scripts/build-windows-packages.ps1`
- `scripts/stage-windows-app.ps1`
- `scripts/stop-all.ps1`

启动脚本在缺少构建产物时会自动调用一次构建。启动后的默认地址：

- 本机工作台：`http://127.0.0.1:18420/`
- 页面：文件重命名 `#/files`、文件夹重命名 `#/folders`、文件+文件夹 `#/mixed`、文件时间属性 `#/time/files`、文件夹时间属性 `#/time/folders`、提取文件名称 `#/extract/files`、提取文件夹名称 `#/extract/folders`、批量新建文件夹 `#/mkdir`、收集最新版本 `#/collect`、展平整理 `#/flatten`、批量移动/复制 `#/move-copy`、任务记录 `#/jobs`、设置 `#/settings`（场景模板在文件重命名右侧“模板”页签；旧链接 `#/templates` 会自动跳到该页签）
- Go 控制面：`http://127.0.0.1:18081/`（账号信息在本地生成的 `.env` 中；本机已按用户要求设置短账号/短口令，详见 `.env`，不写入仓库）

`.env` 由启动脚本在首次运行时生成，已被 Git 忽略，不进入仓库、日志或证据。当前开发机镜像源不可直连 Docker Hub 时，可在 `.env` 中设置 `RH_POSTGRES_IMAGE` 等镜像变量。

### Docker/Web 单 tar + Compose（群晖 Container Manager）

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build-docker-bundle.ps1
```

产物在 `artifacts/docker-synology/renamehub-docker-<版本>/`：

- `renamehub-images-<版本>.tar`：单 tar 镜像包，含 `renamehub-control-plane:<版本>` 与 `renamehub-postgres:16-alpine`；
- `docker-compose.yml`：群晖项目面板使用的编排文件，已写入本次随机生成的数据库/管理员口令；
- `DEPLOY-NOTES.txt`：导入镜像、创建项目、访问地址与登录口令；
- `SHA256SUMS.txt`：SHA256 校验和。

群晖部署步骤见 [packaging/docker/README.md](packaging/docker/README.md)。M0 阶段的 Docker/Web 形态是 Go 中央控制面（健康检查、登录、会话 API、PostgreSQL、M0 控制台页面）；完整文件重命名工作台由 Windows 本机 Web / Electron 形态提供，中央 Web 的文件执行能力待后续接入 Agent。

已在本机 Docker 上验证镜像导入、Compose 启动、健康检查与管理员登录；并已部署到群晖 DS923+ 的 Container Manager 项目 `renamehub`（访问端口 `18081`，管理员 `admin`，口令见群晖 `/volume1/docker/renamehub/DEPLOY-NOTES.txt`）。

### Windows 打包（MSI / NSIS / 单文件便携 / ZIP 便携）

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build-windows-packages.ps1
```

产物在 `artifacts/win/`：`RenameHub-<版本>-setup.exe`（NSIS 安装包）、`RenameHub-<版本>-portable.exe`（单文件便携）、`RenameHub-<版本>.msi`（MSI）、`RenameHub-<版本>-win-x64-portable.zip`（ZIP 便携）和 `SHA256SUMS.txt`。安装包为 per-machine（需管理员），默认安装到 `D:\Program Files\RenameHub`（D: 不存在时 NSIS 回退 `%ProgramFiles%`；MSI 可用 `INSTALLFOLDER` 覆盖），自动注册 `RenameHubAgent` 服务、AppPath 与经典资源管理器右键（HKLM），卸载时清理服务/右键；可用 `scripts/renamehub-service.ps1 -Action UnregisterContextMenu` 关闭并清理。便携版同样可按需注册/清理。旧 per-user 版本（`%LOCALAPPDATA%\Programs\RenameHub`）不会被自动迁移，建议先卸载旧包。详细说明见 [packaging/windows/README.md](packaging/windows/README.md)。

已验证：NSIS 安装/卸载、MSI 安装/卸载、单文件便携解压与启动、ZIP 解压后启动；打包应用均通过 `apps/desktop/scripts/e2e-packaged.mjs`（`app.isPackaged=true`、内置 Hub 自启动与退出、页面无报错）。经典右键扩展（修复后）已在 Windows 11 25H2 上验证：Explorer 可加载 `RenameHubShellExt.dll`、枚举出“使用 RenameHub 重命名”、通过 `FolderItem.InvokeVerb` 正确转发所选路径，连续打开目录未产生崩溃事件。安装包需在管理员终端执行；安装/卸载后请核对服务 `RenameHubAgent`、右键注册表与进程。

### 手工构建与验证

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel 4
ctest --test-dir build -C Release --output-on-failure
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\smoke-local-hub.ps1
```

烟测证据写入 `artifacts/smoke-local-hub/<时间戳>/`。本机 Go 安装在 D 盘，构建缓存已指向 D 盘，避免继续占用 C 盘。

前端与桌面端验证：

```powershell
# 浏览器界面冒烟与截图（需要本机 Hub 运行）
node apps\web\scripts\ui-smoke.mjs http://127.0.0.1:18420 D:\ProgramData\RenameHub\demo artifacts\ui

# 布局与溢出审计（1600/1366/1120 三档视口）
node apps\web\scripts\ui-audit.mjs http://127.0.0.1:18420 D:\ProgramData\RenameHub\demo

# 实时预览专项（无预览弹窗、内联改名、冲突阻断、执行/撤销、蓝主题、三档视口）
node apps\web\scripts\ui-live-preview.mjs http://127.0.0.1:18420 D:\ProgramData\RenameHub\demo artifacts\ui

# 规则引擎 API 冒烟（19 类规则、日期/模板、通配符筛选、组合执行、逐项详情、撤销）
node scripts\rule-smoke.mjs http://127.0.0.1:18420

# 规则/混合/高级功能/规则排序/逐项编辑 UI 测试
node apps\web\scripts\ui-rules.mjs http://127.0.0.1:18420 artifacts\ui
node apps\web\scripts\ui-mixed.mjs http://127.0.0.1:18420 artifacts\ui
node apps\web\scripts\ui-advanced.mjs http://127.0.0.1:18420 build\advanced-test artifacts\ui
node apps\web\scripts\ui-rule-order.mjs http://127.0.0.1:18420
node apps\web\scripts\ui-edit.mjs http://127.0.0.1:18420
node apps\web\scripts\ui-selection.mjs http://127.0.0.1:18420 artifacts\ui
node apps\web\scripts\ui-picker.mjs http://127.0.0.1:18420
node apps\web\scripts\ui-smoke.mjs http://127.0.0.1:18420 D:\ProgramData\RenameHub\demo artifacts\ui

# 性能基准（H: 只读采样 + 合成目录执行；不写入 H:）
$env:RENAME_BENCH_ROOT = 'H:\'
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\bench-large-dir.ps1 -Quick

# CLI（不依赖运行中的 Hub）
build\bin\Release\rh-hub.exe --cli preview --path D:\data\a.pdf --rules-file rules.json --json
build\bin\Release\rh-hub.exe --cli apply --path D:\data\a.pdf --rules-file rules.json --json
build\bin\Release\rh-hub.exe --cli list --limit 20 --json
build\bin\Release\rh-hub.exe --cli undo --job <任务号> --json
build\bin\Release\rh-hub.exe --cli status --json

# Go 控制面登录页与控制台界面测试
node apps\web\scripts\control-plane-ui.mjs http://127.0.0.1:18081

# Electron 桌面端：连接已有 Hub / 自行启动 Hub
cd apps\desktop
node scripts\e2e.mjs attach
node scripts\e2e.mjs spawn
```

## M0 目标摘要

1. 证明 5 种交付形态可以安装、启动、停止、升级/卸载（Docker 为健康检查与重启）。
2. 证明经典右键菜单、Windows 服务开机自启、进程守护、本机 Web 访问本地磁盘。
3. 用最小规则切片（如去除序号前缀、按父目录命名）证明 C++ 引擎、预览、执行与撤销闭环。
4. 按 `H:` 只读扫描建立 500GB+ 大目录性能基线；执行类测试使用独立测试卷或合成数据。
5. 以 `0.1.0` 形成首个可测候选，提交 SHA256 清单和证据。

## 开发约束

详见 [AGENTS.md](AGENTS.md)。核心约束：不得把生产数据当测试数据；不得在证据中写入口令、token 或邀请码；验收最终由平台 `qs/admin` 判定，dev 不自行签字。
