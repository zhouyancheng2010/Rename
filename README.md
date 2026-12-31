# RenameHub — 企业级文件重命名与整理平台

> 工作名 **RenameHub**（正式品牌待定）。  
> AcceptanceHub 项目：`RENAME`（外部开发角色：`dev`）。
> 源码仓库：<https://github.com/zhouyancheng2010/Rename>（MIT License）；发布包：<https://github.com/zhouyancheng2010/Rename/releases/tag/v0.1.0>。

## 当前状态

| 项 | 状态 |
|---|---|
| 阶段 | 第 3 轮已集成；**V1.0 仍未达标**（V1.0 必须项 70：完整 56 / 部分 14；按 `docs/01` §4.3，未达完整 14 项记录为未达标）；剩余项以环境/证据类与少量边界能力为主，详见覆盖矩阵与缺口清单 |
| 日期 | 2026-12-30 第 1/2 轮、2026-12-31 第 3 轮与最终验证 |
| 代码 | C++ 引擎/本机 Hub、Go 控制台、Vue 3 + Element Plus 工作台、Electron 桌面壳、Windows 服务、经典右键、五种交付形态均已构建；第 1 轮（`2b278be`）新增任务队列/暂停/继续/取消/重试/优先级、自动化运行时/Webhook/UI、安全语义、高级元数据、企业能力、虚拟列表/拖拽/i18n、Docker 加固/LAN 开关；第 2 轮（`e865951`/`5f6a1f7`）新增 OIDC/SAML/LDAP 登录、MFA 恢复码/强制策略/密钥加密、备份恢复与保留清理、许可证席位强制、组织安全删除、受限脚本沙箱与本地 AI 规则助手、Win11 稀疏 MSIX 现代菜单、完整 LAN 访问、性能优化、i18n 收尾与发布运维脚本；第 3 轮新增规则指定位置插入/命名捕获组/日期来源/导入诊断、深度与排除目录筛选/受保护路径警告、交换名/链式改名/备份与撤销失败注入/真实 SMB/并发/跨卷/哈希校验测试、HEIC/AVIF/加密 PDF/Office core+app 元数据、WebAuthn 注册与断言、Agent mTLS/时钟偏差/断线重连、设置页服务启停/重启/修复与布局优化、控制台与工作台完整中英切换、后端分页预览/紧凑控制响应、可复跑跨版本升级脚本。**当前安装为 NSIS 0.1.0 于 `D:\Program Files\RenameHub`，`RenameHubAgent` 服务 Running，Hub `18420` 健康；控制面 `18081` 为本机开发实例**；**最终候选仍需平台建单/上传/复核/签字（dev 不自行 verify/close/sign）** |
| 验收平台 | 已用管理员账号创建工单 **`WO-RENAME-0001`**（项目 `RENAME`，assignee=dev，open）；截至 2026-12-31 08:25 候选 0、工单 1、门禁 3/7；候选 `C-RENAME-001` 待最终构建后登记 |
| 大型目录基准 | `H:` 为本地 NTFS 机械盘，卷容量 927.73 GB，已用约 798.8 GB；仅作只读性能参照 |

## 已确认口径

- 前端：Electron 壳 + Vue 3 + TypeScript + Element Plus；Web 与桌面共用一套 SPA。
- 文件执行引擎：C++20，独立进程，不把文件操作放进 Electron/Node。
- 中央控制面：Go，编译为自包含可执行文件；普通用户电脑不需要安装 Go、Java、.NET、Node 或 Python 环境。
- 交付形态共 5 种：Docker/Web、MSI、NSIS、单文件便携、ZIP 便携。
- 本机 Web：由本机 C++ Hub 提供本地服务，浏览器可列出并操作任意当前用户有权限的本地磁盘；默认只监听 `127.0.0.1`。
- 远程/集团 Web：中央 Go 服务处理容器挂载目录，或通过已授权 Agent 处理端点目录；跨机器 Web 不能直接读取另一台电脑的本地磁盘。
- 资源管理器右键：经典 Windows 菜单默认注册；Windows 11 一级菜单的稀疏 MSIX 方案已实现并经测试，安装器默认不自动启用（需受信任签名证书）。
- 操作系统：Windows 10 22H2 x64 与 Windows 11 x64 纳入 V1.0（Win10 22H2 需 ESU/风险确认）；Windows 7/8/8.1/XP 不支持，不另立传统客户端。
- 许可证：项目代码采用 **MIT License**（仓库根 `LICENSE`）；第三方依赖许可证见 `THIRD_PARTY_LICENSES.md`（仍需法务复核）。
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
- 局域网访问（默认关闭）：桌面端/设置页/`scripts/toggle-lan-access.ps1` 需显式确认 + 生成一次性凭据；Hub 支持非回环绑定、Cookie 会话登录、Origin/CSRF、IP 锁定与审计；无内置 TLS，局域网为 HTTP（需反向代理终止 TLS，反代方案未端到端实测），详见 `packaging/windows/LAN-ACCESS.md`。
- 资源管理器右键：`RenameHubShellExt.dll`（`IExplorerCommand`）注册“使用 RenameHub 重命名”，多选/文件夹/驱动器路径写入选择文件并启动桌面端，工作台自动带入选择；`--selection-file` 同时支持第二实例转发。0.1.0 已修复 COM 引用计数缺陷（旧版会在首次卸载后使计数变负，下一次加载返回悬空工厂指针并导致 Windows 11 25H2 Explorer 崩溃）；修复后生命周期回归测试通过，安装包默认注册经典右键（HKLM，per-machine），也可用 `scripts/renamehub-service.ps1 -Action UnregisterContextMenu` 关闭并清理。
- Windows 服务：`rh-service.exe` 注册 `RenameHubAgent`（延迟自动启动、LocalSystem、失败重启），持续探测 `127.0.0.1:18420`，异常时以当前登录用户身份拉起本机 Hub；支持 `install/uninstall/status`。
- 任务 API：`GET /api/v1/jobs/{id}` 返回逐项结果与新旧文件名，任务记录页可查看详情并撤销。
- Go 控制台：PostgreSQL、健康检查、管理员登录/会话、`/auth/me`、退出登录；账号存储在 PostgreSQL `users` 表，口令仅保存 bcrypt 哈希（不可逆）；管理台包含概览、会话管理、审计日志（搜索/事件筛选/CSV 导出）、用户（新建账号/重置口令）、系统信息、Agent 管理；支持 RBAC（admin/operator/auditor）、登录失败锁定（`RH_LOGIN_MAX_FAILURES`/`RH_LOGIN_LOCK_MINUTES`）、审计哈希链（`GET /api/v1/audit/verify`，追加式触发器）、Agent 注册码/令牌/心跳/吊销（`RH_AGENT_REGISTRATION_TTL_HOURS`）；可选自助注册（`RH_ALLOW_SELF_REGISTRATION=1`，新账号固定为 operator）；忘记口令只能重置：管理员在“用户”页重置（旧会话立即失效），唯一管理员可在服务器运行 `rh-server -reset-password <账号> -new-password <新口令>`（或设置 `RH_NEW_PASSWORD`）。**企业能力**：组织/成员/项目隔离、用户路径范围（scope）及 Agent/任务强制校验、审批与四眼（计划哈希绑定、一次性消费）、离线许可证（HMAC/Ed25519 验签与功能位）、规则/模板中心库与版本历史、报表 CSV/JSON 导出、备份/校验/下载与保留策略、任务队列/优先级/重试/取消与 Agent 领取/回执、TOTP MFA（二步登录）、身份提供方配置（OIDC/SAML/LDAP 仅配置与状态，登录流程未实现）、审计事件扩展；控制台新增组织、审批、许可证、规则/模板、任务、报表、备份与保留页面（admin/operator/auditor 可见性与只读控制）；接口与浏览器测试通过。
- **第 2 轮增量（2026-12-30 晚）**：**OIDC/SAML/LDAP 登录**（OIDC PKCE+JWKS 验签、SAML 最小 XMLDSig、LDAP/AD bind、SSO 账号映射）、**MFA 恢复码/强制策略/密钥加密**（WebAuthn 仅数据模型与 501）、**备份恢复/保留清理/许可证席位强制/组织安全删除/审批单条 GET**；**受限脚本沙箱**（`script` 规则，自研 AST 解释器、白名单、50ms/10000 步、禁止文件/网络/进程/反射，非完整 JS，管理员授权策略未落地）；**AI 规则助手**（本地确定性 NL→规则 DSL、不联网/不读文件内容/不自动执行；远程 OpenAI 兼容模块仅库级未接 Hub）；**Win11 稀疏 MSIX 现代右键菜单**（文件/文件夹/背景/驱动器/多选 15，Explorer 无崩溃；安装器默认不启用现代菜单）；**完整局域网访问**（显式确认、非回环绑定、Cookie 会话登录、PBKDF2 凭据、Origin/CSRF、IP 锁定、审计、运行期启停；无内置 TLS，需反代）；**性能优化**（正则 worker+编译缓存、规划器缓存、项级 WAL NORMAL + 恢复对账：10k 正则预览 7.7s→2.5s、10k apply 54.5s→20.4s、undo 52.3s→18.0s；100k 预览 24.5s；10k 取消 406ms；100 万条目仍未测）；**i18n 收尾**（zh/en 各 1211 键；Jobs/Automation/规则/错误码全量；三个新工具页框架仍中文）；**发布运维**（真实 NSIS 原地重装/NSIS→MSI/同版本重装/卸载回滚、便携/ZIP 46 项、Docker Compose 32 项、自签名测试证书签名流程、SBOM 157 组件、manifest 与证据包刷新；正式包仍未签名）。
- 验证（第 2 轮最终 `5f6a1f7` 干净重建，2026-12-31 08:15 复核）：C++ CTest **9/9**（core/rules_v2/metadata_v2/collector/automation/automation_runtime/safety/script_ai/shell_ext_lifecycle）；Go 全部包（含 PostgreSQL 集成、OIDC/SAML/LDAP mock、恢复/回滚、许可证上限）通过；UI **18 个脚本**全部通过（audit/rules/mixed/advanced/rule-order/edit/picker/live-preview/selection/smoke/automation/virtual-list/rule-drag/i18n/drag-fallback/jobs-control/new-tools/automation-crud）；`control-plane-ui` 通过；`test_lan_access.ps1` **134/134**；`lan-access-smoke` 7/7；企业身份 UI 11 项、API 冒烟 64/64；脚本/AI 测试 20 用例/681 断言、API 21/21、UI 15/15；Win11 现代/经典菜单各 8 PASS/0 FAIL；**安装**：NSIS 安装 exit 0（commit `5f6a1f7`）、MSI 安装/同版本重装/卸载 exit 0（单卸载项、卸载后目录/服务/注册表干净）、恢复 NSIS、便携 `/EXTRACT` exit 0（已修复原退出码 2）；`verify-install-uninstall` 23 PASS/0 FAIL、`verify-shell-context-menu` 19 PASS/0 FAIL；**开机自启**：12-31 05:06 重启后 `RenameHubAgent` 自动运行、Hub 健康（`artifacts/release/service-verification/20261231-boot-autostart/`）；Docker bundle 从 `5f6a1f7` 重建（146.5MB tar）；SBOM 157 组件、manifest 与证据包刷新。日志见 `artifacts/test-runs/final-5f6a1f7/`；完整证据与缺口见 `artifacts/reviews/coverage-status-2026-12-30.md` 与 `artifacts/release/ROUND2-STATUS.md`。
- **第 3 轮增量（2026-12-31）**：规则/筛选：`insert_at` 指定位置插入、正则命名捕获组 `${name}`、日期来源 modified/created/accessed + local/UTC、名称导入重复/缺列/非法 UTF-8 诊断、`max_depth`/`exclude_dirs` 扫描/预览/提取一致、受保护路径非阻断警告（`rh_rules_v3_tests` 22 用例、`ui-rules-v3`）。安全/文件操作：交换名/链式改名、备份位置占用/回滚/撤销备份异常、外部改名/删除/修改/锁/占用逐项报告、真实本机 SMB/UNC、跨卷 C:→D: 移动/替换/回滚、复制哈希不一致注入、双实例/双进程并发串行化、嵌套与仅大小写目录（`rh_safety_v3_tests` 21 用例，含 SMB 共享脚本）。元数据：HEIC/HEIF/AVIF、PDF 加密/损坏/增量 trailer/编码、docx/xlsx/pptx core.xml+app.xml、PNG 压缩 iTXt/zTXt（`rh_metadata_v3_tests` 16 用例/433 断言）；并修复 PDF 内嵌 `/Info` 覆盖 trailer 引用导致的标题丢失。企业：WebAuthn 注册/断言（ES256/RS256、CBOR/COSE、challenge 一次性、signCount 防回退）、Agent mTLS（TLS 监听或反代证书头）、时钟偏差/断线重连、SAML 标准兼容性回归、恢复/上限/组织/审批补测。桌面/UI：设置页服务启停/重启/修复（桌面端）与布局重排（左：服务/诊断/地址版本，右：偏好/LAN/数据目录）、控制台完整中英切换（`control-plane-i18n`）、工作台/工具页/预设/路由 i18n、后端分页预览（offset/limit/summary）与紧凑控制响应。验证：C++ CTest **12/12**；Go 全部包（含 `internal/webauthn`、mTLS、SAML round3、恢复/上限/组织）通过；UI **19 个脚本**通过；`control-plane-ui` 与 `control-plane-i18n` 通过；`service-control.test.mjs` 16/16。

仍属于 V1.0 已知边界/缺口（详见 `artifacts/release/V1.0-gap-list.md`、`M0-D11-known-issues.md` 与 `artifacts/reviews/coverage-status-2026-12-30.md`）：**按 `docs/01` §4.3，V1.0 必须项 70 项中 14 项未达完整（均为部分），V1.0 未达标**：断网/网络共享中断（OPS-003）、磁盘满注入（OPS-004/SAFE-003）、IANA 时区名称（AUTO-002）、Electron 打包态完整可复跑 E2E 与 Electron 拖拽一致性（UI-001/003/006）、100 万条目与 2 秒首批 UI 接入（UI-002，后端分页已实现）、WebAuthn 控制台 Passkey UI/真实 IdP 回归/账号禁用（ENT-004）、NSIS 卸载残留 F-06 未复现未定位与干净 Win11/Win10（DEP-003）、用户会话自启/切换用户（DEP-007）、真实跨版本升级/降级执行（DEP-009，脚本已备）、干净用户/无运行时依赖实测（DEP-011）、正式代码签名/项目 LICENSE/法务许可证复核/素材授权（DEP-012）。环境类：Win10 22H2、500GB+ 全量执行/全盘遍历、群晖 DSM 实机与 NAS 重部署、真实反代 TLS 端到端。其他：脚本管理员授权策略、AI 远程端点接线、HEIC 序列/缩略图、PDF 对象流、ZIP64、SMB 远程服务器、重复文件查找/哈希校验/批量删除/压缩/内容替换等扩展。360 等安全软件可能拦截安装包/服务/更新 exe（`MSI 1603` 的已确认原因之一），安装前请退出主动防御或加信任区。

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

已验证（2026-12-30 第 1 轮，开发机 Windows 11 26200）：MSI 安装、同版本重装（`842e0c0` 增加 `AllowSameVersionUpgrades="yes"`，重装后仅 1 个卸载项；此前 `20261230-182107` 曾双卸载项）、MSI 卸载（`msiexec /x` exit 0，原始日志待归档）；NSIS 安装（18:30）与原地重装（`20261230-184047`：67 PASS/0 FAIL/3 SKIP）；`20261230-184712` NSIS→MSI 升级 + MSI 同版本重装 78 PASS/1 FAIL/2 SKIP（**FAIL：NSIS 卸载后安装目录残留 1 个文件，F-06**；降级因无旧包 SKIP），最终安装为 MSI 0.1.0 `2b278be`；旧包 NSIS 卸载 exit 0（14:42）；单文件便携/ZIP 当前包已重建（18:15/18:19）但本轮未复跑启动 E2E；打包应用旧基线曾通过 `apps/desktop/scripts/e2e-packaged.mjs`。服务 `RenameHubAgent` 当前 Running、延迟自启、失败恢复 3 次（5s/10s/30s）；Hub `18420` 报 `version=0.1.0`、`git_commit=2b278be`。经典右键默认注册 HKLM，`20261230-183120` 19 PASS/0 FAIL：Explorer 可加载 `RenameHubShellExt.dll`、枚举“使用 RenameHub 重命名”、调用转发文件/文件夹/驱动器路径，Explorer 稳定；多选 10 项、背景入口（当前未注册）、真实 Explorer 菜单截图与 Win10 22H2 未覆盖。MSI 前两次 1603/1721 已定位与本机 360 主动防御（`ZhuDongFangYu` + `360FsFlt`/`360Box64`/`360AntiSteal`）拦截有关，退出 360 后安装成功；安装前请退出主动防御或加信任区，干净环境仍需复测。安装包需在管理员终端执行；安装/卸载后请核对服务 `RenameHubAgent`、右键注册表与进程。证据见 `artifacts/release/install-verification/`、`artifacts/release/shell-verification/`。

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
