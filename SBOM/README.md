# SBOM 目录说明

| 项 | 内容 |
|---|---|
| 产品 | RenameHub 0.1.0（M0） |
| 格式 | CycloneDX 1.5 JSON |
| 生成脚本 | `scripts/release-sbom.ps1`（只读本地文件；不联网；不读取 `.env`/含部署口令文件） |
| 规范文件 | `cyclonedx.json` |
| 校验文件 | `cyclonedx.json.sha256` |
| 许可证清单 | 仓库根 `THIRD_PARTY_LICENSES.md`（草稿，需法务复核） |
| 快照 | `artifacts/release/sbom-<utc>.json`、`artifacts/release/licenses-<utc>.md`（由脚本写入） |
| 审查状态 | **草稿，未经法务复核；不构成法律意见或合规结论** |

## 生成

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\release-sbom.ps1
```

可选参数：

- `-SkipDocker`：跳过 Docker 镜像检查/组件（不调用 `docker.exe`）。
- `-SkipLicenses`：只生成 SBOM，不写 `THIRD_PARTY_LICENSES.md`。
- `-NoSnapshot`：不写 `artifacts/release/sbom-*.json` / `licenses-*.md` 快照。
- `-GeneratedAt <ISO8601>`：覆盖生成时间（用于可复现实验；serialNumber 每次运行仍会变化）。
- `-OutDir <dir>`、`-SnapshotDir <dir>`、`-Version <x.y.z>`：覆盖默认路径/版本。

## 覆盖范围

- 本产品组件：C++ Hub、Windows 服务、Shell 扩展、Go 控制面、Vue SPA、Electron 壳、Windows 安装包、Docker/Web 包。
- C++ 第三方头文件：cpp-httplib、nlohmann/json、doctest（以 `engine/third_party` 实际为准；`picosha2` 未使用）。
- 派生数据：`engine/src/pinyin_data.inc`（标注来自 pypinyin 0.56.0；仓库未附上游许可证原文）。
- 系统组件：Windows SDK `winsqlite3`（不随包分发）。
- Go 模块：`services/control-plane/go.mod` + `go.sum`（运行时 + 测试依赖）；许可证优先读取本地 Go 模块缓存。
- Node 包：`apps/web`、`apps/desktop` 的 `package.json` + `package-lock.json`（含 `license` 字段）；`electron` 单独列在运行时。
- Electron / Chromium / Node 运行时：Electron 45.8.2、Chromium 156.0.8078.159、嵌入 Node 24.24.0；`LICENSES.chromium.html` 为 Chromium 第三方通知集合。
- Docker 镜像：`renamehub-control-plane:0.1.0`、`renamehub-postgres:16-alpine`，以及基础镜像 `golang:1.27.5-bookworm`、`debian:bookworm-slim`、`postgres:16-alpine`（digest 来自本地 Docker 元数据或 tar `index.json`）。
- 非代码素材：登录背景、校徽、图标等 8 个文件（来源/授权未记录，`NOASSERTION`）。

## 已知边界

- 未逐层枚举容器镜像内的全部 OS 包；未逐项枚举 `LICENSES.chromium.html` 中的全部第三方组件。
- 未做源码级版权/嵌入式代码片段扫描。
- 未做漏洞扫描（SBOM 不是漏洞报告）。
- 产品自身未声明 `LICENSE`；按 `NOASSERTION` 处理。
- Node 包角色由直接依赖/`dev` 标记推断；构建期包（含 MPL-2.0 lightningcss）不预期随运行时 bundle 分发，但需以实际安装包内容核对。
- 许可证结论以 `THIRD_PARTY_LICENSES.md` 为准；未知/未验证项已单列，需法务复核。

## 备注

- 不要手工修改 `cyclonedx.json`；修改依赖/构建后重新运行脚本。
- 已冻结候选不应随意复跑（`generated_at`、快照、manifest 哈希都会变化）；包体/清单变化必须换新候选。
- `release-manifest.json` 记录本 SBOM 的路径、SHA256、组件数与快照路径。
