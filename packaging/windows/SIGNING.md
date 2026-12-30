# RenameHub Windows 代码签名说明（DEP-012 / SEC-004）

| 项 | 内容 |
|---|---|
| 适用版本 | `0.1.0`（版本唯一来源：仓库根 `VERSION`） |
| 脚本 | `scripts/sign-windows-release.ps1` |
| 证据目录 | `artifacts/release/signing-verification/<时间戳>/` |
| 当前状态 | **未签名测试包（`unsigned-test`）**：仓库/本机均无正式代码签名证书；正式发布前必须使用受信任证书签名 |
| 关联 | `packaging/windows/README.md`、`packaging/windows/UPGRADE-DOWNGRADE.md`、`docs/04-M0验证计划_V1.0.md`（SEC-004、PKG-006/008）、`artifacts/release/release-manifest.json`（`signing` 段） |

> **重要：本文件与 `scripts/sign-windows-release.ps1` 只完成“签名就绪 + 流程验证”。当前 `artifacts/win/` 下的 4 个包仍是未签名测试包，不是正式发布包。** 自签名测试证书产生的签名**不是**正式发布签名，相关输出一律标注 `TEST CERTIFICATE - NOT A RELEASE SIGNATURE` / `test_only=true` / `release_signature=false`，不得对外冒充已签名发布。

## 1. 当前包体的签名状态（2026-12-30）

`artifacts/win/`（18:11–18:27 构建，二进制提交 `2b278be` + `842e0c0` 的 MSI 同版本升级元数据修复）：

| 产物 | 类型 | PE 签名检查 | Authenticode | 说明 |
|---|---|---|---|---|
| `RenameHub-0.1.0-setup.exe` | NSIS 安装包 | 无签名（`pe_has_signature=false`） | NotSigned | 未签名测试包 |
| `RenameHub-0.1.0-portable.exe` | 单文件便携 | 无签名 | NotSigned | 未签名测试包 |
| `RenameHub-0.1.0.msi` | MSI | 不适用（MSI 容器） | NotSigned | 未签名测试包 |
| `RenameHub-0.1.0-win-x64-portable.zip` | ZIP 便携 | 不适用（ZIP 容器） | 不适用 | ZIP 内可执行文件未签名；ZIP 本身无 Authenticode 签名 |
| `RenameHub.exe` / `rh-hub.exe` / `rh-service.exe` / `RenameHubShellExt.dll` | 包内可执行组件 | 无签名 | NotSigned | 需随包签名 |

未签名标识在以下位置如实记录：

- `artifacts/release/release-manifest.json`：`signing.status=unsigned-test`，`packages[].pe_has_signature`，`warnings`。
- `SBOM/cyclonedx.json`：Windows 包组件带 `renamehub:signing_status=unsigned-test`。
- `README.md`、`packaging/windows/README.md`、`THIRD_PARTY_LICENSES.md` 与本文。
- 注意：**当前包文件名不含 `-unsigned` 后缀**（安装包文件名由版本/构建脚本决定，本轮未改构建脚本）。识别未签名测试包请以 manifest/SBOM/README 与 `Get-AuthenticodeSignature` 结果为准；正式发布前必须改为已签名包并重生成清单。

## 2. 正式证书要求（由发布负责人/用户提供）

| 项 | 要求 |
|---|---|
| 证书类型 | 公开受信任 CA 签发的 **Authenticode 代码签名证书**（OV 或 EV；EV 可加速 SmartScreen 信誉建立） |
| 密钥 | RSA ≥ 3072 位或 ECDSA P-256；**优先硬件令牌 / HSM / 云签名（如 Azure Trusted Signing、DigiCert KeyLocker）**，私钥不可导出、不落仓库/日志/截图/证据 |
| EKU | Code Signing（`1.3.6.1.5.5.7.3.3`） |
| 摘要算法 | SHA-256（`/fd SHA256`），禁止 SHA-1 |
| 时间戳 | RFC 3161 时间戳（默认 `http://timestamp.digicert.com`，`/td SHA256`）；正式发布**必须**带时间戳 |
| 有效期 | 证书在签名日有效；时间戳使签名在证书过期后仍可验证 |
| 主体信息 | 与发布主体一致的公司/组织名称；正式发布前由发布负责人核对证书 Subject 与发布主体 |
| 私钥保管 | 仅在签名机/签名服务可用；不写入仓库、`.env`、脚本、日志、证据；不导出 PFX 到仓库 |
| 吊销/续期 | 记录证书序列号/指纹与到期日；吊销或换证后重签全部包并换新候选 |

## 3. 签名对象与顺序

正式发布时，建议按“先内部组件、后安装包”的顺序签名（签名会改变文件哈希，必须在最终包体上签名）：

1. 内部可执行文件：`RenameHub.exe`、`rh-hub.exe`、`rh-service.exe`、`RenameHubShellExt.dll`（以及安装包内其他 PE 组件）。
2. 安装包：`RenameHub-<版本>-setup.exe`、`RenameHub-<版本>-portable.exe`、`RenameHub-<版本>.msi`。
3. ZIP 便携：Authenticode 不能直接签 ZIP；如需签名，应签名 ZIP 内的 PE 文件后重新打包（并重算 `SHA256SUMS.txt`），或同时提供已签名安装包。
4. 签名后必须：更新 `artifacts/win/SHA256SUMS.txt` → 重跑 `scripts/release-sbom.ps1` → 重跑 `scripts/release-manifest.ps1` → 重跑 `scripts/release-evidence.ps1` → 在签名包上重跑安装/升级/卸载验证。

> 当前 `scripts/build-windows-packages.ps1` 不会自动签名；签名由发布负责人在构建完成后显式执行。**不要覆盖 `artifacts/win/` 正式产物**，除非发布负责人明确决定并已备份原包/哈希。

## 4. 使用 `scripts/sign-windows-release.ps1`

脚本要求 Windows PowerShell 5.1+、Windows SDK 的 `signtool.exe`（自动查找 `Windows Kits\10\bin\*\x64\signtool.exe`，或 `-SignToolPath`）。脚本只读本地文件，除时间戳外不联网，不读取 `.env`/含密文件。

### 4.1 自签名测试证书流程验证（无需正式证书）

```powershell
# 完整流程：生成自签名测试证书 -> 复制并签名 0.1.0 包/组件副本 -> 时间戳 -> 验证 -> 清理测试证书
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action TestFlow
```

- 默认**不修改** `artifacts/win/`：签名副本输出到 `build/signing/<时间戳>/signed/`（git 忽略，非发布交付物）。
- 证书：`CN=RenameHub TEST ONLY - NOT FOR RELEASE (self-signed)`，仅存于 `Cert:\CurrentUser\My`，**私钥不导出**；公钥 `.cer` 写入证据目录。
- 验证：`signtool verify /pa /v /tw` + `Get-AuthenticodeSignature`；自签名证书默认链不受信任（`UnknownError` 属预期），脚本会**临时**把测试证书加入 `LocalMachine\Root` 完成链验证，随后立即删除并复查恢复 `UnknownError`（需要管理员；`-NoTrustStore` 可跳过该步）。
- 原始文件完整性：脚本记录签名前后 SHA256 与 PE 签名状态，证明 `artifacts/win` 与 `build/bin` 原文件未被修改。
- 结束默认删除测试证书（`-KeepTestCert` 可保留；`-Action CleanupTestCert -AllTestCerts` 清理）。脚本只处理主题含 `RenameHub TEST ONLY` 的证书，**不会**动其他证书（例如 `CN=RenameHub`）。

单独执行各步：

```powershell
# 仅生成测试证书（证据目录记录指纹/有效期/公钥证书）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action NewTestCert

# 用指定证书（证书存储中的指纹）签名副本
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action Sign -CertificateThumbprint <THUMBPRINT> -ConfirmReleaseSigning

# 用 PFX 签名副本（密码建议交互输入；不要写进脚本/证据）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action Sign -PfxPath <PFX> -PfxPassword <PASSWORD> -ConfirmReleaseSigning

# 校验已签名文件
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action Verify -Files .\build\signing\<时间戳>\signed\*

# 清理测试证书 / 列出测试证书
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action CleanupTestCert -AllTestCerts
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action ListTestCerts
```

### 4.2 正式签名（证书到位后）

```powershell
# 1) 先签副本验证流程与证书链（不覆盖 artifacts/win）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action Sign `
  -CertificateThumbprint <THUMBPRINT> -OutputDir .\build\signing\release -ConfirmReleaseSigning

# 2) 校验
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action Verify -Files .\build\signing\release\*

# 3) 由发布负责人决定是否原地签名正式产物（会改变 artifacts/win 文件；必须显式双开关）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action Sign `
  -CertificateThumbprint <THUMBPRINT> -InPlace -AllowFormalArtifactOverwrite -ConfirmReleaseSigning
```

`-InPlace` 会修改 `artifacts/win` 原文件并使其与现有 `SHA256SUMS.txt`/manifest 不一致；执行后必须重新生成 `SHA256SUMS.txt`、SBOM、manifest、证据并重跑安装验证。**未获得发布负责人明确同意时不要使用 `-InPlace`。**

### 4.3 直接使用 signtool 的等价命令

```powershell
$signtool = 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\signtool.exe'

# 签名（SHA-256 + RFC 3161 时间戳）
& $signtool sign /fd SHA256 /sha1 <THUMBPRINT> /tr http://timestamp.digicert.com /td SHA256 `
  .\build\signing\release\RenameHub-0.1.0-setup.exe

# 校验（默认 Authenticode 策略 + 要求时间戳）
& $signtool verify /pa /v /tw .\build\signing\release\RenameHub-0.1.0-setup.exe

# PowerShell 原生校验
Get-AuthenticodeSignature .\build\signing\release\RenameHub-0.1.0-setup.exe |
  Format-List Status, StatusMessage, SignerCertificate, TimeStamperCertificate
```

## 5. 本次流程验证结果（2026-12-30 19:05–19:10，开发机 Windows 11 26200）

| 项 | 结果 |
|---|---|
| 命令 | `powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\sign-windows-release.ps1 -Action TestFlow` |
| 证书 | 自签名测试证书 `CN=RenameHub TEST ONLY - NOT FOR RELEASE (self-signed)`，RSA 2048，30 天；`test_only=true`、`release_signature=false` |
| 签名文件 | 7/7 成功：`RenameHub-0.1.0-setup.exe`、`RenameHub-0.1.0-portable.exe`、`RenameHub-0.1.0.msi`、`RenameHubShellExt.dll`、`rh-hub.exe`、`rh-service.exe`、`RenameHub.exe` |
| 时间戳 | 7/7 成功（`http://timestamp.digicert.com`，`/td SHA256`，DigiCert 时间戳证书） |
| 链验证 | 临时信任测试证书后：`signtool verify /pa /v` exit 0、`Get-AuthenticodeSignature=Valid`；移除信任后恢复 `UnknownError`（自签名预期） |
| 测试证书清理 | 已从 `Cert:\CurrentUser\My` 移除；`LocalMachine\Root` 复查不存在 |
| 原始文件 | 7 个原文件 SHA256 前后一致、PE 签名状态仍为未签名；`artifacts/win` 未被修改 |
| 签名副本 | `build/signing/20261230-190519/signed/`（仅流程验证，**不是发布包**） |
| 证据 | `artifacts/release/signing-verification/20261230-190519/`（`summary.md`、`signing-record.json`、`test-certificate-public-*.cer`、`SHA256SUMS.txt`） |
| 备注 | 运行期间工作区 dirty（第 2 轮并行开发中，70 个未提交路径）；证据记录 `repo HEAD=842e0c0` 与 dirty 状态。正式签名必须基于最终提交重建后的包体。 |

## 6. 签名验证步骤（发布前检查清单）

1. `Get-AuthenticodeSignature` 对每个 `.exe`/`.msi` 返回 `Status=Valid`；`signtool verify /pa /v /tw` 返回 0。
2. 签名者 Subject 为发布主体，证书链到受信任根；`TimeStamperCertificate` 存在且时间戳可验证。
3. 签名文件 SHA256 与 `SHA256SUMS.txt`、`release-manifest.json` 一致。
4. 在签名包上重跑：MSI/NSIS 安装 → 服务/右键/本机 Web → 同版本重装/修复 → 卸载/残留 → 便携/ZIP 启动。
5. 更新 `release-manifest.json` 的 `signing` 段（证书 Subject/指纹/序列号/有效期、时间戳、验证结果、`status` 由 `unsigned-test` 更新为已签名状态）；SBOM/证据同步刷新。
6. 平台候选冻结后不再改动包体；换证/重签必须换新候选。

## 7. 限制与风险（不得写成已通过）

- **当前无正式证书**：`signing.status=unsigned-test`；SmartScreen/AV 对未签名包可能提示“未知发布者”；不能用自签名测试证书代表正式签名。
- 自签名测试证书仅验证流程；未验证 EV/OV 证书、硬件令牌/HSM/云签名、证书吊销（OCSP/CRL）与时间戳服务器故障回退。
- 时间戳依赖网络；离线环境需内网 TSA，脚本默认仅使用 `-TimestampUrl` 指定的服务器；`-NoTimestamp` 结果不适用于正式发布。
- MSI 签名可用 signtool 完成（本次已验证），但 MSI 内部文件与 MSI 容器是两层签名；正式发布应同时签内部 PE 与 MSI。
- ZIP 不能直接 Authenticode 签名；本次未对 ZIP 内文件签名/重打包。
- 未在 Windows 10 22H2 上验证签名包安装/升级；未验证 360/Defender 对签名包的行为。
- 签名只证明发布者身份与完整性，不替代 SBOM/许可证审查、安装验证与平台验收；`verify/close/sign` 由平台 `qs/admin` 完成。
