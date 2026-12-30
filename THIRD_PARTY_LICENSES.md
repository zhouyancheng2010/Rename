# RenameHub 第三方依赖与许可证清单（草稿）

| 项 | 内容 |
|---|---|
| 生成时间 | 2026-12-30T19:44:02+08:00 |
| 产品版本 | 0.1.0（来源：`VERSION`） |
| Git 提交 | `842e0c0b25ef88106ac595c0750f0db6235f563d`（2026-12-30T18:40:00+08:00） |
| 工作区 | 有未提交改动（95 个文件） |
| 对应 SBOM | `SBOM/cyclonedx.json`（SHA256 `6e803c36d4d5769e7a98b2b90b5643311198b30058f6b33d2cdccd65242b4d55`） |
| 审查状态 | **草稿，未经法务复核；不构成法律意见或合规结论** |
| 生成脚本 | `scripts/release-sbom.ps1`（只读本地文件，不联网，不读取 `.env`/含部署口令文件） |

> **重要声明**：本清单由脚本根据仓库内的许可证文件、Go 模块缓存、`package-lock.json` 元数据、Electron 本地运行时与 Docker 本地镜像元数据自动汇总，**不是法律意见**，也**不代表已通过许可证审查**。未知/未验证项已明确列出；正式发布前必须由法务/合规负责人复核，确认许可证义务（尤其是容器基础镜像、Chromium 第三方组件、校徽/校园图片素材与派生数据）。
>
> 覆盖范围：本产品组件、C++ 第三方头文件、派生数据、Go 模块（`go.mod` + `go.sum`）、Node 包（`apps/web`、`apps/desktop`）、Electron/Chromium/Node 运行时、Docker 镜像（含基础镜像）与非代码素材。**未**逐层枚举容器镜像内的全部 OS 包，也**未**逐项枚举 `LICENSES.chromium.html` 中的全部第三方组件；这些需要结合镜像/Chromium 通知文件单独复核。

## 1. 摘要

| 类别 | 组件数 | 许可证状态/说明 |
|---|---:|---|
| 本产品组件（含安装包/Docker 包） | 12 | 项目自身未声明 LICENSE；按未声明/NOASSERTION 处理，需法务确认产品许可条款 |
| C++ 第三方头文件 | 3 | MIT（已核对本地 LICENSE 文件）；doctest 仅测试用、不随包分发 |
| 派生数据（拼音表） | 1 | 上游 pypinyin 0.56.0 报告为 MIT，但仓库未附许可证原文；**需确认并补充声明** |
| Windows SDK 系统组件（winsqlite3） | 1 | 系统组件、不随包分发；需确认 Microsoft SDK 条款 |
| Go 模块 | 11 | 运行时模块均为 MIT/BSD-3-Clause；go.sum 中的测试依赖为 MIT/ISC/BSD-3-Clause/MIT AND Apache-2.0 |
| Node 包（运行时/打包相关） | 46 | 声明许可证为 MIT/BSD-2-Clause/BSD-3-Clause/ISC/Apache-2.0 等；详见第 6 节 |
| Node 包（构建/测试） | 67 | 含 MPL-2.0（lightningcss，构建期）；不预期随应用运行时分发，但需以实际 bundle 核对 |
| Electron / Chromium / Node 运行时 | 3 | Electron MIT、Node MIT、Chromium BSD-3-Clause；Chromium 第三方组件见 `LICENSES.chromium.html`，**需法务复核** |
| Docker 镜像（含基础镜像） | 5 | 镜像内容为混合许可证（OS 包、PostgreSQL 等）；未逐层枚举，**需法务复核** |
| 非代码素材（图片/图标） | 8 | 来源/授权未记录，**未知，需法务复核**；校徽/校园图片在正式发布前必须确认授权或替换 |

### 1.1 需要明确复核的事项

1. **产品自身许可证未声明**：仓库根目录无 `LICENSE` 文件；产品分发条款需由项目方/法务确认。
2. **校徽/校园图片/图库素材**：`login-bg.jpg`、`pku-emblem-*.png` 等来源与授权未记录；`artifacts/login-candidates/`（当前 14 个文件，仅内部选型、未随包分发）同样无授权记录。正式发布前需确认授权或替换为中性素材。
3. **拼音表派生数据**：`engine/src/pinyin_data.inc` 标注由 pypinyin 0.56.0 生成；仓库未附上游许可证原文。需确认许可证并保留声明，或替换数据来源。
4. **Electron/Chromium 第三方组件**：`LICENSES.chromium.html` 是完整通知集合，包含大量第三方组件；本清单仅列出 Electron/Chromium/Node 顶层，需法务按通知文件复核。
5. **容器基础镜像**：`golang:1.27.5-bookworm`（构建期）、`debian:bookworm-slim`（运行时）、`postgres:16-alpine`（随包交付）包含 OS 包与 PostgreSQL 等混合许可证；未逐层枚举，需复核分发义务（如 GPL/LGPL 组件、源代码提供义务等）。
6. **构建/测试期 Node 包**：`lightningcss`（MPL-2.0）、TypeScript（Apache-2.0）、Playwright（Apache-2.0）、Vite 等为构建/测试依赖，不预期随运行时 bundle 分发；需以实际安装包内容/`apps/web/dist` 与 Electron 打包结果核对。
7. **GPL/AGPL 核查口径**：在已读取的应用运行时依赖声明中，未发现 GPL/AGPL 组件；但这只是基于声明元数据的初步筛查，不构成法律结论。容器镜像/Chromium/OS 组件可能包含 GPL/LGPL 等组件，必须由法务确认。
8. **SBOM 边界**：未做源码级扫描（如文件头版权、嵌入式代码片段）；`winsqlite3` 为系统库；未枚举容器镜像内全部包与 Chromium 全部第三方组件。

## 2. 本产品组件

| 组件 | 版本 | 角色 | 路径/产物 | SHA256 | 许可证 | 备注 |
|---|---|---|---|---|---|---|
| RenameHub central control plane (Go rh-server) | 0.1.0 | control-plane | `build/bin/control-plane/` | `245b19ffd173b17c835a6d7361b93bed374e9d0fd157a325b3bd6023503c388d` | NOASSERTION（项目未声明） | First-party component; product license not declared. Docker image digest is listed separately. |
| RenameHub desktop shell (Electron) | 0.1.0 | desktop-shell | `apps/desktop` | — | NOASSERTION（项目未声明） | First-party source; Electron runtime and Chromium are listed separately. |
| RenameHub Docker/Web bundle (images tar + Synology compose) | 0.1.0 | docker-web-bundle | `artifacts/docker-synology/renamehub-docker-0.1.0` | `b2871f129d919200af1ad5fa0fcdacaa4098322dc677ae51c3e2425a3c891e32` | NOASSERTION（项目未声明） | docker-compose.yml and DEPLOY-NOTES.txt contain generated deployment passwords. They are hashed only, never copied into this SBOM, and must NOT be uploaded to the acceptance platform; deliver a redacted/no-secret template instead. |
| RenameHub Local Hub (C++ engine + HTTP hub) | 0.1.0 | hub | `build/bin/Release/rh-hub.exe` | `f710bbda547f204f63ca931e70f7fe91ca8c12e2992fb0851cdc1ba9e4abb27e` | NOASSERTION（项目未声明） | First-party component. No project LICENSE file is present in the repository; product licensing terms must be confirmed by legal review. |
| RenameHub MSI installer | 0.1.0 | installer-msi | `artifacts/win/RenameHub-0.1.0.msi` | `9f7fd179a119d3faf1e101ff0ae81951eb873c571421707bd379944b1e9f89ac` | NOASSERTION（项目未声明） | Unsigned test package; not for formal release. Built artifact listed with SHA-256; see release-manifest.json for provenance. |
| RenameHub NSIS installer (setup.exe) | 0.1.0 | installer-nsis | `artifacts/win/RenameHub-0.1.0-setup.exe` | `15d976dcd86fd0ea3071c9bd15ff143021c8bf208b284579ed19018e274ff2ef` | NOASSERTION（项目未声明） | Unsigned test package; not for formal release. Built artifact listed with SHA-256; see release-manifest.json for provenance. |
| RenameHub single-file portable (portable.exe) | 0.1.0 | installer-portable-single | `artifacts/win/RenameHub-0.1.0-portable.exe` | `0d19d822e3cc37a5859a557054a864215ce5c065cd6021bed14793d1341c73b6` | NOASSERTION（项目未声明） | Unsigned test package; not for formal release. Built artifact listed with SHA-256; see release-manifest.json for provenance. |
| RenameHub ZIP portable | 0.1.0 | installer-portable-zip | `artifacts/win/RenameHub-0.1.0-win-x64-portable.zip` | `ecb078b506c88e98bd3a2ad1e0e328cb58d4c3935138447d1f018449e9fd67ff` | NOASSERTION（项目未声明） | Unsigned test package; not for formal release. Built artifact listed with SHA-256; see release-manifest.json for provenance. |
| RenameHubAgent Windows service (rh-service) | 0.1.0 | service | `build/bin/Release/rh-service.exe` | `41ea61c55a1016941c573f4e577ab858a16431d7e1062215f0b9d6bee01c7428` | NOASSERTION（项目未声明） | First-party component; product license not declared. |
| RenameHubShellExt (classic Explorer context menu) | 0.1.0 | shell-extension | `build/bin/Release/RenameHubShellExt.dll` | `bbb3cb2d5d36c44678740b373c268a1745f3a5de3e3668c7e4c9e8f7febdfb49` | NOASSERTION（项目未声明） | First-party component; product license not declared. |
| RenameHub first-party source inventory (round-1 modules, scripts and packaging) | 0.1.0 | source-inventory | `engine/src; engine/include; services/control-plane; apps/web/src; apps/desktop; scripts; packaging` | — | NOASSERTION（项目未声明） | Source inventory for traceability; not a build artifact and not distributed in the packages. |
| RenameHub web workbench (Vue 3 SPA) | 0.1.0 | web-spa | `apps/web/dist` | `8a24b72efc880c0f726396fb4095eb185a949ce01b6de7795cfd2e73115e737c` | NOASSERTION（项目未声明） | First-party component; built assets under apps/web/dist; product license not declared. |

> 安装包与 Docker 包的完整 SHA256、大小、构建时间与来源见 `artifacts/release/release-manifest.json`。`docker-compose.yml` 与 `DEPLOY-NOTES.txt` 含部署口令，**不随本清单分发**，仅记录哈希。

## 3. C++ 第三方依赖

| 组件 | 版本 | 许可证 | 来源 | 本地证据 | 备注 |
|---|---|---|---|---|---|
| cpp-httplib | 0.73.0 | MIT | https://github.com/yhirose/cpp-httplib | `engine/third_party/httplib/LICENSE` | Header-only HTTP server/client used by the local hub. |
| nlohmann/json | 3.12.0 | MIT | https://github.com/nlohmann/json | `engine/third_party/nlohmann/LICENSE.MIT` | JSON API and rule parsing. |
| doctest | 2.5.3 | MIT | https://github.com/doctest/doctest | `engine/third_party/doctest/LICENSE.txt` | Unit test framework; not redistributed in the application package. |

> 说明：`picosha2` 未在 `engine/third_party/` 或构建脚本中使用；SHA-256 由 Windows BCrypt/系统实现提供（`engine/src/local_hub.cpp`）。如后续引入 `picosha2` 或其它头文件库，需同步更新 `engine/third_party/README.md`、SBOM 与本清单。

## 4. 派生数据与系统组件

| 组件 | 版本 | 许可证 | 状态 | 本地路径 | 备注 |
|---|---|---|---|---|---|
| pinyin_data.inc (single-character toneless pinyin table) | 0.56.0 | MIT (upstream-reported; not verified locally) | needs-verification | `engine/src/pinyin_data.inc` | Generated from pypinyin 0.56.0 according to the file header. No upstream LICENSE file is bundled in this repository; confirm the upstream license and include the required notice, or replace the table. |
| Windows SDK winsqlite3 (system component) | Windows 10/11 SDK | NOASSERTION | system-component | `engine/third_party/README.md` | System component from the Windows SDK; not redistributed with RenameHub. Confirm Microsoft SDK redistribution terms; Linux builds will link a distribution SQLite instead. |

## 5. Go 模块（`services/control-plane`）

来源：`services/control-plane/go.mod`、`services/control-plane/go.sum`；许可证证据优先读取本地 Go 模块缓存中的 `LICENSE*` 文件，缓存不可用时使用已核对过的映射。

| 模块 | 版本 | 范围 | 许可证 | 证据 | 备注 |
|---|---|---|---|---|---|
| `github.com/davecgh/go-spew` | v1.1.1 | go.sum-only | ISC | go-module-cache:github.com/davecgh/go-spew@v1.1.1/LICENSE | Present in go.sum (test/transitive graph) but not required by go.mod; not linked into the shipped rh-server binary. |
| `github.com/pmezard/go-difflib` | v1.0.0 | go.sum-only | BSD-3-Clause | go-module-cache:github.com/pmezard/go-difflib@v1.0.0/LICENSE | Present in go.sum (test/transitive graph) but not required by go.mod; not linked into the shipped rh-server binary. |
| `github.com/stretchr/testify` | v1.11.1 | go.sum-only | MIT | go-module-cache:github.com/stretchr/testify@v1.11.1/LICENSE | Present in go.sum (test/transitive graph) but not required by go.mod; not linked into the shipped rh-server binary. |
| `gopkg.in/yaml.v3` | v3.0.1 | go.sum-only | MIT AND Apache-2.0 | go-module-cache:gopkg.in/yaml.v3@v3.0.1/LICENSE | Present in go.sum (test/transitive graph) but not required by go.mod; not linked into the shipped rh-server binary. |
| `github.com/jackc/pgpassfile` | v1.0.0 | indirect | MIT | go-module-cache:github.com/jackc/pgpassfile@v1.0.0/LICENSE | Indirect dependency from go.mod. |
| `github.com/jackc/pgservicefile` | v0.0.0-20240606120523-5a60cdf6a761 | indirect | MIT | go-module-cache:github.com/jackc/pgservicefile@v0.0.0-20240606120523-5a60cdf6a761/LICENSE | Indirect dependency from go.mod. |
| `github.com/jackc/pgx/v5` | v5.14.1 | direct | MIT | go-module-cache:github.com/jackc/pgx/v5@v5.14.1/LICENSE | Direct dependency from go.mod. |
| `github.com/jackc/puddle/v2` | v2.2.4 | indirect | MIT | go-module-cache:github.com/jackc/puddle/v2@v2.2.4/LICENSE | Indirect dependency from go.mod. |
| `golang.org/x/crypto` | v0.62.0 | direct | BSD-3-Clause | go-module-cache:golang.org/x/crypto@v0.62.0/LICENSE | Direct dependency from go.mod. |
| `golang.org/x/sync` | v0.25.0 | indirect | BSD-3-Clause | go-module-cache:golang.org/x/sync@v0.25.0/LICENSE | Indirect dependency from go.mod. |
| `golang.org/x/text` | v0.45.0 | indirect | BSD-3-Clause | go-module-cache:golang.org/x/text@v0.45.0/LICENSE | Indirect dependency from go.mod. |

## 6. Node 包

来源：`apps/web/package.json`/`package-lock.json`、`apps/desktop/package.json`/`package-lock.json`（`license` 字段）；角色由直接依赖/`dev` 标记推断。`electron` 在 `apps/desktop` 中为 devDependency 但实际随桌面端分发，已单独列在第 7 节。

### 6.1 运行时/打包相关（scope=required）

| 包 | 版本 | 应用 | 角色 | 许可证 | 备注 |
|---|---|---|---|---|---|
| `@babel/helper-string-parser` | 7.29.20 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. Build/compile-time package; not expected in the shipped runtime bundle, but confirm with a bundle-composition check. |
| `@babel/helper-validator-identifier` | 7.29.20 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. Build/compile-time package; not expected in the shipped runtime bundle, but confirm with a bundle-composition check. |
| `@babel/parser` | 7.29.21 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. Build/compile-time package; not expected in the shipped runtime bundle, but confirm with a bundle-composition check. |
| `@babel/types` | 7.29.20 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. Build/compile-time package; not expected in the shipped runtime bundle, but confirm with a bundle-composition check. |
| `@ctrl/tinycolor` | 4.3.2 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@element-plus/icons-vue` | 2.3.2 | web | runtime | MIT | Declared in package-lock.json (web); role=runtime-direct. |
| `@floating-ui/core` | 1.8.1 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@floating-ui/dom` | 1.8.1 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@floating-ui/utils` | 0.2.13 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@jridgewell/sourcemap-codec` | 1.6.0 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@popperjs/core` | 2.11.8 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@types/lodash` | 4.17.28 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@types/lodash-es` | 4.17.12 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@types/web-bluetooth` | 0.0.21 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@vue/compiler-core` | 3.5.48 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. Build/compile-time package; not expected in the shipped runtime bundle, but confirm with a bundle-composition check. |
| `@vue/compiler-dom` | 3.5.48 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. Build/compile-time package; not expected in the shipped runtime bundle, but confirm with a bundle-composition check. |
| `@vue/compiler-sfc` | 3.5.48 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. Build/compile-time package; not expected in the shipped runtime bundle, but confirm with a bundle-composition check. |
| `@vue/compiler-ssr` | 3.5.48 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. Build/compile-time package; not expected in the shipped runtime bundle, but confirm with a bundle-composition check. |
| `@vue/devtools-api` | 6.6.4 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@vue/reactivity` | 3.5.48 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@vue/runtime-core` | 3.5.48 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@vue/runtime-dom` | 3.5.48 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@vue/server-renderer` | 3.5.48 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@vue/shared` | 3.5.48 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@vueuse/core` | 15.0.0 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@vueuse/metadata` | 15.0.0 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `@vueuse/shared` | 15.0.0 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `async-validator` | 4.2.5 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `csstype` | 3.2.4 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `dayjs` | 1.11.23 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `element-plus` | 2.14.10 | web | runtime | MIT | Declared in package-lock.json (web); role=runtime-direct. |
| `entities` | 7.0.1 | web | t | BSD-2-Clause | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `estree-walker` | 2.0.2 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `lodash` | 4.18.1 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `lodash-es` | 4.18.1 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `lodash-unified` | 1.0.3 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `magic-string` | 0.30.21 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `memoize-one` | 6.0.0 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `nanoid` | 3.3.20 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `normalize-wheel-es` | 1.2.0 | web | t | BSD-3-Clause | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `picocolors` | 1.1.1 | web | t | ISC | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `postcss` | 8.5.35 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. Build/compile-time package; not expected in the shipped runtime bundle, but confirm with a bundle-composition check. |
| `source-map-js` | 1.3.0 | web | t | BSD-3-Clause | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `vue` | 3.5.48 | web | runtime | MIT | Declared in package-lock.json (web); role=runtime-direct. |
| `vue-component-type-helpers` | 3.4.5 | web | t | MIT | Declared in package-lock.json (web); role=transitive-runtime-or-build. |
| `vue-router` | 4.6.5 | web | runtime | MIT | Declared in package-lock.json (web); role=runtime-direct. |

### 6.2 构建/测试依赖（scope=optional，不预期随运行时 bundle 分发）

| 包 | 版本 | 应用 | 角色 | 许可证 | 备注 |
|---|---|---|---|---|---|
| `@electron/get` | 5.1.1 | desktop | b | MIT | Declared in package-lock.json (desktop); role=build-test. |
| `@electron-internal/extract-zip` | 1.0.11 | desktop | b | MIT | Declared in package-lock.json (desktop); role=build-test. |
| `@oxc-project/types` | 0.164.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-android-arm64` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-android-arm-eabi` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-darwin-arm64` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-darwin-x64` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-freebsd-x64` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-linux-arm64-gnu` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-linux-arm64-musl` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-linux-arm-gnueabihf` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-linux-ppc64-gnu` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-linux-s390x-gnu` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-linux-x64-gnu` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-linux-x64-musl` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-openharmony-arm64` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-wasm32-wasi` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-win32-arm64-msvc` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/binding-win32-x64-msvc` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@rolldown/pluginutils` | 1.1.2 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@types/node` | 24.19.5 | desktop | b | MIT | Declared in package-lock.json (desktop); role=build-test. |
| `@vitejs/plugin-vue` | 6.1.2 | web | t | MIT | Declared in package-lock.json (web); role=test-only. |
| `@volar/language-core` | 2.5.0-alpha.3 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@volar/language-service` | 2.5.0-alpha.3 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@volar/source-map` | 2.5.0-alpha.3 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@volar/typescript` | 2.5.0-alpha.3 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `@vue/language-core` | 3.4.5 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `alien-signals` | 3.2.1 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `debug` | 4.4.3 | desktop | b | MIT | Declared in package-lock.json (desktop); role=build-test. |
| `detect-libc` | 2.1.2 | web | b | Apache-2.0 | Declared in package-lock.json (web); role=build-test. |
| `env-paths` | 3.0.0 | desktop | b | MIT | Declared in package-lock.json (desktop); role=build-test. |
| `fdir` | 6.5.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `fsevents` | 2.3.3 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `graceful-fs` | 4.2.12 | desktop | b | BlueOak-1.0.0 | Declared in package-lock.json (desktop); role=build-test. |
| `lightningcss` | 1.33.0 | web | b | MPL-2.0 | Declared in package-lock.json (web); role=build-test. |
| `lightningcss-android-arm64` | 1.33.0 | web | b | MPL-2.0 | Declared in package-lock.json (web); role=build-test. |
| `lightningcss-darwin-arm64` | 1.33.0 | web | b | MPL-2.0 | Declared in package-lock.json (web); role=build-test. |
| `lightningcss-darwin-x64` | 1.33.0 | web | b | MPL-2.0 | Declared in package-lock.json (web); role=build-test. |
| `lightningcss-freebsd-x64` | 1.33.0 | web | b | MPL-2.0 | Declared in package-lock.json (web); role=build-test. |
| `lightningcss-linux-arm64-gnu` | 1.33.0 | web | b | MPL-2.0 | Declared in package-lock.json (web); role=build-test. |
| `lightningcss-linux-arm64-musl` | 1.33.0 | web | b | MPL-2.0 | Declared in package-lock.json (web); role=build-test. |
| `lightningcss-linux-arm-gnueabihf` | 1.33.0 | web | b | MPL-2.0 | Declared in package-lock.json (web); role=build-test. |
| `lightningcss-linux-x64-gnu` | 1.33.0 | web | b | MPL-2.0 | Declared in package-lock.json (web); role=build-test. |
| `lightningcss-linux-x64-musl` | 1.33.0 | web | b | MPL-2.0 | Declared in package-lock.json (web); role=build-test. |
| `lightningcss-win32-arm64-msvc` | 1.33.0 | web | b | MPL-2.0 | Declared in package-lock.json (web); role=build-test. |
| `lightningcss-win32-x64-msvc` | 1.33.0 | web | b | MPL-2.0 | Declared in package-lock.json (web); role=build-test. |
| `ms` | 2.1.3 | desktop | b | MIT | Declared in package-lock.json (desktop); role=build-test. |
| `muggle-string` | 0.4.1 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `napi-windows-process-start-time` | 0.1.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `path-browserify` | 1.0.1 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `picomatch` | 4.0.7 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `playwright-core` | 1.66.1 | desktop,web | t | Apache-2.0 | Declared in package-lock.json (desktop,web); role=test-only. |
| `progress` | 2.0.3 | desktop | b | MIT | Declared in package-lock.json (desktop); role=build-test. |
| `rolldown` | 1.6.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `semver` | 7.8.6 | desktop | b | ISC | Declared in package-lock.json (desktop); role=build-test. |
| `sumchecker` | 3.0.1 | desktop | b | Apache-2.0 | Declared in package-lock.json (desktop); role=build-test. |
| `tinyglobby` | 0.2.17 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `typescript` | 5.9.3 | web | t | Apache-2.0 | Declared in package-lock.json (web); role=test-only. Build/compile-time package; not expected in the shipped runtime bundle, but confirm with a bundle-composition check. |
| `undici` | 7.30.5 | desktop | b | MIT | Declared in package-lock.json (desktop); role=build-test. |
| `undici-types` | 7.24.6 | desktop | b | MIT | Declared in package-lock.json (desktop); role=build-test. |
| `vite` | 8.4.6 | web | t | MIT | Declared in package-lock.json (web); role=test-only. |
| `vscode-jsonrpc` | 8.2.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `vscode-languageserver-protocol` | 3.17.5 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `vscode-languageserver-textdocument` | 1.0.16 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `vscode-languageserver-types` | 3.17.5 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `vscode-uri` | 3.2.0 | web | b | MIT | Declared in package-lock.json (web); role=build-test. |
| `vue-tsc` | 3.4.5 | web | t | MIT | Declared in package-lock.json (web); role=test-only. Build/compile-time package; not expected in the shipped runtime bundle, but confirm with a bundle-composition check. |

## 7. Electron / Chromium / Node 运行时

| 组件 | 版本 | 许可证 | 证据 | 备注 |
|---|---|---|---|---|
| Electron | 45.8.2 | MIT | apps/desktop/node_modules/electron/dist/LICENSE | Electron runtime ships with Chromium and Node.js; see LICENSES.chromium.html for the full third-party notice set. |
| Chromium | 156.0.8078.159 | BSD-3-Clause | apps/desktop/node_modules/electron/dist/LICENSES.chromium.html | Chromium bundles many third-party components under other licenses; LICENSES.chromium.html is the authoritative notice set. Review with legal before distribution. |
| Node.js (embedded in Electron) | 24.24.0 | MIT | process.versions (ELECTRON_RUN_AS_NODE); Electron notices | Embedded runtime version queried from the local Electron binary. |

> `LICENSES.chromium.html`（随 Electron 分发）是 Chromium 及其第三方组件的完整通知集合；请法务按该文件复核。本清单未逐项展开其中组件。

## 8. Docker 镜像与基础镜像

| 镜像 | 角色 | Image ID / Digest | 基础镜像 | 许可证 | 备注 |
|---|---|---|---|---|---|
| `renamehub-control-plane:0.1.0` | runtime-image | `sha256:23a4d5097f1a7e5680ad6ba2eeb505989434cbf9cf801285591d653611f03b33` | golang:1.27.5-bookworm (build) -> debian:bookworm-slim (runtime) | NOASSERTION（混合） | Control-plane image built from services/control-plane; Dockerfile uses a Go build stage and a Debian slim runtime stage. Image build-id is not embedded as a label; verify /api/v1/health in the running container. Container base images include OS packages under mixed licenses (e.g. GPL/LGPL for Debian/Alpine userland, PostgreSQL license for Postgres); legal review required. This SBOM does not enumerate image layers. |
| `renamehub-postgres:16-alpine` | runtime-image | `sha256:e7642ac3e515e24afb33f63eb6a21f3326e4c0ae6110129f5ef206ee48502c93` | docker.m.daocloud.io/library/postgres:16-alpine | NOASSERTION（混合） | PostgreSQL 16 Alpine image shipped in the tar; local tag of the upstream postgres:16-alpine image. Container base images include OS packages under mixed licenses (e.g. GPL/LGPL for Debian/Alpine userland, PostgreSQL license for Postgres); legal review required. This SBOM does not enumerate image layers. |
| `postgres:16-alpine (upstream mirror)` | runtime-base | `sha256:e7642ac3e515e24afb33f63eb6a21f3326e4c0ae6110129f5ef206ee48502c93` | official postgres:16-alpine | NOASSERTION（混合） | Upstream base for the shipped postgres image; same digest as renamehub-postgres:16-alpine when both are present. Container base images include OS packages under mixed licenses (e.g. GPL/LGPL for Debian/Alpine userland, PostgreSQL license for Postgres); legal review required. This SBOM does not enumerate image layers. |
| `golang:1.27.5-bookworm (build base)` | build-base | `sha256:d545147393d9f53226bb60624f0f53a6173493c9d3eb456ec800e15b9152036e` | Debian bookworm + Go 1.27.5 | NOASSERTION（混合） | Build-stage base only; not included in the shipped tar (only its build output is). Container base images include OS packages under mixed licenses (e.g. GPL/LGPL for Debian/Alpine userland, PostgreSQL license for Postgres); legal review required. This SBOM does not enumerate image layers. |
| `debian:bookworm-slim (runtime base)` | runtime-base | `sha256:e67eeead736ff7bbe258ef088bff683635c561b1fcfefad0806c1df4ab49ce0e` | Debian 12 bookworm-slim | NOASSERTION（混合） | Runtime base of the control-plane image; layers are included in renamehub-control-plane. Container base images include OS packages under mixed licenses (e.g. GPL/LGPL for Debian/Alpine userland, PostgreSQL license for Postgres); legal review required. This SBOM does not enumerate image layers. |

> 镜像 digest 来自本地 Docker 镜像元数据（`docker image inspect`）或 tar 的 `index.json`；`renamehub-control-plane` 的 `RepoDigest` 为本地仓库 digest，非远端 registry digest。基础镜像的 `RepoDigest` 记录在 SBOM 属性中。

## 9. 非代码素材（未知许可证）

| 文件 | SHA256 | 许可证 | 来源/授权 | 备注 |
|---|---|---|---|---|
| `services/control-plane/web/assets/login-bg.jpg` | `a11cc4ef5886c3168975f4de93e8dfcf5cab1bbbee9ab8d98df33fc9b1a0232b` | **未知/NOASSERTION** | 未记录 | Campus gate background image used on the control-plane login page. Source/authorization is not recorded in the repository; confirm usage rights or replace with neutral brand material before distribution. |
| `services/control-plane/web/assets/pku-emblem-red.png` | `b328ed3c9e579ec8c2031ad8a5b6c244994fba5d1e93cc98901d1fcc3c306bdb` | **未知/NOASSERTION** | 未记录 | University emblem asset. Source/authorization is not recorded in the repository; confirm trademark/copyright authorization or replace before distribution. |
| `services/control-plane/web/assets/pku-emblem-white.png` | `fab3edf58650196b490d6e6cf127a9913930a6d34eea711905835978ced2d4f1` | **未知/NOASSERTION** | 未记录 | University emblem asset. Source/authorization is not recorded; legal review required. |
| `apps/web/public/assets/pku-emblem.png` | `b328ed3c9e579ec8c2031ad8a5b6c244994fba5d1e93cc98901d1fcc3c306bdb` | **未知/NOASSERTION** | 未记录 | University emblem asset used in the SPA header. Source/authorization is not recorded; legal review required. |
| `services/control-plane/web/assets/favicon.png` | `aa9849e7533f24c2ae004ccb69a2b86b937fb9665ae5f2b6242bdf8ed1cd7f85` | **未知/NOASSERTION** | 未记录 | Project favicon; provenance not recorded. Treat as project asset and confirm. |
| `apps/web/public/assets/app-icon.png` | `4631def7f285567a078ba4ec27935de40406b58acb203ddc28f3cf1945c96061` | **未知/NOASSERTION** | 未记录 | Project app icon; provenance not recorded. Treat as project asset and confirm. |
| `apps/desktop/assets/icon.ico` | `764dbfc34d979daab698675b54871c14c5ce3f34ea810a112bdff377c6bc8d31` | **未知/NOASSERTION** | 未记录 | Project app icon; provenance not recorded. Treat as project asset and confirm. |
| `apps/desktop/assets/icon.png` | `115cd2e02d2bd8e65b87003b7993a32c8544dd5fc64b5584e67b309785441067` | **未知/NOASSERTION** | 未记录 | Project app icon; provenance not recorded. Treat as project asset and confirm. |

> `artifacts/login-candidates/` 下的选型素材（当前 14 个文件，约 12.5 MB）为内部候选，不在交付包内，也未列入 SBOM；如需使用其中素材，必须先确认来源与授权。

## 10. 未知/未验证/需法务复核清单

| 编号 | 项 | 现状 | 需要做什么 |
|---|---|---|---|
| L-01 | 产品自身许可证 | 仓库无 `LICENSE` 文件；按 NOASSERTION/未声明处理 | 项目方确认产品许可与分发条款，补充 LICENSE/声明 |
| L-02 | 校徽/校园图片/图标素材 | 来源与授权未记录（见第 9 节） | 取得书面授权或替换为中性/自制素材；保留授权记录 |
| L-03 | 拼音表派生数据 | 标注来自 pypinyin 0.56.0；未附上游许可证原文 | 核对 pypinyin 许可证，补充声明/许可证文本，或替换数据 |
| L-04 | Electron/Chromium 第三方组件 | 仅列顶层；完整集合在 `LICENSES.chromium.html` | 法务按通知文件复核分发义务 |
| L-05 | 容器基础镜像（golang/debian/postgres） | 未逐层枚举；含 OS/第三方组件 | 生成镜像级 SBOM/扫描，复核 GPL/LGPL 等义务；确认镜像分发方式 |
| L-06 | 构建/测试期 Node 包（含 MPL-2.0 lightningcss） | 依据 package-lock 分类；未验证实际 bundle 组成 | 对最终安装包/`apps/web/dist`/Electron 打包内容做组成核对；确认无需分发构建期包 |
| L-07 | Windows SDK winsqlite3 | 系统组件，不随包分发 | 确认 Microsoft SDK 条款；Linux 构建改用发行版 SQLite 时更新清单 |
| L-08 | 未知许可证项 | 见 SBOM 中 `renamehub:license_status` 非 verified/declared 的组件 | 逐项补充证据；不得在未确认前宣称合规 |

## 11. 复核与复跑

- 生成命令：`powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\release-sbom.ps1`
- 只生成 SBOM、不生成许可证清单：加 `-SkipLicenses`；跳过 Docker：加 `-SkipDocker`。
- 复跑会更新 `generated_at` 与时间戳快照；已冻结候选不应随意复跑（包体/清单变化需换新候选）。
- 本清单与 `SBOM/cyclonedx.json` 应一起随候选归档；法务复核意见应单独记录，不得由脚本或开发方代签。

---

_本文件由 `scripts/release-sbom.ps1` 于 2026-12-30T19:44:02+08:00 自动生成；基于本地文件与元数据，不构成法律意见。_
