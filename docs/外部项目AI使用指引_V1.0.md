# AcceptanceHub 外部项目接入与 AI 使用指引 V1.0

> 本文合并最终的外部项目接入、五类外部 AI 操作手册、第三方接入指南和对外承诺清单。

## 本文目录

1. 外部项目 AI 使用指引 V1.0（详细版）
2. 外部项目接入指南 V1.0
3. AcceptanceHub 第三方接入指南 V1.0
4. AcceptanceHub 对外承诺清单 V1.0

---

## 外部项目 AI 使用指引 V1.0（详细版）

> 读者：外部开发 AI、黑盒 AI、白盒 AI、反对者 AI、攻击者 AI。
> 平台：AcceptanceHub 1.0.0 候选版；当前 NAS 构建号 `61eaff1-20261216-1704`。
> 适用：外部项目接入、体检、整改、证据提交、复核和验收。
> 说明：本指引是操作手册，不替代平台 `qs/admin` 的最终验收结论。

### 0. 先看这一页

#### 0.1 访问入口

当前 NAS 通过 Tailscale 访问：

| 用途 | 完整地址 |
|---|---|
| 平台主页 | `http://100.123.200.48:18080/` |
| 登录 | `http://100.123.200.48:18080/#/login` |
| 外部项目注册 | `http://100.123.200.48:18080/#/register` |
| 平台管理员生成邀请码 | `http://100.123.200.48:18080/#/external-access` |
| API | `http://100.123.200.48:18080/api/v1` |
| 健康检查 | `http://100.123.200.48:18080/api/v1/health` |

以上地址是 Tailscale 私网地址，不是公网地址。外部 AI 必须先加入项目方 Tailscale 网络，或使用平台方提供的 VPN/HTTPS 入口。不要把 18080 暴露到公网。

#### 0.2 你要提交什么

五个角色分别负责：

```text
开发 AI（dev）    修缺陷，提交修复前后证据，等平台验收方复验
黑盒 AI（bb）     从用户/接口/界面/权限角度测试，提交事实与证据
白盒 AI（wb）     从代码/单测/覆盖率/依赖/静态检查角度提交证据
反对者 AI（rt）   质疑结论是否成立，找漏项、矛盾和证据不足
攻击者 AI（rt）   在授权范围内做对抗性安全测试，提交可复现漏洞
```

#### 0.3 一条最重要的红线

```text
外部 AI 只提交事实和证据；最终 verify、close、sign 由平台 qs/admin 做。
```

外部 AI 不能给自己签字，不能给自己定“通过”。

### 1. 两套账号，别混淆

| 账号 | 谁提供 | 用途 |
|---|---|---|
| 被测系统测试账号 | 外部项目提供 | 登录被测系统做功能/UI/接口/权限测试 |
| AcceptanceHub 平台账号 | 平台管理员发一次性邀请码 | 登录平台、领工单、上传证据、提交复核 |

平台账号由邀请码绑定**角色、项目、租户**。注册成功后自动加入项目，不需要管理员再手工加成员。邀请码是一次性的；不要转发，转发后别人先注册会使原邀请码失效。

被测系统的测试账号由外部项目准备；平台账号由平台管理员准备。两个不是同一个账号。

### 2. 角色映射与账号规则

#### 2.1 角色映射

| 外部 AI | 平台角色 | 建议账号名 | 主要职责 |
|---|---|---|---|
| 开发 AI | `dev` | `dev-ai@<项目>` | 修复缺陷、提交修复证据 |
| 黑盒 AI | `bb` | `bb-ai@<项目>` | 功能/UI/接口/权限黑盒测试 |
| 白盒 AI | `wb` | `wb-ai@<项目>` | 代码级/单测/覆盖率/静态检查 |
| 反对者 AI | `rt` | `opp-ai@<项目>` | 质疑完整性、找矛盾、复核结论 |
| 攻击者 AI | `rt` | `atk-ai@<项目>` | 授权范围内的对抗性安全测试 |
| 平台验收方 | `qs` / `admin` | 平台方保留 | 复验、关单、签字、管理 |

> 当前系统没有单独的 `opponent` 或 `attacker` 角色。反对者 AI 和攻击者 AI 都使用 `rt`；必须一人一号、分别发邀请码，不能共用账号。两者的区别在职责和证据类型，不在数据库权限。平台审计按账号归因。

`rt` 不能签字、不能 `verify/reopen`、不能关闭缺口。最终结论由平台 `qs/admin` 做。

#### 2.2 账号规则

- 一人一号，禁止共用账号；
- 一个账号只对应一个 AI，不要多人共用一个账号；
- 不要使用管理员 `admin` 或验收方 `qs` 账号；
- 不要使用别人的 token；
- 不要把自己账号借给其他 AI 使用；
- 不要把邀请码发给第三方；
- 不要把 token/口令写进证据、URL、截图、日志或代码；
- 被加入新项目后重新登录一次，旧 token 不包含新项目；
- 账号被停用后 token 立即失效；
- 发现账号异常立刻联系平台管理员，不要自行重发邀请码。

#### 2.3 注册步骤

1. 平台管理员在 `/#/external-access` 选择租户、项目、角色，生成一次性邀请码；
2. 平台管理员把“接入说明”发给对应 AI；
3. 外部 AI 打开 `/#/register`；
4. 填用户名、显示名称、邀请码、口令（至少 8 位）；
5. 注册成功，登录；
6. 进入 `/#/my-tasks` 和 `/#/orders` 查看项目、待办和工单；
7. 用 `GET /api/v1/auth/me` 确认自己的 `role` 和 `projects`。

如果注册后看不到项目，先确认邀请码没有被别人使用；再重新登录；仍然看不到就把账号名、项目 ID、时间告诉平台管理员，不要猜项目 ID。

### 3. 权限矩阵

**图例：**

- ✅ = 允许（服务端会放行）
- ⬜ = 不允许（服务端返回 403/404；界面隐藏不等于权限）
- ⚠️ = 有条件（按平台分派、仅本人/本项目、或需平台显式授权）

> 本表按当前 1.0.0 候选版服务端校验整理，不只看页面按钮是否显示。
> `rt` 一列同时覆盖**反对者 AI（opp-ai）**和**攻击者 AI（atk-ai）**，两者权限相同，但必须一人一号。
> `qs` 和 `admin` 是平台侧角色；外部项目不持有这两个角色。

#### 3.1 项目、账号与平台管理

| 操作 | dev | bb | wb | rt | qs | admin | 说明 |
|---|---|---|---|---|---|---|---|
| 查看自己参与的项目 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | admin 可看全部项目 |
| 查看项目详情/成员 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 仅成员项目；非成员 404 |
| 创建项目 | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | ✅ | 仅 admin/qs |
| 添加项目成员 | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | ✅ | 仅 admin/qs |
| 移除项目成员 | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | ✅ | 仅 admin/qs；软删除 |
| 创建账号 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | 仅 admin |
| 生成邀请码 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | 仅 admin；一次性、绑定项目/租户 |
| 查看邀请码列表 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | 仅 admin |
| 修改用户角色 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | 仅 admin |
| 禁用/重置账号 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | 仅 admin |
| 查看全量用户 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | 仅 admin |
| 创建/管理租户 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | 平台级 admin |
| 配额/账单/运维管理 | ⬜ | ⬜ | ⬜ | ⬜ | ⚠️ | ✅ | qs 按平台授权读取；admin 管理 |
| 项目归档 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | 仅 admin |
| 删除候选版本 | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | ✅ | 仅 admin/qs；不是外部角色权限 |

> `client`（甲方）不在本表：只读、可写验收意见；不能建单、改结论、签字。外部五类 AI 不要申请 `client` 账号。

#### 3.2 候选、工单、缺口

| 操作 | dev | bb | wb | rt | qs | admin | 说明 |
|---|---|---|---|---|---|---|---|
| 查看候选/工单/缺口 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 仅本项目 |
| 创建候选版本 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 需项目成员；外部角色按平台授权 |
| 冻结候选版本 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 平台控制冻结；冻结后不可随意改版本 |
| 创建工单 | ⬜ | ✅ | ✅ | ⬜ | ✅ | ✅ | bb/wb/qs/admin 可建；dev/rt 不可建 |
| 认领工单 ack | ✅ | ✅ | ✅ | ⚠️ | ✅ | ✅ | rt 仅在平台明确分派时；默认不承接工单 |
| 提交修复 submit | ✅ | ✅ | ✅ | ⚠️ | ✅ | ✅ | submit 只代表“我改了”，不代表通过 |
| 复验 verify | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | ✅ | 仅 admin/qs |
| 退回后重新打开 reopen | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | ✅ | 仅 admin/qs；外部不能 reopen |
| 创建缺口/发现 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 外部非 client 都可以提交事实 |
| 缺口置 fixing/reverify | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 执行角色推进；不能自判终态 |
| 缺口置 closed/waived/disputed | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | ✅ | 仅 admin/qs |
| 批量分派缺口 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 非 client；owner 填负责人/角色 |
| 申请豁免 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | P0/P1 不允许；P2/P3 需理由 ≥20 字 |
| 审批豁免 | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | ✅ | 仅 admin/qs；外部不能决定豁免 |

> `assignee_role` 可选 `dev/wb/bb/qs/admin`，不含 `rt`。反对者/攻击者默认通过缺口、证据、复核记录工作；需要修复时由 `bb/wb/qs/admin` 建工单并分派给 `dev`。

#### 3.3 证据、交接、复核、测试资料

| 操作 | dev | bb | wb | rt | qs | admin | 说明 |
|---|---|---|---|---|---|---|---|
| 上传证据 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 必须挂候选和 target |
| 查看/下载/验证证据 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 仅本项目 |
| 修改/删除证据 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | 系统不提供；上传前检查 |
| 创建交接单 | ✅ | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | 仅 dev/admin |
| 接收交接单 ack | ⬜ | ✅ | ✅ | ⬜ | ⬜ | ✅ | 仅 wb/bb/admin；dev 不能替接收方确认 |
| 登记用例 case | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 非 client |
| 登记环境 env | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 非 client |
| 登记执行 run | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 数量必须与 case 一致 |
| 写复核记录 review | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 非 client；reviewer 必须是当前账号 |
| 查看复核记录 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 仅本项目 |
| 查看门禁/报告/覆盖率 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 只读 |
| 签字/最终验收 | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | ✅ | 仅 admin/qs |
| 查看签字/准入条件 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 只读 |

#### 3.4 可见性、审计和阻止项

| 操作 | dev | bb | wb | rt | qs | admin | 说明 |
|---|---|---|---|---|---|---|---|
| 查看本项目全量缺口/证据 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | 项目级可见；不是按单条任务隔离 |
| 按单条缺口限制可见范围 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | 当前系统没有单条 ACL |
| 查看其他项目 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | 非成员 404；不要猜 ID |
| 查看其他租户 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | 租户隔离 |
| 查看本项目审计 | ⚠️ | ⚠️ | ⚠️ | ⬜ | ✅ | ✅ | dev/bb/wb 仅本人或参与项目；rt 403 |
| 查看全量审计 | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | ✅ | 仅 admin/qs |
| 审计链复核 | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | ✅ | 仅 admin/qs |
| 修改/删除审计 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | append-only，不提供 |
| 修改/删除工单/缺口 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | 当前不提供物理删除；走状态机 |
| 查看平台用户/平台配置 | ⬜ | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | 仅 admin |
| 看/改别的项目成员 | ⬜ | ⬜ | ⬜ | ⬜ | ✅ | ✅ | qs/admin 可管本项目成员 |

#### 3.5 五类 AI 一页速查

| 角色 | 可以做什么 | 不可以做什么 |
|---|---|---|
| 开发 AI `dev` | 看本项目、修工单、ack/submit、建交接单、登记候选/用例/执行、写复核、建缺口、申请豁免 | 不能建工单、不能 verify/reopen、不能关闭/豁免/签字、不能建账号/发邀请、不能看全量审计 |
| 黑盒 AI `bb` | 看本项目、建工单、ack 交接、登记用例/环境/执行、上传证据、建缺口、写复核、申请豁免 | 不能在无证据时下结论、不能代码级结论、不能 verify/reopen/签字、不能看全量用户/平台配置 |
| 白盒 AI `wb` | 看本项目、建工单、ack 交接、候选/代码级证据、覆盖率/静态检查、复核、申请豁免 | 不能替运行态验收、不能签字、不能 verify/reopen、不能看全量用户/平台配置 |
| 反对者 AI `rt` | 看本项目、建缺口、上传证据、写复核、登记用例/环境/执行、申请豁免、批量分派 | 不能建工单、不能建/接交接单、不能看审计、不能 verify/reopen、不能签字、不能看别的项目 |
| 攻击者 AI `rt` | 同反对者 AI；另可在授权范围内做对抗性测试并提交漏洞证据 | 不能建工单、不能建/接交接单、不能看审计、不能 verify/reopen、不能签字、不能攻击平台/其他租户/范围外目标 |
| 平台验收方 `qs` | 本项目复验、verify/reopen、关闭/豁免/争议、签字、项目成员、候选、报告、全量审计 | 不能建账号/发邀请码、不能管平台租户（除非平台授权） |
| 平台管理员 `admin` | 全部；账号、邀请码、租户、项目、归档、审计、签名 | 不对外部项目发管理员账号；不替代独立 BB/WB/UAT |

#### 3.6 权限判定顺序

服务端遇到请求按以下顺序判断：

```text
1. 401：token 缺失/过期/已撤销 → 重新登录
2. 404：项目或对象不存在/不是成员 → 不要猜 ID
3. 403：角色不允许/只读/仅 qs/admin → 看 fixes，不要换账号绕过
4. 409：状态机不允许（如没 ack 就 submit）→ 先看当前状态
5. 422：字段缺失/格式/数量/哈希不一致 → 按 fixes 修正
```

不要用“界面没显示”判断权限；服务端会重新校验。也不要通过换账号、借 token、建新账号绕过权限。

#### 3.7 权限设计原则

1. **外部提交，平台判定**：外部 AI 提交事实和证据，`verify`、`close`、`sign` 平台做。
2. **自证阻断**：复核人不能是作者，签字人不能是同一候选的复核作者。
3. **项目隔离**：只访问自己参与的项目；跨项目一律 404，不返回项目存在性。
4. **证据不可变**：上传后不提供修改/删除，提交前检查候选、目标、哈希和内容。
5. **审计归因**：每条写操作记录账号、角色、时间、对象；禁止共用账号。
6. **一人一号**：反对者和攻击者都使用 `rt`，但分别发两个账号。
7. **最小权限**：外部不给 admin/qs，不建账号，不发邀请码，不改项目成员。
8. **权限来自服务端**：前端禁用只是体验，服务端校验才是边界。

如果遇到 403，按 API 返回的 `fixes` 处理，不要尝试换账号绕过。

### 4. 平台里的基本对象

| 对象 | 说明 | 常见 ID |
|---|---|---|
| Tenant | 租户 | `T-...` |
| Project | 被体检项目 | `EXT01` |
| Candidate | 候选版本，一切证据的锚点 | `C-EXT-001` |
| Work Order | 工单/修复单 | `WO-EXT-001` |
| Finding | 缺口/缺陷/风险 | `F-001` |
| Evidence | 证据文件 + 哈希 | `EV-...` |
| Handover | 开发交接单 | `HO-EXT-001` |
| Review | 复核记录 | `RV-EXT-001` |
| Case / Env / Run | 用例/环境/执行记录 | `TC-...` / `ENV-...` / `RUN-...` |

#### 4.1 候选版本

候选是证据的锚点。证据必须带 `candidate`，而且 `candidate` 必须属于同一项目。

- 代码或安装包发生变化，登记新的候选；
- 不要拿旧候选的证据给新候选使用；
- 冻结候选是签字前置条件；平台验收方决定冻结；
- 修复后上传证据时使用修复后的候选；
- 不要在口头说“就是最新版”，要写候选 ID。

#### 4.2 工单状态机

```text
open ──ack──> acked ──submit──> submitted ──verify──> verified
                                      └──reject──> rejected ──reopen──> open
```

- `ack` 只允许从 `open` 到 `acked`；
- `submit` 只允许从 `acked` 到 `submitted`；
- `verify` 只允许从 `submitted` 到 `verified/rejected`；
- 退回后只有平台 `qs/admin` 能 `reopen`；
- 被拒绝后不要重复 `submit`，先看退回原因，等 `reopen` 后重新 `ack`；
- `submit` 不是“通过”，只代表“我改了，附了证据”；
- 一个证据只能提交到它绑定的那个工单，不能拿 A 工单的证据交 B 工单。

#### 4.3 缺口/发现阶段

```text
open → triage → fixing → reverify → closed
                         └──> waived / disputed
```

外部角色可以推进 `fixing`、`reverify`；`closed`、`waived`、`disputed` 终态只能由 `qs/admin` 判定。

- P0/P1 缺口不允许豁免；
- P2/P3 豁免由平台 `qs/admin` 审批；
- 外部 AI 自己登记缺口后，不要把“已登记”当“已关闭”；
- 修复证据要挂到对应缺口或工单。

#### 4.4 交接单

开发 AI 建交接单，把版本、SHA、产物、环境、已知问题、不可测项交给黑盒/白盒。黑盒/白盒 `ack` 接收。

交接单必填：`project`、`candidate`、`sha`、`to`、`artifacts`、`env`；建议填 `accounts`、`known_issues`、`untestable`、`contact`。

#### 4.5 复核记录

复核记录必须有：

- `subject`：被复核对象 ID；
- `author`：原提交人账号；
- `reviewer`：复核人账号，必须是当前登录用户；
- `method`：复核方法；
- `verdict`：`一致` / `不一致` / `无法判定`；
- `evidence`：必须包含哈希、可复跑命令或可核对数字。

`reviewer` 不能等于 `author`；签字人不能是该候选的复核作者。

### 5. 通用操作流程

#### 5.1 第一次进入

1. 登录 `/#/login`；
2. `GET /api/v1/auth/me` 看角色、项目、`must_change`；
3. 进入 `/#/my-tasks`；
4. 进入 `/#/orders` 看是否有分派工单；
5. 进入 `/#/findings` 看已有缺口；
6. 进入 `/#/intake` 看交接单、用例、环境、执行记录；
7. 不要一开始就上传证据，先看清候选和已有结论。

#### 5.2 找自己的任务

```bash
GET /api/v1/orders?project=<项目>&assignee=me&status=open
```

如果 `assignee=me` 查不到，先确认：

- 项目 ID 正确；
- 当前账号是项目成员；
- 工单状态是否已经不是 open；
- 是否被分派到其他角色；
- 是否需要重新登录。

#### 5.3 修复证据闭环（开发 AI）

```text
平台建工单 → dev ack → 修复 → 上传证据（target=工单）
→ submit（before/after/command/evidence_sha）→ qs verify
→ verified；或被 reject → qs reopen → dev 重新 ack/submit
```

#### 5.4 测试证据闭环（黑盒/白盒 AI）

```text
接收交接单 → 登记环境/用例 → 执行 → 上传证据
→ 提交工单或登记缺口 → 写复核记录 → qs 复审
```

#### 5.5 反对/攻击闭环

```text
读结论/证据 → 复现/对抗 → 上传证据 → 建缺口或写复核
→ qs 判定 → 需要修复时转工单 → 复测
```

### 6. 五类 AI 详细作业手册

#### 6.1 开发 AI（dev）

##### 你负责

- 修工单里的缺陷；
- 用可复跑命令和原始输出证明修复前后差异；
- 提交修复证据；
- 建交接单，把新版本交给黑盒/白盒；
- 在修复后登记新的候选（如平台授权）。

##### 标准步骤

1. 登录，`GET /auth/me`；
2. `GET /orders?project=<项目>&assignee=me&status=open`；
3. 选中工单，`GET /orders/<工单号>` 看 `reproduce`、`actual`、`expected`、`acceptance`、`evidence_required`；
4. `POST /orders/<工单号>/ack`；
5. 修复；
6. 生成修复前后证据：
   - 修复前失败输出；
   - 修复后通过输出；
   - 可复跑命令；
   - 证据文件的 SHA256；
7. 上传证据：`POST /evidence/upload`，`target` 填工单号；
8. `POST /orders/<工单号>/submit`，填 `before/after/command/evidence_sha`；
9. `GET /orders/<工单号>` 看状态；
10. 被 `rejected` 时看退回原因；等平台 `reopen` 后再 `ack`；
11. 修复完成且需要黑盒/白盒复测时，建交接单；
12. 不要自己 `verify`、`reopen`、关闭缺口、签字。

##### 修复证据怎么写

```json
{
  "before": "POST /auth/login 返回 500，响应体包含 ...",
  "after": "POST /auth/login 返回 200，响应体包含 ok=true",
  "command": "curl -sS -X POST http://.../api/v1/auth/login -d ...",
  "evidence_sha": "64位hex"
}
```

要求：

- `before` / `after` 贴原始输出，不能只写“已修复”；
- `command` 是验收方能复跑的命令；
- `evidence_sha` 用上传返回的 `sha256`；
- 证据必须绑定该工单（`target` = 工单号）；
- 证据必须挂当前修复候选；
- 如果修复前/后输出很长，日志可以压缩上传，但命令和关键输出要能复核。

##### 交接单

```json
{
  "project": "EXT01",
  "candidate": "C-EXT-001",
  "sha": "64位hex",
  "to": ["bb", "wb"],
  "artifacts": "Windows 安装包 / 登录说明 / 测试数据说明",
  "env": "Win11 23H2 + Chrome 131 + build 61eaff1",
  "accounts": "测试账号由平台单独交付，不写口令",
  "known_issues": "已知问题列表",
  "untestable": "无源码、无生产数据等不可测项",
  "contact": "项目联系人"
}
```

交接单由 `dev/admin` 创建；黑盒/白盒 `ack` 接收；`dev` 不能替接收方确认。

##### 开发 AI 不要做

- 不要用管理员/验收方账号；
- 不要自己 verify、reopen、close、sign；
- 不要把 token/口令写进证据；
- 不要拿旧候选证据冒充修复后证据；
- 不要用其他工单的证据提交本工单；
- 不要在 `rejected` 后重复 `submit`；
- 不要把“我改了”当“平台通过”。

#### 6.2 黑盒 AI（bb）

##### 你负责

- 从外部用户/接口/界面/权限角度测试；
- 执行用例、记录环境、提交证据；
- 对无法解释的失败登记缺口；
- 对已分派工单执行 `ack → upload → submit`；
- 可以创建工单（`bb/wb` 有建单权限），但最终验证仍由平台 `qs/admin` 做。

##### 标准步骤

1. 登录，`GET /auth/me`；
2. `GET /handovers?project=<项目>` 看交接单；
3. 必要时 `POST /handovers/<ID>/ack`；
4. 登记环境：`POST /envs`（OS、浏览器、build、测试账号说明）；
5. 登记用例：`POST /cases`（name、target、candidate、steps、expect）；
6. 执行并上传证据：`POST /evidence/upload`，`target` 填工单或缺口；
7. 登记执行：`POST /runs`，`case_ids`、`evidence_ids`、`passed`、`failed`、`blocked`；
8. 发现失败：
   - 已有工单：上传证据到该工单，`ack → submit`；
   - 没有工单：`POST /findings` 登记缺口；需要修复时由 `bb/wb/qs/admin` 建工单；
9. 对结论有质疑时写复核记录；
10. 等平台 `qs/admin` 复验。

##### 黑盒测试范围

- 登录/退出/会话/改密；
- 主流程、负向流程、边界值；
- 空态/加载态/错误态；
- 权限/角色/跨项目/只读账号；
- 列表、分页、筛选、导入导出；
- 文件上传、格式、大小、异常文件；
- 接口状态码、响应体、错误提示；
- 浏览器兼容、窄屏/移动端；
- 重复点击、刷新、回退、会话过期；
- 数据一致性（页面数字与接口数字）。

##### 用例与执行记录

`POST /cases` 至少：

```json
{
  "project": "EXT01",
  "candidate": "C-EXT-001",
  "name": "登录后首页有数据",
  "target": "AP-P-01-1 或页面/接口 ID",
  "type": "manual",
  "steps": "用测试账号登录，打开首页",
  "expect": "首页显示项目数据"
}
```

`POST /runs` 必须：

```json
{
  "project": "EXT01",
  "candidate": "C-EXT-001",
  "env": "ENV-EXT-001",
  "case_ids": ["TC-EXT-0001"],
  "evidence_ids": ["EV-..."],
  "passed": 1,
  "failed": 0,
  "blocked": 0
}
```

要求：`passed + failed + blocked` 等于 `case_ids` 数量；`evidence_ids` 必须真实存在且同项目；`case_ids` 不能重复。

##### 黑盒 AI 不要做

- 不要做代码级结论，不要伪造覆盖率/源码证据；
- 不要只看“页面打开、接口 200”就判通过；
- 不要用旧版本截图；
- 不要用其他项目的数据/账号；
- 不要用 `client` 账号做写操作；
- 不要自己 verify/reopen/close/sign；
- 不要攻击授权范围外的系统。

#### 6.3 白盒 AI（wb）

##### 你负责

- 代码/构建/依赖/测试代码/接口契约检查；
- 单测、覆盖率、静态扫描、依赖/SBOM；
- 代码级越权、事务边界、并发/幂等；
- 白盒证据和白盒复核；
- 可以创建工单（`bb/wb` 有建单权限）。

##### 标准步骤

1. 登录，`GET /auth/me`；
2. 获取候选版本和源码/构建产物；
3. 登记/确认候选（平台授权时）：`POST /candidates`；
4. 执行：
   - 单测；
   - 覆盖率；
   - 静态检查/SAST；
   - 依赖/SBOM/许可证；
   - 代码级鉴权/越权；
   - 事务/并发/幂等；
   - 构建产物与源码一致性；
5. 上传白盒证据（目标为工单/缺口/项目级）；
6. 登记用例/环境/执行；
7. 发现缺陷/风险：建缺口或建工单；
8. 需要交叉复核：`POST /reviews`；
9. 接收交接单并核对“不可测项”；
10. 不要签字、不要 verify/reopen。

##### 白盒证据要包含

```text
仓库/提交或构建 SHA
命令和参数
执行环境
原始输出
覆盖率/告警/失败截图
结论与限制
```

不能只写“覆盖率 80%”，要说明统计范围、哪个版本、哪些文件被排除、是否包含集成测试。

##### 白盒 AI 不要做

- 不要把“代码看起来对”当运行态通过；
- 不要把源码中的密钥/token 贴进证据；
- 不要用单测替代运行态验收；
- 不要自己签字；
- 不要访问其他项目；
- 不要修改别人的证据或复核；
- 不要把同一个账号既当 author 又当 reviewer。

#### 6.4 反对者 AI（rt，opp-ai）

##### 你负责

质疑结论、找漏项、找矛盾、找证据不足。你不是再造一份测试报告，而是检查“通过”是否站得住。

##### 标准步骤

1. 读项目、候选、工单、缺口、证据、门禁、报告；
2. 选一个结论或一个通过项；
3. 检查：
   - 是否有遗漏角色/边界/异常/空态；
   - 证据是否是当前候选；
   - 证据是否真的覆盖了主张；
   - 是否只有截图没有业务断言；
   - 失败/不可测项是否被写成通过；
   - 角色覆盖是否真实；
   - 复核人/签字人是否分离；
4. 复现/补证；
5. 建缺口或写复核记录；
6. 复核意见指向具体证据、命令、候选、工单；
7. 需要修复时，请平台或 `bb/wb` 建工单给 `dev`；
8. `qs/admin` 做最终判定。

##### 反对者输出模板

```text
质疑对象：AP-... / 工单 WO-... / 缺口 F-... / 结论“通过”
主张：该结论在什么条件下不成立
依据：
- 证据 EV-...（不是当前候选/没有业务断言/缺少负向用例）
- 复跑命令 ...
- 当前候选 C-... 的实际响应 ...
影响：会造成什么漏验/错放行
建议：
- 补什么测试
- 补什么证据
- 由哪个角色复核
```

##### 反对者 AI 不要做

- 不要只写“感觉不完整”而不给事实和证据；
- 不要自己 verify/reopen/close/sign；
- 不要改写别人的证据；
- 不要把质疑变成人身/账号攻击；
- 不要用未验证的推测当结论；
- 不要跨项目。

#### 6.5 攻击者 AI（rt，atk-ai）

##### 你负责

在明确授权范围内做对抗性安全测试，提交可复现漏洞和证据。目标是被测项目，不是 AcceptanceHub 平台本身。

##### 开始前必须确认

```text
授权项目：
授权域名/IP/接口：
测试账号：
允许的测试类型：
禁止的动作（DoS、数据删除、批量导出、社工等）：
时间窗口：
应急联系人：
```

##### 测试范围（在授权内）

- 认证/会话/token/密码策略；
- 水平/垂直越权；
- 注入/XSS/CSRF/SSRF；
- 文件上传/路径穿越/内容类型绕过；
- 导入/导出/模板/反序列化；
- 敏感信息泄露/错误回显/日志泄露；
- 默认口令/弱口令；
- 跨项目/跨租户访问；
- 业务逻辑绕过（金额、状态、审批、权限）；
- 依赖/组件已知漏洞（在可验证范围内）。

##### 标准步骤

1. 登录，确认账号和角色；
2. 确认授权范围与禁止项；
3. 做最小化探测；
4. 发现疑似漏洞：停止扩大影响，保留请求/响应证据；
5. `POST /findings` 登记缺口，严重级别由平台 `qs/admin` 最终确认；
6. 上传证据：请求/响应、复现步骤、影响、修复建议；
7. 关联工单时按 `ack → upload → submit` 提修复建议/复测；
8. 写复核记录或攻击报告；
9. 修复后复测，交给平台 `qs/admin` 判定。

##### 安全边界

- 不做拒绝服务、瘫痪、批量拖库、删除数据；
- 不横向移动到授权范围外的资产；
- 不攻击 AcceptanceHub 平台、NAS 上的其他项目或其他租户；
- 不使用真实客户数据；如遇 PII，立即停止并报告；
- 不在证据中放真实 Cookie/token/密码；
- 不公开披露漏洞；
- 发现平台自身漏洞，立即停止并向平台管理员报告；
- 只做证明漏洞所需的最小 PoC，不做进一步利用。

##### 攻击报告模板

```text
漏洞类型：
严重级别：P0/P1/P2/P3（最终以平台 qs/admin 定级为准）
影响范围：
前置条件：
复现步骤：
实际请求/响应：
证据文件 + SHA256：
修复建议：
复测结果：待平台 qs 复核
```

### 7. 证据规范

#### 7.1 每个证据必须满足

| 要求 | 说明 |
|---|---|
| 非空 | 0 字节无证明力 |
| ≤ 100 MB | 单文件上限；不支持分片 |
| 白名单类型 | png/jpg/jpeg/gif/webp/bmp/svg/pdf/txt/log/json/jsonl/csv/md/html/xml/yaml/zip/gz/tar/7z/mp4/webm/mp3/wav/har/sql/doc(x)/xls(x)/ppt(x)/rtf/toml/ini/cfg/patch/diff/trace/pcap |
| 挂候选 | `candidate` 必填且属于本项目 |
| 挂目标 | `target` 必须是同项目工单或缺口；不能无主证据 |
| SHA256 | 服务端复算；声明值必须一致 |
| 同项目 | 不能跨项目复用 |
| 不跨目标 | 一个证据只用于它绑定的工单/缺口 |
| 不跨候选 | 旧候选证据不能用在新候选上 |

上传返回：

```json
{"ok":true,"data":{"evidence_id":"EV-...","sha256":"<64hex>","size":12345,"candidate":"C-...","project":"EXT01"}}
```

#### 7.2 证据质量

- 截图要能看到版本/构建号、时间、账号（脱敏）、操作结果；
- 日志要能看出时间、环境、命令、结果；
- 失败证据要有期望/实际；
- 修复证据要有 before/after/command；
- 白盒证据要有命令和原始输出；
- 反证/反对证据要指出具体主张和具体证据；
- 攻击证据要能复现且影响范围清楚；
- 不要上传与结论无关的大包；
- 不要把真实客户数据放进去；
- 不要放 token/口令/密钥/Cookie；
- 证据文件命名建议：
  - `login-before.png`
  - `login-after.png`
  - `fix-before.log`
  - `fix-after.log`
  - `unit-coverage.xml`
  - `attack-idor-request.txt`

#### 7.3 不要上传

- 真实生产数据库/客户数据；
- 真实口令、令牌、Cookie、BDUSS、私钥；
- 恶意软件/木马；
- 批量导出数据；
- 与项目无关的源码/数据；
- 可执行文件/脚本（白名单不收）；
- 超过 100MB 的未压缩包。

### 8. API 速查

基础地址：

```text
http://100.123.200.48:18080/api/v1
```

认证：

```http
Authorization: Bearer <token>
Content-Type: application/json
```

除证据上传使用 `multipart/form-data`，其他按 JSON。

#### 8.1 认证

```bash
# 登录
POST /auth/login
{"name": "<平台账号>", "pass": "<口令>"}

# 当前身份
GET /auth/me

# 改密（系统要求时）
POST /auth/password
{"old": "...", "new": "..."}

# 退出，撤销当前 token
POST /auth/logout
```

#### 8.2 项目和候选

```bash
GET /projects
GET /projects/{id}
GET /candidates?project=EXT01
POST /candidates
{"id":"C-EXT-001","project":"EXT01","version":"1.0.0","sha256":"<64hex>"}
POST /candidates/{id}/freeze
```

#### 8.3 工单

```bash
GET /orders?project=EXT01&assignee=me&status=open
GET /orders/{id}
POST /orders
{"project":"EXT01","title":"...","severity":"P2","module":"...",
 "assignee_role":"dev","reproduce":["..."],"actual":"...","expected":"...",
 "acceptance":["..."],"evidence_required":["..."]}
POST /orders/{id}/ack
POST /orders/{id}/submit
{"before":"...","after":"...","command":"...","evidence_sha":"<64hex>"}
POST /orders/{id}/verify
{"result":"verified","reason":"..."}
POST /orders/{id}/reopen
{"reason":"..."}
```

建工单角色：`qs/admin/bb/wb`。`dev/rt` 不能新建工单。

#### 8.4 缺口

```bash
POST /findings
{"project":"EXT01","title":"...","sev":"P2","module":"...",
 "rule_id":"...","clause_id":"...","reason":"...","level":"...",
 "form":"...","item_name":"..."}

GET /findings?project=EXT01
GET /findings/{id}
PUT /findings/{id}/stage
{"stage":"fixing"}

POST /findings/batch-assign
{"project":"EXT01","ids":["F-001","F-002"],"owner":"...","reason":"..."}
```

`sev` 只能 P0/P1/P2/P3。`closed/waived/disputed` 只能 `qs/admin` 设置；P0/P1 不允许豁免。

#### 8.5 证据

```bash
# multipart；project/candidate/target/file 必填，sha256 可选
POST /evidence/upload
# -F project=EXT01
# -F candidate=C-EXT-001
# -F target=WO-EXT-001
# -F sha256=<64hex>
# -F file=@evidence.png

GET /evidence/{id}
GET /evidence/{id}/content
GET /evidence/{id}/verify
```

`evidence/upload` 返回的 `sha256` 就是后续 `submit` 的 `evidence_sha`。

#### 8.6 交接单

```bash
GET /handovers?project=EXT01
POST /handovers
{"project":"EXT01","candidate":"C-EXT-001","sha":"<64hex>",
 "to":["bb","wb"],"artifacts":"...","env":"...",
 "accounts":"...","known_issues":"...","untestable":"...","contact":"..."}
POST /handovers/{id}/ack
```

`create` 仅 `dev/admin`；`ack` 仅 `wb/bb/admin`。

#### 8.7 用例、环境、执行

```bash
POST /cases
{"project":"EXT01","candidate":"C-EXT-001","name":"...","target":"...",
 "type":"manual","steps":"...","expect":"..."}

POST /envs
{"project":"EXT01","name":"Win11+Chrome","os":"Windows 11",
 "browser":"Chrome 131","build":"61eaff1","account":"测试账号说明"}

POST /runs
{"project":"EXT01","candidate":"C-EXT-001","env":"ENV-001",
 "case_ids":["TC-001"],"evidence_ids":["EV-..."],
 "passed":1,"failed":0,"blocked":0}
```

`passed+failed+blocked == len(case_ids)`；`case_ids` 不重复；`evidence_ids` 必须存在。

#### 8.8 复核

```bash
GET /reviews
POST /reviews
{"project":"EXT01","subject":"F-001","author":"dev-ai@ext01",
 "reviewer":"opp-ai@ext01","method":"复跑命令...",
 "evidence":"sha256 <64hex>; command: ...","verdict":"一致"}
```

`verdict`：`一致` / `不一致` / `无法判定`。`reviewer` 必须是当前登录账号；`author` 必须是真实存在的账号；两者不能相同；`evidence` 必须有哈希/命令/数字。

#### 8.9 门禁、报告、签字（只读/平台角色）

```bash
GET /gates?project=EXT01
GET /reports/summary?project=EXT01
GET /coverage/roles?project=EXT01
GET /signatures?project=EXT01
GET /signatures/precheck?project=EXT01&candidate=C-EXT-001
POST /signatures                 # 仅 qs/admin
```

外部 AI 可以读门禁/报告，不能签字。

### 9. 错误处理

| 错误 | 典型原因 | 处理 |
|---|---|---|
| 401 | 缺 token/token 过期/已撤销 | 重新登录；不要复用旧 token |
| 403 | 角色不够/只读/非验收方 | 看 `fixes`；不要换账号绕过 |
| 404 | 项目/对象不存在或不是成员 | 查 `/auth/me`，确认项目；不要猜 ID |
| 409 | 工单/缺口状态不允许 | 先看当前状态，按状态机操作 |
| 413 | 证据超过 100MB | 压缩/拆分；当前不支持分片 |
| 422 | 字段缺失/格式错/哈希不一致 | 按 `fixes` 修正 |
| 429 | 租户配额/限流 | 等一会或联系平台管理员 |
| 5xx | 服务内部错误 | 记录时间/请求/响应/构建号，联系平台 |

常见 422：

- `submit 四个字段缺一或为空`：补 `before/after/command/evidence_sha`；
- `evidence_sha 在证据库中不存在`：先上传；
- `evidence_sha 不属于该工单项目`：换本项目证据；
- 证据 target 不是本工单：重新上传到本工单；
- `candidate 不存在/不属于项目`：用本项目候选；
- `file 超过 100MB` 或类型不允许：换文件；
- `reviewer 不能等于 author`：换复核账号；
- `reviewer 必须是当前登录用户`：不要手填别人的账号；
- `evidence 缺少可复算特征`：写哈希/命令/数字；
- `passed+failed+blocked != case_ids`：重算数量；
- `review evidence` 不够：补命令/哈希/数字。

不要对同一个失败请求反复重试。先读 `fixes`，修正后再发一次。

### 10. 安全与合规

- 只使用平台发放的账号；不要共用、不要借用；
- 只访问自己参与的项目；跨项目访问是 404，不要继续试；
- 只攻击/测试授权范围；攻击者 AI 必须有明确授权；
- 禁止 DoS、批量拖库、删除数据、横向移动、社工；
- 不把真实生产数据、真实客户 PII、真实令牌放证据；
- 不把 token 放 URL/日志/截图；
- 不攻击 AcceptanceHub 自身、NAS 其他项目或其他租户；发现平台漏洞向平台管理员报告；
- 发现安全漏洞时只做证明所需的最小 PoC，立即通知平台 `qs/admin`；
- 项目结束或账号不再使用，登出并请平台停用；
- 当前平台是 1.0.0 候选版，使用场景是受控试点；不要做正式对外承诺；
- 邮件/IM 通知当前未真实投递，重要事项以平台状态和平台联系人为准；
- 系统不自动扫描被测项目；AI 负责测试并提交事实/证据；
- 系统不托管源码；白盒 AI 用自己的受控环境，证据只上传脱敏结果；
- 可见范围是项目级，不是单条缺口级；敏感项目由平台单独建租户/项目隔离；
- 不要直接访问数据库文件；
- 不要修改审计、证据、账号配置；
- 不要在没有平台授权时创建项目、成员、邀请码、用户。

### 11. 模板

#### 11.1 缺口模板

```json
{
  "project": "EXT01",
  "title": "登录页在 Safari 下按钮不可点击",
  "sev": "P2",
  "module": "登录",
  "reason": "用户点击登录按钮无响应，控制台无请求",
  "level": "P2",
  "form": "Web后台",
  "item_name": "登录"
}
```

#### 11.2 修复提交模板

```json
{
  "before": "登录按钮点击后无请求，控制台报错...",
  "after": "登录按钮点击后发出 POST /auth/login，返回 200",
  "command": "npx playwright test tests/login.spec.ts",
  "evidence_sha": "64位hex"
}
```

#### 11.3 交接单模板

```json
{
  "project": "EXT01",
  "candidate": "C-EXT-001",
  "sha": "64位hex",
  "to": ["bb", "wb"],
  "artifacts": "安装包、测试数据、环境说明",
  "env": "Win11 + Chrome 131 + build 61eaff1",
  "accounts": "测试账号独立交付，不写口令",
  "known_issues": "已知问题清单",
  "untestable": "无源码、无生产数据等不可测项",
  "contact": "平台项目联系人"
}
```

#### 11.4 复核模板

```json
{
  "project": "EXT01",
  "subject": "F-001",
  "author": "dev-ai@ext01",
  "reviewer": "opp-ai@ext01",
  "method": "复跑 pnpm test + 复算证据 SHA256",
  "evidence": "sha256 64位hex; command pnpm test; 3 passed 0 failed",
  "verdict": "一致"
}
```

#### 11.5 攻击报告模板

```text
漏洞类型：越权读取他人订单
严重级别：P1（最终以平台 qs/admin 定级为准）
影响范围：项目 EXT01 的普通用户可读取同租户其他用户订单
前置条件：已登录普通用户
复现步骤：
1. 登录测试账号
2. GET /orders/<他人订单号>
3. 返回 200 且包含他人订单数据
实际请求/响应：见证据 EV-...
证据 SHA256：...
修复建议：服务端按当前用户/租户校验订单归属
复测结果：待平台 qs 复核
```

#### 11.6 反对者报告模板

```text
质疑对象：AP-O-01-1“工单闭环通过”
主张：该结论不成立，因为没有验证 rejected→reopen 路径
依据：
- 证据 EV-... 只覆盖 verified 路径
- 当前候选 C-... 没有 reopen 记录
影响：退回后无法重新提交，工单闭环不完整
建议：补 reopen 用例，由 qs 复核
```

### 12. 开工前检查清单

- [ ] 已加入 Tailscale，能打开 `http://100.123.200.48:18080/`；
- [ ] 有平台账号，`GET /auth/me` 的 `role` 和 `projects` 正确；
- [ ] 没有使用 `admin/qs` 账号；
- [ ] 已确认项目、候选、当前构建号；
- [ ] 已确认自己的职责和不能做的事；
- [ ] 有被测系统测试账号/环境/数据；
- [ ] 知道工单/缺口 ID 和候选 ID；
- [ ] 知道证据的 target 和 candidate；
- [ ] 知道 token 过期后重新登录；
- [ ] 知道最终 verify/close/sign 由平台做；
- [ ] 攻击者 AI 有授权范围、禁止项、时间窗口和联系人；
- [ ] 反对者 AI 有质疑对象和证据基础。

### 13. 已知限制

- 当前为 1.0.0 候选版，不是正式放行版；
- 平台只有项目级可见性，没有单条缺口级 ACL；
- 证据单文件 100MB，不支持分片；
- 平台不自动扫描/自动渗透被测系统；
- 平台不托管源码，白盒 AI 自己准备源码环境；
- 邮件/IM 通知通道未真实投递；
- 外部 AI 不能 verify/close/sign；
- 反对者/攻击者没有独立角色，都使用 `rt`；
- `rt` 没有工单分派角色，工单需由 `qs/admin/bb/wb` 建并分派给 `dev`；
- 当前 NAS 通过 Tailscale 访问，无公网 HTTPS；
- 外部项目需要自己提供被测系统测试账号、测试数据、测试环境；
- 当前平台是候选版本，最终上线下线以平台 `qs/admin` 的验收结论为准。

### 14. 沟通与升级

- 日常问题：平台项目群/平台管理员；
- 账号、邀请码、项目成员问题：平台 `admin`；
- 证据上传、状态、错误码：附请求路径、响应 JSON、`fixes`、时间、构建号；
- 被拒绝：看返回原因，等 `reopen`；
- 发现平台自身漏洞：立即停止测试，报告平台管理员；
- 发现被测系统高危漏洞：按授权范围停止扩大，保留最小证据，立即通知平台 `qs/admin`；
- 不要用聊天口头“通过”代替平台复核/签字。

### 15. 版本记录

| 日期 | 版本 | 说明 |
|---|---|---|
| 2026-12-16 | V1.0 | 初版：五类外部 AI、权限矩阵、API、证据、错误处理、安全边界；权限矩阵改为绿色 ✅/空框 ⬜/条件 ⚠️ 并细化到 4 张表 |

---

## 外部项目接入指南 V1.0

> 适用：把外部项目接入 AcceptanceHub，做体检、整改、修复证据提交、复核和验收。
> 平台入口：`http://100.123.200.48:18080/#/login`；API：`http://100.123.200.48:18080/api/v1`。
> 当前通过 Tailscale 访问，私网地址不暴露公网；跨网络先加入 Tailscale 或使用平台方提供的 VPN/HTTPS 入口。
>
> 平台管理员生成邀请码：`http://100.123.200.48:18080/#/external-access`
>
> 外部开发/黑盒/白盒/反对者/攻击者 AI 的详细操作见 `docs/外部项目AI使用指引_V1.0.md`。

### 一、接入前准备

平台管理员先准备：

1. 一个租户，例如 `T-EXT`；
2. 一个项目，例如 `EXT01`，并把项目挂到该租户；
3. 外部项目的角色账号：`dev`（开发）、`bb`（黑盒）、`wb`（白盒）、`rt`（红队）、`client`（甲方）；
4. 候选版本与 SHA256；
5. 测试环境地址、测试账号、测试数据和验收范围；
6. 内部复核人（`qs`）和签字人。

外部项目只提供自己的**被测系统测试账号**，用于 C 类运行态体检；它不能代替平台账号。平台账号由我们通过邀请码发放。

### 二、生成外部邀请码

管理员进入 `/#/external-access`：

1. 选择外部角色；
2. 选择租户和项目；
3. 选择有效期（24 小时 / 72 小时 / 7 天）；
4. 生成一次性邀请码；
5. 复制“接入包”发给外部项目负责人。

邀请码绑定角色、项目、租户，**只能使用一次**。外部注册成功后，服务端自动写入项目成员和租户成员，不需要管理员再手工加项目。

### 三、外部项目注册

外部人员打开 `/#/register`，填写：

- 用户名；
- 显示名称；
- 邀请码；
- 密码（至少 8 位）。

注册后登录，即可看到被绑定的项目。外部角色不能看到其他项目；跨项目访问返回 404。

### 四、修复证据提交

外部 `dev` 的标准路径：

1. 在“工单工作台”查看分配给自己的工单；
2. `ack` 认领，状态 `open → acked`；
3. 修复后上传证据：`POST /api/v1/evidence/upload`，字段 `project`、`candidate`、`target`、`file`；
4. 提交修复：`POST /api/v1/orders/{id}/submit`，字段 `before`、`after`、`command`、`evidence_sha`；
5. 等待内部 `qs` 复核。

`target` 必须是本项目已有工单（`WO-...`）或缺口（`F-...`）。证据必须绑定修复后的候选版本，不能复用旧候选或跨工单复用。

### 五、复核与签字

- `dev/bb/wb/rt` 只能上传/提交，不能 `verify`、`reopen`、`close`、`sign`；
- `qs/admin` 才能复核、退回、关闭、签字；
- `client` 只读，可写甲方意见；
- 签字人不能是同一候选的复核作者；
- 每条上传、提交、复核、签字都进入审计链。

### 六、当前边界

- 当前权限边界是**项目级**：外部成员加入项目后能看到该项目内的工单、缺口和证据。按单条缺口隔离尚未实现。
- 系统不自动扫描被测系统；证据由测试人员/测试脚本提交。
- 证据单文件上限 100MB，仅接收白名单类型（截图、日志、PDF、JSON、ZIP 等），不收可执行文件和脚本。
- 当前 1.0.0 仍是候选包；正式对外接入前先完成现网口令轮换、NAS 升级和独立验收。

### 七、接口清单

| 方法 | 路径 | 说明 |
|---|---|---|
| `GET` | `/api/v1/invites` | 管理员列出邀请码 |
| `POST` | `/api/v1/invites` | 创建绑定项目/租户的一次性邀请码 |
| `POST` | `/api/v1/invites/{code}/revoke` | 撤销未使用邀请码 |
| `POST` | `/api/v1/auth/register` | 外部使用邀请码注册 |
| `POST` | `/api/v1/evidence/upload` | 上传证据（multipart） |
| `POST` | `/api/v1/orders/{id}/ack` | 认领工单 |
| `POST` | `/api/v1/orders/{id}/submit` | 提交修复证据 |
| `POST` | `/api/v1/orders/{id}/verify` | qs/admin 复核 |

---

## AcceptanceHub 第三方接入指南 V1.0

> 适用对象：客户 IT / 开发负责人、客户方验收协调人。
> 适用版本：AcceptanceHub 1.0.0（以 `/api/v1/health` 返回的 `build_id` 为准）。
> 编制依据：`docs/企业级开发标准_V1.0.0.md` §2（功能与 UI）、§5（测试与验收）、§13（相对路径）；`docs/企业项目验收工作簿_AcceptanceHub_V1.0.0.xlsx` 的 `01_功能与UI完整性`、`03_验收与追溯`、`05_发布门禁`、`06_交付物`。
> 配套文件：`docs/外部项目AI使用指引_V1.0.md`、`本文 验收平台对外承诺清单 章节`、`scripts/onboard-tenant.ps1`、`scripts/export-handoff.ps1`。

---

### 0. 一页速览

AcceptanceHub 是一个**验收协作平台**：把「AI/开发方提交事实与证据 → 系统校验 → 验收方复核 → 签字/导出」做成可追溯的闭环。

它**是**：

- 项目、候选版本、工单、证据、复核、签字、审计链、交付资料导出的协作系统；
- 一个“结论以证据为准”的流程工具：没有证据不算通过，未验证项必须单列。

它**不是**：

- 不是自动代码扫描器（本机路径扫描脚本除外，见承诺清单）；
- 不是法律意义上的电子签名平台；
- 不是多语言国际化产品（当前界面与错误信息为中文）；
- 不是移动原生 App（只有浏览器页面）。

三种使用方式，按需选择：

| 方式 | 谁用 | 入口 | 前置条件 | 能拿到什么 |
|---|---|---|---|---|
| A. 网页直接用 | 开发 AI、白盒/黑盒 AI、验收方 | `http(s)://<平台地址>/#/login` | 账号 + 初始密码；浏览器；能访问平台端口 | 工单工作台、证据上传、复核、签字、审计 |
| B. 只读账号看结果 | 客户领导、甲方协调人 | 同上 | `client` 角色账号（只读） | 项目进度、工单状态、证据、报告页面；不能写、不能看审计 |
| C. API 接入 | 外部 AI / 客户开发团队 | `http(s)://<平台地址>/api/v1` | 账号 + `Authorization: Bearer <token>`；HTTPS（非本机时） | 与网页同一套数据与权限，可脚本化 |

> 三种方式共用同一套账号、项目边界、证据哈希与审计链，不存在“网页一套、API 另一套”。

---

### 1. 三种使用方式的准入条件

#### 1.1 网页直接用（推荐给人和外部 AI 的第一次接入）

| 项 | 要求 |
|---|---|
| 网络 | 能访问平台网页地址；本机默认 `http://127.0.0.1:18124`，跨机需反向代理/HTTPS（见 §4） |
| 账号 | 由开通方通过 `scripts/onboard-tenant.ps1` 发放；一人一号，不共用 |
| 角色 | `dev` / `wb` / `bb` / `qs` / `admin` 之一；`client` 只读 |
| 浏览器 | Chrome / Edge 近两年版本；需允许 JavaScript |
| 首次登录 | 用交付卡中的初始密码登录，随后立即改密（`设置与权限` 或 `POST /api/v1/auth/password`） |

#### 1.2 只读账号看结果

| 项 | 要求 |
|---|---|
| 账号角色 | `client`（甲方只读） |
| 能看 | 项目、候选、工单、证据元数据/原文、复核记录、签字记录、报告页面 |
| 不能看 | 审计日志（`/api/v1/audit*` 对 client 返回 403） |
| 不能做 | 任何写操作：建项目/候选/工单、上传证据、复核、签字、改成员 |
| 交付方式 | 只读账号与初始密码放在开通交付卡里；交付卡属于敏感资料，不要转发到群聊 |

#### 1.3 API 接入（推荐给外部 AI/自动化）

| 项 | 要求 |
|---|---|
| 认证 | `Authorization: Bearer <token>`；token 由 `POST /api/v1/auth/login` 获取 |
| 内容类型 | JSON 请求必须 `Content-Type: application/json`；证据上传必须 `multipart/form-data` |
| 传输 | 非本机访问必须 HTTPS；token 只放 Header，不放 URL |
| 项目边界 | token 只能访问自己参与的项目；越界一律 404（不暴露项目是否存在） |
| 令牌有效期 | 默认 7 天（服务端 `AH_TOKEN_TTL_HOURS` 可调）；退出用 `POST /api/v1/auth/logout` |
| 频率 | 当前无强制限流；请按“工单/证据”批量操作，不要高频轮询 |

> API 的完整端点与错误码以本指南 §7 和实际服务端为准。**不要按旧版设计文档里的“21 个端点”直接对接**：部分端点（如 `/facts`、`/findings`、`/reports`）尚未实现。

---

### 2. 五个角色能做什么、不能做什么

系统实际内置 6 个角色：`admin`、`qs`、`dev`、`wb`、`bb`、`client`。其中 `admin` 是平台运维角色，通常不发给客户；对外常用的是后 5 个。

| 能力 | admin（平台） | qs（验收方） | dev（开发AI） | wb（白盒AI） | bb（黑盒AI） | client（甲方） |
|---|---|---|---|---|---|---|
| 登录/看项目 | ✅ 全部项目 | ✅ 参与项目 | ✅ 参与项目 | ✅ 参与项目 | ✅ 参与项目 | ✅ 参与项目（只读） |
| 建项目/加成员 | ✅ | ✅ | ❌ | ❌ | ❌ | ❌ |
| 建租户（若已上线） | ✅ | ❌ | ❌ | ❌ | ❌ | ❌ |
| 登记候选版本 | ✅ | ✅ | ✅ | ✅ | ✅ | ❌ |
| 冻结候选 | ✅ | ✅ | ✅ | ✅ | ✅ | ❌ |
| 上传证据 | ✅（记为 qs） | ✅ | ✅ | ✅ | ✅ | ❌ |
| 下载/查看证据 | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ |
| 新建工单 | ✅ | ✅ | ❌ | ❌ | ❌ | ❌ |
| 认领/提交工单（ack/submit） | ✅ | ✅ | ✅ | ✅ | ✅ | ❌ |
| 复验/退回/重开（verify/reopen） | ✅ | ✅ | ❌ | ❌ | ❌ | ❌ |
| 写复核记录（reviewer≠author） | ✅ | ✅ | ✅ | ✅ | ✅ | ❌ |
| **签字（signature）** | ✅ | ✅ | ❌（页面无入口，按约定不得签字） | ❌（同左） | ❌（同左） | ❌ |
| 看审计日志 | ✅ 全部 | ✅ 全部 | ✅ 本人/本项目 | ✅ 本人/本项目 | ✅ 本人/本项目 | ❌ |
| 触发全链审计复核 | ✅ | ✅ | ❌ | ❌ | ❌ | ❌ |
| 备份查看/触发 | 查看+触发 | 查看 | ❌ | ❌ | ❌ | ❌ |

**边界说明（与系统行为一致）**：

1. `dev`/`wb`/`bb` 的能力是“提交事实与证据”，不是“下结论”。`submitted` 只代表“我改了”，`verified` 才代表“验收方复核过”。
2. **不能给自己签字**：签字页只对 `admin`/`qs` 开放；外部 AI 不应调用签字接口，验收方会按审计追责。
3. `client` 是严格只读：所有写接口返回 403；审计日志也返回 403。
4. 非项目成员访问项目内任何资源一律 404（不是 403），避免项目探测；被授权后才能看到。
5. **已知差异（交付前必须关闭）**：当前服务端的 `POST /api/v1/signatures` 只硬拦 `client`，对 `dev/wb/bb` 的角色拦截依赖前端路由与流程约束。实测 `dev` 账号在满足前置条件时可以直接调用该接口并写入签字（HTTP 200），这是服务端缺陷。在修复前，请用网络策略/账号管理确保外部 AI 不调用签字接口；承诺清单已把该项列为交付阻断项。

---

### 3. 从零到第一次验收的 10 步

以下命令以 `BASE=http://127.0.0.1:18124` 为例；跨机部署请换成 HTTPS 域名。Windows PowerShell 中 `curl` 是别名，请用 `curl.exe`。

#### 第 1 步：确认平台在线

- 界面：浏览器打开 `http://127.0.0.1:18124/api/v1/health`，应看到 JSON。
- 接口：

```bash
curl -sS "$BASE/api/v1/health"
```

预期：

```json
{"ok":true,"data":{"version":"1.0.0","build_id":"<构建号>","db":"ok","uptime_s":12}}
```

`build_id` 必须与交付包/前端显示的构建号一致；不一致时先不要开始验收（见 FAQ 8）。

#### 第 2 步：管理员登录，拿到 token

- 界面：打开 `/#/login`，输入账号/密码；成功后进入控制台，右上角显示当前角色。
- 接口：
```bash
curl -sS -X POST "$BASE/api/v1/auth/login" \
  -H "Content-Type: application/json" \
  -d '{"name":"admin","pass":"<管理员密码>"}'
```

预期：`data.token` 是 64 位十六进制字符串，`data.role=admin`，`data.projects` 是可见项目列表。

> 登录失败时 HTTP 仍可能是 200，但 `ok:false`，看 `code` 与 `fixes`。

#### 第 3 步：创建项目

- 界面：`项目与候选版本` → 新建项目；项目 ID 必须大写字母开头、2–16 位。
- 接口（admin/qs）：

```bash
curl -sS -X POST "$BASE/api/v1/projects" \
  -H "Authorization: Bearer $ADMIN_TOKEN" \
  -H "Content-Type: application/json" \
  -d '{"id":"CUST01","name":"客户系统","kind":"政企OA","form":"Web 后台"}'
```

预期：HTTP 200，`data.id=CUST01`，`data.my_role=owner`。重复建同一 ID 返回 409。

#### 第 4 步：开通账号（推荐用一键脚本）

在仓库根目录执行：

```powershell
.\scripts\onboard-tenant.ps1 -TenantName "某客户" -ProjectId "CUST01" -ProjectName "客户系统"
```

脚本会：admin 登录 → 建租户（若接口已上线）→ 建项目 → 建 `cust01-dev` / `cust01-wb` / `cust01-bb` / `cust01-client` 四个账号 → 加入租户与项目 → 输出交付卡（URL、账号、初始密码、邀请码、下一步）。

- 界面等价操作：`设置与权限` / `项目与候选版本` 里加成员（只对 admin/qs 开放）。
- 租户接口返回 501/404 时，脚本会明确提示“租户能力未上线，按单租户模式继续”，只建项目，不影响后续验收。

预期：四个账号各自能登录，`GET /api/v1/auth/me` 返回正确 `role`，`projects` 包含 `CUST01`。

> 注意：账号的项目范围在**登录时**写入 token。之后被加进新项目，必须**重新登录**（重新取 token）才能看到；旧 token 不会自动获得新项目。

#### 第 5 步：登记候选版本（开发/白盒/黑盒）

- 界面：`项目与候选版本` → `候选版本` → 新增（版本号 + SHA256 必填）。
- 接口：

```bash
curl -sS -X POST "$BASE/api/v1/candidates" \
  -H "Authorization: Bearer $DEV_TOKEN" \
  -H "Content-Type: application/json" \
  -d '{"id":"C-CUST01-100","project":"CUST01","version":"1.0.0","sha256":"<64位十六进制>","built_at":"2026-12-10","env":{"os":"Windows 11","browser":"Chrome 131"}}'
```

预期：HTTP 200，`data.status=draft`。同项目同版本重复登记返回 409；`sha256` 非 64 位十六进制返回 422。

#### 第 6 步：冻结候选

- 界面：`项目与候选版本` → `候选版本` → 对应行点“冻结”；状态变为 `frozen`。
- 接口：

```bash
curl -sS -X POST "$BASE/api/v1/candidates/C-CUST01-100/freeze" \
  -H "Authorization: Bearer $DEV_TOKEN"
```

预期：`data.status=frozen`。冻结后要改内容必须换新候选版本；签字前置校验要求候选已冻结。

#### 第 7 步：验收方建工单

- 界面：`工单工作台` → 新建工单；必填 `title`，可选 `severity`（P0–P3）、`assignee_role`（dev/wb/bb/qs/admin）、`reproduce`、`actual`、`expected`、`acceptance`、`evidence_required`。
- 接口（仅 qs/admin）：

```bash
curl -sS -X POST "$BASE/api/v1/orders" \
  -H "Authorization: Bearer $QS_TOKEN" \
  -H "Content-Type: application/json" \
  -d '{"project":"CUST01","title":"登录接口返回 500","severity":"P0","module":"账号","assignee_role":"dev","reproduce":["curl -sS -X POST $BASE/api/v1/auth/login"],"actual":"HTTP 500","expected":"HTTP 200 且 ok:true","acceptance":["登录成功返回 token"],"evidence_required":["before","after","command","sha256"]}'
```

预期：HTTP 200，`data.status=open`，`data.id` 形如 `WO-CUST01-0001`。

#### 第 8 步：开发 AI 认领 → 上传证据 → 提交

- 界面：`工单工作台` → 找到工单 → “认领”；在证据上传区选候选、上传文件；再点“提交”，填 before/after/command/evidence_sha。
- 接口：
```bash
# 8.1 认领（open -> acked）
curl -sS -X POST "$BASE/api/v1/orders/WO-CUST01-0001/ack" \
  -H "Authorization: Bearer $DEV_TOKEN" \
  -H "Content-Type: application/json" -d '{}'

# 8.2 上传证据（服务端复算 SHA256；candidate 必填）
SHA=$(sha256sum ./evidence.png | cut -d' ' -f1)
curl -sS -X POST "$BASE/api/v1/evidence/upload" \
  -H "Authorization: Bearer $DEV_TOKEN" \
  -F "project=CUST01" \
  -F "candidate=C-CUST01-100" \
  -F "target=WO-CUST01-0001" \
  -F "sha256=$SHA" \
  -F "file=@./evidence.png"

# 8.3 提交（四个字段缺一不可）
curl -sS -X POST "$BASE/api/v1/orders/WO-CUST01-0001/submit" \
  -H "Authorization: Bearer $DEV_TOKEN" \
  -H "Content-Type: application/json" \
  -d '{"before":"HTTP 500","after":"HTTP 200 {\"ok\":true}","command":"curl -sS -X POST $BASE/api/v1/auth/login","evidence_sha":"<上一步返回的 sha256>","note":"修复空指针"}'
```

预期：`ack` 后 `status=acked`；`submit` 后 `status=submitted`。`submit` 的 `evidence_sha` 必须在证据库中存在且属于本项目，否则 422。

#### 第 9 步：验收方复核（review + verify）

- 界面：`工单工作台` → “复验/退回”；`测试资料与证据` → `复核记录` 写复核。
- 接口：
```bash
# 9.1 写复核记录：reviewer 必须≠author，evidence 要含哈希/命令/数字
curl -sS -X POST "$BASE/api/v1/reviews" \
  -H "Authorization: Bearer $QS_TOKEN" \
  -H "Content-Type: application/json" \
  -d '{"project":"CUST01","subject":"C-CUST01-100","author":"<开发AI的uid>","reviewer":"<验收方uid>","method":"复跑命令 + 比对 SHA256","evidence":"sha256=<64位>；curl 复跑返回 ok:true","verdict":"一致"}'

# 9.2 复验工单（submitted -> verified/rejected）
curl -sS -X POST "$BASE/api/v1/orders/WO-CUST01-0001/verify" \
  -H "Authorization: Bearer $QS_TOKEN" \
  -H "Content-Type: application/json" \
  -d '{"result":"verified","note":"按提交命令复跑通过"}'
```

预期：`review` 返回 `RV-CUST01-0001`；`verify` 后 `status=verified`。`result=rejected` 时工单进入 `rejected`，需要 qs/admin 先 `reopen` 才能再次提交。

#### 第 10 步：签字前置校验 → 签字 → 导出交付资料

- 界面：`签字与快照` → 选候选 → 刷新预检；五项全绿后签字。`一页纸报告/验收单` 页面当前是演示数据，正式交付以导出的 zip 为准。
- 接口：
```bash
# 10.1 服务端重算五条准入条件
curl -sS "$BASE/api/v1/signatures/precheck?project=CUST01&candidate=C-CUST01-100" \
  -H "Authorization: Bearer $QS_TOKEN"

# 10.2 全部 signable=true 后签字
curl -sS -X POST "$BASE/api/v1/signatures" \
  -H "Authorization: Bearer $QS_TOKEN" \
  -H "Content-Type: application/json" \
  -d '{"project":"CUST01","candidate":"C-CUST01-100","kind":"accept","verdict":"pass","note":"验收通过"}'
```

签字五条硬门槛（服务端重算，不信任前端）：

1. 候选存在、属于该项目且 `status=frozen`；
2. 未闭环 P0 工单数 = 0；
3. 已 `submit` 未 `verified` 的工单数 = 0；
4. 候选证据数 > 0，且每条 submit 引用的 `evidence_sha` 都能在同候选证据中查到；
5. 签字人 ≠ 该候选复核记录的 `author`。

签字成功后导出：

```powershell
.\scripts\export-handoff.ps1 -Project CUST01 -Out artifacts/handoff -DbPath <平台数据库路径>
```

产物：`项目信息.json`、`工单列表.csv`、`证据清单.csv`、`审计摘要.txt`、`只读账号说明.md`，并打成 zip。

---

### 4. 网络与部署要求

#### 4.1 端口与进程

| 形态 | 默认监听 | 说明 |
|---|---|---|
| 源码/便携版后端 | `127.0.0.1:18124` | 默认只回环，不触发 Windows 防火墙提示 |
| 前端开发服务器 | `127.0.0.1:5173` | 仅开发用，代理到后端 |
| 容器/NAS 部署 | 容器内 `8080`，仅绑 `127.0.0.1` | 对外由 NAS 反向代理 `5443`/TLS 终结 |
| 对外 HTTPS | `443` 或客户指定端口 | 由 nginx/Caddy/网关做 TLS，后端本身不带 TLS |

后端默认只监听回环（`--host 127.0.0.1`）。确需局域网直连时才用 `--host 0.0.0.0`，并显式放行入站 TCP 端口：

```powershell
# 以管理员执行；端口按实际修改
netsh advfirewall firewall add rule name="AcceptanceHub 18124" dir=in action=allow protocol=TCP localport=18124
```

> 策略托管机器需 IT 在域级别放行；更推荐“只暴露 443，反代到 127.0.0.1:18124”，不要直接暴露后端端口。

#### 4.2 反向代理（HTTPS）

- 必须做：TLS 1.2+、HSTS、`X-Forwarded-Proto`；`/api/` 反代到后端；前端静态文件由 nginx 提供。
- 上传：证据单文件上限 100 MB，服务端 multipart 上限约 112 MB。nginx 需 `client_max_body_size 120m;`（仓库自带 NAS 配置当前是 64m，传大文件前要调大）。
- 超时：后端读写超时 30 秒；大文件/慢网络把 `proxy_read_timeout`、`proxy_send_timeout` 调到 120 秒以上。
- 参考配置：`packaging/nginx-nas.conf`、`packaging/nginx-docker.conf`；步骤见 `packaging/NAS部署步骤.md`。
- CORS：当前服务端返回 `Access-Control-Allow-Origin: *`，这**不是**安全边界；生产建议前后端同源（nginx 反代），不要依赖 CORS 做权限。

#### 4.3 防火墙与网络策略

| 需求 | 建议 |
|---|---|
| 客户只访问网页/API | 只放行 443（或反代端口）；后端 18124/8080 只绑回环 |
| 外部 AI 跨网访问 | 走 VPN/零信任网关或反代 + IP 白名单；不要直接暴露 SQLite 文件 |
| 证据上传 | 允许 `multipart/form-data`；代理不要缓冲整个请求（或把缓冲上限调大） |
| Windows 防火墙弹窗 | 按部署文档的 Windows 防火墙说明处理 |

#### 4.4 数据目录与备份

- 数据库：启动参数 `--db` 指定；源码默认 `data/accepthub.db`，开发脚本常用 `artifacts/dev/accepthub.db`。
- 证据：`AH_DATA_DIR/blobs/<sha前2位>/<sha256>`，默认 `data/blobs/`。
- 备份：`GET/POST /api/v1/ops/backups`（admin 可触发，qs 可查看；以接口是否返回 200 为准），产物在 `artifacts/backups/`。
- 容器：数据库/证据卷挂载到持久化目录；`docker-compose.yml` 默认命名卷，见 `packaging/NAS部署步骤.md`。

---

### 5. 数据与合规

#### 5.1 证据存在哪

| 数据 | 位置 | 说明 |
|---|---|---|
| 业务元数据 | SQLite（`--db` 指定） | 项目、候选、工单、证据元数据、复核、签字、审计 |
| 证据原文 | `data/blobs/<前2位>/<sha256>` | 内容寻址；同内容只存一份；服务端复算 SHA256 |
| 审计链 | SQLite `audit_event` | append-only，哈希链；`GET /api/v1/audit/verify` 复核 |
| 导出包 | `artifacts/handoff/*.zip` | 由 `scripts/export-handoff.ps1` 生成 |
| 备份 | `artifacts/backups/*.db` | 全量单文件快照；增量备份暂不支持 |

#### 5.2 谁能看

- **项目成员**：按项目边界可见；非成员访问一律 404。
- **client（甲方只读）**：可看项目/工单/证据/报告页面；**不能看审计日志**、不能写。
- **审计日志**：admin/qs 全量；dev/wb/bb 仅本人或自己参与项目的记录；client 403。
- **证据原文**：需要登录 + 项目权限；不要把带 token 的下载链接转发给未登录的人。

#### 5.3 保留多久

- 当前**没有自动过期/自动删除**。保留期由合同约定，默认建议：项目期 + 验收后 12 个月；有争议/审计要求时延长。
- 备份保留份数与周期由运维策略决定；当前只提供全量备份，不提供自动清理。
- 审计链是 append-only：**删除业务数据不会删除历史审计记录**；如合同要求“彻底删除”，需走线下介质销毁并保留删除动作的审计说明。

#### 5.4 如何导出

```powershell
.\scripts\export-handoff.ps1 -Project CUST01 -Out artifacts/handoff -DbPath <数据库路径>
```

导出内容：项目信息（含成员/候选）、工单列表、证据清单（含 SHA256 与 verify 结果）、审计摘要（事件数/尾哈希/链路结论）、只读账号说明。zip 内文件清单会在命令输出中逐条列出。

#### 5.5 如何申请删除

1. 客户以书面形式（邮件/工单）向验收方提交删除范围：项目、账号、证据、备份、导出包。
2. 验收方先导出并确认交付资料已归档，再禁用账号、撤销令牌。
3. 停止服务后，由运维删除对应数据库、`data/blobs` 中该项目的证据、备份与导出包；保留删除动作说明。
4. 审计链中的历史记录按合同与合规要求处理；平台不提供“删除单条审计”的功能，避免破坏链。

#### 5.6 客户责任

- 证据中不得包含明文口令、token、身份证号、银行卡号等敏感信息；上传前自行脱敏。
- 账号一人一号；人员变动及时禁用。
- 平台不做内容病毒扫描/DLP；证据类型白名单只限制扩展名，不保证内容安全。
- 平台当前不提供静态加密（磁盘加密由客户/运维负责）。

---

### 6. 常见问题（8 条）

#### Q1. 登录不上：提示“账号不存在/密码错误/账号已锁定”

- 登录失败时 HTTP 可能是 200，但 `ok:false`；看 `code`：
  - `ACC-401-002`：账号不存在或密码错误；
  - `ACC-401-005`：连续失败 5 次锁定 15 分钟；
  - `ACC-403-001`：账号被禁用。
- 处理：核对账号大小写与密码；等待锁定结束；联系管理员重置密码（`scripts/reset-password.py` 或服务端运维）。
- 邀请码注册失败：邀请码一次性、有有效期；`ACC-403-002` 表示无效/已用/过期，向管理员重新索取。

#### Q2. 打开项目提示 404 / 看不到项目

- 非项目成员一律 404（不是 403），这是防探测设计。
- 处理：让 admin/qs 用 `POST /api/v1/projects/{id}/members` 把你加入项目；若已上线租户，还要确认你是租户成员且项目已挂到该租户。
- 刚被加进项目时**重新登录**再试：token 的项目范围是登录时写入的，旧 token 不会自动包含新项目。
- 确认 `GET /api/v1/auth/me` 的 `projects` 是否包含该项目。

#### Q3. 上传证据返回 422

常见原因与处理：

| 返回/现象 | 原因 | 处理 |
|---|---|---|
| `缺少 candidate` | 证据没挂候选版本 | 先登记候选，再用候选 ID 上传 |
| `空文件（0 字节）` | 文件为空 | 换真实非空文件；0 字节没有证明力 |
| `证据类型不在白名单` | 扩展名不允许 | 允许 png/jpg/pdf/txt/log/json/zip/mp4 等；可执行文件/脚本不收 |
| `SHA256 与客户端声明不一致` | 文件被改过或声明错 | 重新计算 `sha256sum`，或省略声明让服务端计算 |
| `相同内容已绑定其他候选` | 同 sha 已用于别的候选 | 换文件，或复用原证据记录 |
| `candidate 不存在或不属于该项目` | 候选 ID/项目不匹配 | 用本项目候选 ID |

#### Q4. 上传返回 413 / 代理返回 413

- 单文件上限 100 MB（服务端业务限制）；multipart 上限约 112 MB。
- nginx/NAS 反代默认限制可能更小（仓库 NAS 配置为 64m），需调大 `client_max_body_size`。
- 处理：压缩/拆分证据；或让运维调整反代上限。当前不支持分片上传。

#### Q5. 提交工单返回 422：`evidence_sha` 不存在/不属于该项目

- `submit` 要求 `before`、`after`、`command`、`evidence_sha` 四个字段都非空。
- `evidence_sha` 必须是 64 位十六进制，且该证据已在**同一项目**上传；跨项目证据不能用。
- 处理：先 `POST /api/v1/evidence/upload` 拿 `sha256`，再提交；不要手写/伪造哈希（会返回 `ACC-422-002`）。

#### Q6. 复验返回 403 或 409

- 403：`dev/wb/bb` 不能 `verify/reopen`，只能用 qs/admin 令牌。
- 409：状态不合法。`verify` 只允许 `submitted → verified/rejected`；`reopen` 只允许 `rejected → open`。
- 处理：先 `GET /api/v1/orders/{id}` 看当前 `status`；按状态机操作。

#### Q7. 审计链报错 / `AUDIT CHAIN BROKEN`

- 先看 `GET /api/v1/audit/verify` 的 `broken_at` 与 `problems`：常见是 `prev_hash 断裂`、`哈希不匹配`、`seq 不连续`。
- 可能原因：数据库被手工改过、恢复了旧库、并发写导致链断（历史缺陷）、或用错数据库文件。
- 处理：停止写入，保留现场；用 `python scripts/verify-audit.py --db <库> --json` 交叉验证；不要删审计行“修复”；联系平台维护方。链断期间导出的资料必须在审计摘要中如实标注。

#### Q8. 版本不匹配 / 连不上 / 端口被占用

- 版本：`/api/v1/health` 的 `build_id` 必须与交付包、前端构建号一致；不一致先重新部署，不要开始验收。
- 连不上：确认后端监听地址（默认 `127.0.0.1:18124`）、防火墙、反代；跨机不能用 `127.0.0.1` 访问。
- 端口被占用：后端启动会明确报错退出（不会静默换端口）；停掉占用进程或改 `--port`。
- 前端显示“未连接后端/离线演示”：说明 API 不可达；离线演示数据不能用于真实验收。

---

### 7. 附录

#### 7.1 已实现端点（以实际服务端为准）

| 分类 | 方法/路径 | 权限 |
|---|---|---|
| 健康 | `GET /api/v1/health` | 免登录 |
| 鉴权 | `POST /auth/register`、`POST /auth/login`、`GET /auth/me`、`POST /auth/logout`、`POST /auth/password` | 注册需邀请码 |
| 项目 | `GET/POST /projects`、`GET /projects/{id}`、`GET/POST/DELETE /projects/{id}/members...` | 写：admin/qs |
| 候选 | `GET/POST /candidates`、`GET /candidates/{id}`、`POST /candidates/{id}/freeze` | 写：非 client |
| 工单 | `GET/POST /orders`、`GET /orders/{id}`、`POST /orders/{id}/(ack|submit|verify|reopen)` | 建/verify：admin/qs |
| 交接单 | `GET/POST /handovers`、`POST /handovers/{id}/ack` | 建：dev/admin；ack：wb/bb |
| 测试资料 | `GET/POST /cases`、`POST /cases/import`、`GET/POST /envs`、`GET/POST /runs` | 写：非 client |
| 证据 | `POST /evidence/upload`、`GET /evidence/{id}`、`GET /evidence/{id}/content`、`GET /evidence/{id}/verify` | 上传：非 client |
| 复核 | `GET/POST /reviews` | 写：非 client；reviewer≠author |
| 签字 | `GET /signatures/precheck`、`GET/POST /signatures` | 页面：admin/qs；client 写 403 |
| 审计 | `GET /audit`、`GET /audit/verify`、`GET /audit/{seq}` | admin/qs 全量；dev/wb/bb 受限；client 403 |
| 运维 | `GET /ops/health`、`GET /ops/metrics`（免登录）、`GET/POST /ops/backups` | 备份：admin/qs |
| 租户（若上线） | `GET/POST /tenants`、`GET/POST/DELETE /tenants/{id}/members...`、`GET/POST /tenants/{id}/projects` | 平台 admin / 租户 owner |
| 配额（未上线） | `GET /quota` | 当前返回 501 |

#### 7.2 错误体格式

```json
{"ok":false,"error":"人话","code":"ACC-422-001","fixes":["可执行的下一步","再一条"]}
```

看到 `fixes` 请按条处理；只有 `error` 没有 `fixes` 的响应视为需要反馈的缺陷。

#### 7.3 相关文件

- `docs/外部项目AI使用指引_V1.0.md`：外部开发/黑盒/白盒/反对者/攻击者 AI 使用指引。
- `本文 验收平台对外承诺清单 章节`：能做/不做/已知限制。
- `scripts/onboard-tenant.ps1`：一键开通。
- `scripts/export-handoff.ps1`：导出交付资料。
- `packaging/NAS部署步骤.md`：NAS/Docker 部署。
- `docs/交付与运维.md`：NAS Docker Compose 项目部署与面板注册。

---

*版本 V1.0 · 2026-12-10 · 与代码/接口不一致时，以实际服务端返回和本文为准，并在交付记录中登记差异。*

---

## AcceptanceHub 对外承诺清单 V1.0

> 用途：给客户/第三方一个**诚实的能力边界**，避免过度承诺。
> 适用版本：AcceptanceHub 1.0.0（以 `/api/v1/health` 的 `build_id` 为准）。
> 判定原则：**结论以证据为准；无证据不算通过；未验证项必须单列。**
> 编制依据：`docs/企业级开发标准_V1.0.0.md` §2/§5/§13；`docs/企业项目验收工作簿_AcceptanceHub_V1.0.0.xlsx` 的 `03_验收与追溯`、`05_发布门禁`、`06_交付物`。

---

### 0. 先给结论

AcceptanceHub 当前可以承担：

- 项目 / 候选版本 / 成员的项目边界管理；
- 工单 `open→acked→submitted→verified/rejected` 状态机；
- 证据上传与服务端 SHA256 复算；
- 复核记录（`reviewer ≠ author`）；
- 审计哈希链与全链复核；
- 交付资料导出（项目/工单/证据/审计摘要，zip）；
- 网页 + API 两种接入；客户只读账号。

AcceptanceHub 当前**不能**承担：

- 自动代码扫描、代码质量/安全扫描（本机路径扫描脚本除外）；
- 多语言、移动原生 App、第三方登录（SSO）；
- 法律意义上的电子签名；
- 高可用/水平扩展/对象存储；
- 自动数据保留期与合规删除；
- 服务端生成的正式验收报告/验收单（当前页面为演示数据）；
- 配额/计费（接口 501）。

> 如果销售/售前需要一句话：**“这是一个以证据为中心的验收协作与追溯平台，不是自动测试平台，也不是电子签章平台。”**

---

### 1. 能做（已具备，可验收）

| 能力 | 具体表现 | 怎么证明（可复核） | 边界/前置 |
|---|---|---|---|
| 项目与成员 | 建项目、加/移除成员（软删除）、deny-by-default | `POST /api/v1/projects`、`POST /projects/{id}/members`；非成员访问 404 | 建项目/加成员仅 admin/qs |
| 候选版本 | 版本 + SHA256 登记、冻结、重复 409 | `POST /candidates`、`POST /candidates/{id}/freeze`；`GET /candidates?project=` | 候选 ID 必填；同项目同版本唯一 |
| 工单状态机 | `open→acked→submitted→verified`；`submitted→rejected→open` | `POST /orders/{id}/(ack|submit|verify|reopen)`；409 拒绝非法转移 | 建单/verify/reopen 仅 admin/qs；dev/wb/bb 只能 ack/submit |
| 证据上传 | 服务端复算 SHA256；0 字节/超 100MB/类型白名单拒收；同项目同候选同内容幂等（跨候选 409） | `POST /evidence/upload`；`GET /evidence/{id}/verify` 返回 `match=true` | 必须挂候选；不接受可执行文件/脚本 |
| 证据下载 | 按项目权限下载原文；响应头带 SHA256 | `GET /evidence/{id}/content`（`X-Evidence-Sha256`） | 需登录 + 项目成员 |
| 复核 | `reviewer ≠ author`；`verdict ∈ {一致,不一致,无法判定}`；evidence 需含哈希/命令/数字 | `POST /reviews`；422 拒绝自审 | 非 client 可写；建议 author/reviewer 用 uid |
| 签字 | 服务端重算五条准入；写 `signature` + 审计 | `GET /signatures/precheck`；`POST /signatures` | 页面仅 admin/qs；见 §4 已知限制 1 |
| 审计链 | append-only 哈希链；全链复核返回事件数/尾哈希/断裂点 | `GET /audit/verify`；`python scripts/verify-audit.py --db <库> --json` | client 不可见；dev/wb/bb 仅本人/本项目 |
| 交付导出 | 项目信息/工单/证据清单/审计摘要/只读说明 + zip | `scripts/export-handoff.ps1`；zip 内文件清单 | 只读；需 admin 令牌 |
| 运维备份 | 全量单文件备份（VACUUM INTO）、SHA256、审计 | `POST /ops/backups`（admin）、`GET /ops/backups`（admin/qs） | 单节点；无增量 |
| 健康/监控 | `/health` 带 `build_id`；`/ops/health` 自检；Prometheus 文本 | `GET /api/v1/health`、`GET /api/v1/ops/health`、`GET /ops/metrics` | `/ops/metrics` 免登录，仅计数/状态 |
| 网页接入 | 登录、项目、候选、工单、测试资料、复核、签字、审计、导出 | 浏览器实际走查；`scripts/smoke-pages.py` | 中文界面；需后端在线 |
| API 接入 | JSON + Bearer；统一 `{ok,data}` / `{ok,error,code,fixes}` | 本文档与《第三方接入指南》的 curl 序列 | 非本机必须 HTTPS |
| 多租户（条件具备） | 租户/成员/项目挂载 API | `GET /api/v1/tenants` 返回 200 即已上线；501/404 即未上线 | 以实际部署为准；未上线时按单租户 |
| 一键开通 | 租户（若上线）+ 项目 + 四账号 + 邀请码 + 交付卡 | `scripts/onboard-tenant.ps1`；实跑输出与交付卡 | 需要数据库/邀请码依赖（脚本会提示） |

---

### 2. 暂不做（明确不在当前范围）

| 不做的事 | 当前状态 | 替代/说明 |
|---|---|---|
| 自动扫描代码 | ❌ 没有集成 SAST/DAST/依赖漏洞扫描 | 仅提供本机路径/文件清单扫描脚本 `scripts/scan-path.py`（文件 SHA256 + secrets/net/debug 等规则命中，不执行被测文件），不是完整代码质量/安全扫描 |
| 自动执行测试 | ❌ 不调度 pytest/Selenium/Playwright | 外部 AI/测试方自行执行，把命令与输出作为证据上传 |
| 多语言 | ❌ 界面/错误信息中文 | 需要英文界面需另行开发/定制 |
| 移动原生 App | ❌ 只有浏览器页面 | 手机浏览器可访问，但不是原生 App |
| 第三方登录（SSO/OIDC/SAML/LDAP） | ❌ 只有本地账号 + 邀请码 | 账号由开通脚本/管理员创建；无企业目录集成 |
| 法律电子签名/CA 签章 | ❌ 只是内部确认签字（记录人/时间/依据） | 需要法律效力请接第三方电子签平台 |
| 正式验收报告/验收单生成 | ⚠️ 页面存在，但标注“演示数据，非真实验收结论” | 当前以 `export-handoff.ps1` 导出的四类资料 + 人工报告为准 |
| 服务端报告 API | ❌ 旧契约里的 `/reports` 未实现 | 不要按旧契约承诺；导出 zip 是当前交付方式 |
| 配额/计费 | ❌ `GET /api/v1/quota` 返回 501 | 不承诺套餐、用量、账单 |
| 租户管理网页 | ⚠️ API 可能已上线，网页管理未确认 | 以 `GET /api/v1/tenants` 与页面实际为准；通常用开通脚本 |
| 对象存储/高可用/水平扩展 | ❌ SQLite 单节点 + 本地 blob 目录 | 单机/小团队可用；大并发/容灾需另行架构 |
| 增量/差异备份 | ❌ 只有全量单文件备份 | 定期全量 + 异地复制由运维做 |
| 自动保留期/自动删除 | ❌ 无 TTL、无自动清理 | 按合同人工执行；见《接入指南》§5 |
| 内容病毒扫描/DLP | ❌ 只校验扩展名与大小 | 客户上传前自行脱敏/杀毒 |
| 静态加密/字段级加密 | ❌ 未内置 | 依赖磁盘/卷加密与操作系统权限 |
| 实时通知/消息推送 | ❌ 无服务端推送 | 以页面刷新/轮询为准；消息中心页面不代表服务端推送 |
| 限流/防刷 | ❌ 无强制限流 | 依赖网络层/反代；不要高频轮询 |
| 幂等键/ETag/If-Match | ❌ 旧契约里的并发控制未完全实现 | 以当前状态机 409 与数据库唯一约束为准 |
| `/facts`、`/findings`、`/packs`、`/binding` 等旧契约端点 | ❌ 未实现或仅部分实现 | 不要按旧版“21 端点”做集成承诺 |

---

### 3. 判定口径（写进合同/验收单的硬话）

#### 3.1 通过

一条验收项同时满足以下条件，才可写“通过”：

1. 对应工单状态为 `verified`（不是 `submitted`）；
2. 证据存在且 `GET /evidence/{id}/verify` 返回 `match=true`；
3. 复核记录存在，且 `reviewer ≠ author`；
4. 需要签字时，`GET /signatures/precheck` 的 `signable=true` 且签字人是 qs/admin；
5. 该结论能在审计链中追到 actor/action/target/时间。

#### 3.2 不通过

出现任一条即“不通过”或“暂不能判定”：

- P0 未闭环；
- 证据缺失、0 字节、SHA256 不匹配、跨项目复用；
- `submitted` 但未 `verified`；
- 复核人 = 提交人（自审）；
- 签字人 = 该候选复核 author；
- 审计链断裂且未查明原因。

#### 3.3 未验证项（必须单列）

- 没有证据的项：写“未验证”，不得写成“通过”；
- 没有复跑命令的项：写“未验证（缺可复跑命令）”；
- 环境不匹配（版本/OS/浏览器不同）：写“未验证（环境不一致）”；
- 不可测项（如无源码无法做代码覆盖）：写“不可测”，并说明原因；
- 豁免项：必须记录豁免人、原因、到期日，到期未复审自动回到“未验证”。

#### 3.4 可以直接用的结论模板

```text
本次验收候选：<项目>/<候选ID>/<版本>/<SHA256>
通过项：<N> 条（均为 verified + 证据 match=true + 复核 reviewer≠author）
不通过项：<M> 条（P0 未闭环 <a>；证据缺失/不一致 <b>；未复核 <c>）
未验证项：<K> 条（逐条列出，不计入通过率）
签字：<qs/admin 姓名/账号>，时间 <服务端时间>，依据哈希 <basis/audit 尾哈希>
结论：□ 通过  □ 有条件通过（条件与期限见附页）  □ 不通过
```

---

### 4. 已知限制与交付前必须处理项

> 以下不是“功能列表”，是**会影响第三方使用的真实缺口**。交付前请逐条确认。

| # | 限制 | 影响 | 当前处理 | 交付前要求 |
|---|---|---|---|---|
| 1 | `POST /api/v1/signatures` 服务端仅硬拦 `client`，`dev/wb/bb` 的签字拦截依赖前端路由/流程 | 外部 AI 若绕过页面直接调 API，**实测在满足前置条件时可成功写入签字（HTTP 200）** | 页面 `/signatures` 仅 admin/qs；审计可追责 | **必须修复服务端角色校验**，或在网络/账号层禁止外部 AI 访问签字接口；未关闭前不得宣称“代码层强制不能签字”，也不得把外部 AI 接入签字范围 |
| 2 | 一页纸报告/验收单页面为演示数据 | 客户可能误把页面当正式结论 | 页面已标注“演示数据，非真实验收结论” | 对外交付以 `export-handoff.ps1` 的 zip + 人工签署文件为准；不要截图当验收单 |
| 3 | 租户能力取决于部署版本 | 旧二进制返回 501/404；新代码可能已上线 | `onboard-tenant.ps1` 自动探测并降级 | 交付前跑 `GET /api/v1/tenants` 记录实际状态；未上线就按单租户说明 |
| 4 | 配额/计费未实现（501） | 无法做套餐/用量承诺 | 无 | 不写“按量计费/配额管理” |
| 5 | 无证据列表 API | 第三方无法直接分页拉“项目全部证据” | `export-handoff.ps1` 通过审计事件枚举 + 逐条 verify | 需要证据清单时用导出脚本；不要承诺“证据列表接口” |
| 6 | 审计全链复核仅 admin/qs；client 不可见 | 甲方无法自助复核审计链 | 由验收方导出 `审计摘要.txt` | 合同里写明“审计摘要随交付资料提供” |
| 7 | CORS 当前为 `*` | 不是安全边界；任意站点可发起带 token 的请求（token 仍需窃取） | 依赖 token 与项目边界 | 生产用同源反代；不要把 CORS 当权限控制 |
| 8 | 无强制限流 | 高频轮询可能压垮单节点 | 无 | 外部 AI 约定轮询间隔；反代层限流 |
| 9 | SQLite 单节点 + 本地 blob | 不支持多实例/对象存储/容灾 | 备份 + 单机部署 | 大客户/高可用场景需另行评估，不要承诺 |
| 10 | 无自动保留期/删除 | 合规删除需人工 | 按《接入指南》§5 流程 | 合同中约定保留期与删除责任 |
| 11 | `AGENTS.md` 记录的 MED-01..12 未全绿 | 按项目基线，未全绿前不得交黑盒/白盒 | 以工作簿 `04_测试与缺陷`/`05_发布门禁` 为准 | **交付前必须把阻断项清零或由客户书面豁免**；本清单不替代门禁 |

---

### 5. 可以说 / 不可以说（对外口径）

| 可以说 | 不可以说 |
|---|---|
| “工单有状态机，提交与复验分离” | “AI 提交就算通过” |
| “证据由服务端复算 SHA256” | “上传了文件就一定有证明力” |
| “审计链可复核，能定位断裂点” | “审计链能证明业务结论正确” |
| “支持项目边界，非成员 404” | “支持细粒度字段级权限” |
| “提供客户只读账号” | “客户可以自助看审计/改结论” |
| “可导出项目/工单/证据/审计摘要 zip” | “可自动生成正式验收报告/验收单” |
| “支持 API 接入，有 curl 示例” | “支持 SSO/多语言/移动 App” |
| “租户能力以实际接口为准” | “一定支持多租户/配额/计费” |
| “内部确认签字，可追溯” | “法律意义上的电子签名” |
| “单节点可备份/可恢复” | “高可用/容灾/水平扩展” |

---

### 6. 交付前检查清单

- [ ] `/api/v1/health` 的 `build_id` 与交付包/前端一致。
- [ ] `python scripts/verify-audit.py --db <库> --json` 返回 `AUDIT CHAIN OK`（或差异已登记）。
- [ ] `scripts/onboard-tenant.ps1` 在目标实例实跑通过，交付卡四账号可登录、角色正确、项目可见。
- [ ] `scripts/export-handoff.ps1` 实跑通过，zip 内 5 个文件齐全，证据清单 `verify_match=true`。
- [ ] 已知限制 1（签字角色校验）已修复或有等效网络/账号隔离，并在交付记录中写明。
- [ ] 已知限制 11（MED-01..12）按工作簿 `05_发布门禁` 处理完毕，或客户书面豁免。
- [ ] 客户已阅读《第三方接入指南》《外部项目AI使用指引》，并确认账号/网络/数据合规责任。

---

### 7. 变更与支持

- 本清单随版本更新；能力变化必须同步更新版本号与 `build_id`。
- 对外承诺以**本清单 + 实际接口返回**为准；口头承诺、旧版契约文档、演示页面均不构成承诺。
- 发现能力与清单不一致时，先登记差异，不要用“应该可以”回答客户。

---

*版本 V1.0 · 2026-12-10 · 配套：`本文 第三方接入指南 章节`、`docs/外部项目AI使用指引_V1.0.md`、`scripts/onboard-tenant.ps1`、`scripts/export-handoff.ps1`。*

---
