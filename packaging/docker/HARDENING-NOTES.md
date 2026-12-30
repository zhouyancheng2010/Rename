# Docker/Web 加固与守护说明（DEP-014）

| 项 | 内容 |
|---|---|
| 范围 | `services/control-plane/Dockerfile`、`packaging/docker/docker-compose.synology.template.yml`、`scripts/build-docker-bundle.ps1`、`scripts/verify-docker-compose.ps1` |
| 当前状态 | 已在本机 Docker Desktop（Compose v5.8.1）用隔离项目/端口完成 32 项检查，全部通过；**未在群晖 DSM Container Manager 实机重新部署**；未改动现有 `renamehub`（18081）与 `renamehub-m0-db-1` |
| 证据 | `artifacts/release/docker-verification/20261230-165745/`（32 PASS / 0 FAIL） |

> 本文记录加固内容、验证结果与限制。测试镜像 `renamehub-control-plane:dep014-test` 仅用于本次验证，不是发布候选；正式交付仍需按 `docs/04`、`docs/05` 重新构建/打包/签名并走验收。

## 1. 变更摘要

### 1.1 Dockerfile（`services/control-plane/Dockerfile`）

- 多阶段构建保持不变：Go 静态二进制（`CGO_ENABLED=0`、`-trimpath`、`-buildvcs=false`）+ `debian:bookworm-slim` 运行时；运行时只含 `rh-server` 与 `web/`。
- **非 root**：创建专用账户 `renamehub`（uid/gid `10001`，无登录 shell、无 home），`USER 10001:10001`；文件 `COPY --chown=10001:10001`。
- **只读根文件系统支持**：创建 `/app/backups` 并归属 `10001:10001`；唯一可写位置是 `/app/backups`（Compose 命名卷 `renamehub_backups`，`RH_BACKUP_DIR=/app/backups`）与 `/tmp` tmpfs；其余根文件系统可由 Compose `read_only: true` 挂载为只读。
- **健康检查**：`HEALTHCHECK --interval=10s --timeout=3s --start-period=40s --retries=3 CMD ["/app/rh-server","-healthcheck","http://127.0.0.1:8080/api/v1/health"]`。`start-period` 覆盖 `rh-server` 的 30 秒数据库连接重试窗口；不依赖镜像内 `curl/wget`。
- **信号**：`STOPSIGNAL SIGTERM`，与 `rh-server` 的优雅关闭（`server.Shutdown`）一致。
- **默认环境变量**：`RH_HTTP_ADDR=0.0.0.0:8080`、`RH_WEB_ROOT=/app/web`、`RH_BACKUP_DIR=/app/backups`（Compose 可覆盖）。
- **镜像标签**：`org.opencontainers.image.*` 写入 `VERSION` / `BUILD_ID`。
- **去掉了 `# syntax=docker/dockerfile:1`**：本机构建机无法访问 `auth.docker.io`，该指令会让 BuildKit 拉取 `docker/dockerfile:1` 前端并直接失败；移除后使用本地 Go/Debian 基础镜像即可离线构建。
- 修复了 `useradd --system --uid 10001` 的 `SYS_UID_MAX` 警告：改用普通 `groupadd --gid 10001` / `useradd --uid 10001`。

### 1.2 Compose 模板（`packaging/docker/docker-compose.synology.template.yml`）

- `api`：
  - `restart: unless-stopped`、`stop_grace_period: 15s`；
  - `healthcheck`（与 Dockerfile 一致，`start_period: 40s`）；
  - `read_only: true`、`tmpfs: /tmp:size=16m,mode=1777`、`cap_drop: [ALL]`、`security_opt: [no-new-privileges:true]`；
  - 资源限制：`mem_limit: 512m`、`cpus: 1.0`；
  - 日志轮转：`json-file`，`max-size: 10m`、`max-file: 3`；
  - 备份卷：`renamehub_backups:/app/backups` + `RH_BACKUP_DIR=/app/backups`；
  - 环境变量显式化：`RH_ALLOW_SELF_REGISTRATION`（默认 `0`，由构建脚本注入）、`RH_LOGIN_MAX_FAILURES=5`、`RH_LOGIN_LOCK_MINUTES=15`、`RH_AGENT_REGISTRATION_TTL_HOURS=24`、`RH_SESSION_TTL_HOURS=168`；
  - 端口：`__RH_API_BIND__:__RH_API_PORT__:8080`；构建脚本默认 `0.0.0.0`，可传 `-ApiBindAddress 127.0.0.1` 做本机测试。
- `db`：
  - `restart: unless-stopped`、`stop_grace_period: 30s`、`healthcheck`（`pg_isready`，增加 `start_period: 15s`）；
  - `security_opt: [no-new-privileges:true]`、`mem_limit: 1g`、`cpus: 2.0`、日志轮转 `10m × 3`；
  - 不发布 5432 端口（仅 Compose 内部网络可达）；数据卷 `renamehub_pgdata` 不变。
- 新增命名卷 `renamehub_backups`；`api` 不再写 `/app` 根文件系统。
- 未对数据库使用 `read_only`/`cap_drop`（PostgreSQL 官方 entrypoint 需要自身权限初始化数据目录）；如需进一步收紧，建议在后续版本评估非 root PostgreSQL 镜像或独立初始化流程。

### 1.3 构建脚本（`scripts/build-docker-bundle.ps1`）

- **修复 stderr 误判**：新增 `Invoke-DockerChecked`，在 `$ErrorActionPreference='Continue'` 下捕获 `docker build/pull/save/tag/compose config` 的 stdout+stderr，逐行以 `Write-Host` 输出（不再把 BuildKit 进度写成 PowerShell `NativeCommandError`），仅以 docker 真实退出码判断成败；失败时抛错并由脚本级 `trap` 以退出码 1 结束。
- **失败不破坏已有产物**：先在 `<bundle>.partial` 中生成全部文件，成功后再替换正式目录；失败时 `trap` 清理 `.partial`（仅限仓库内路径）。`docker save`/校验失败不会留下半成品或覆盖旧 bundle。
- 新增 `-OutputDir`（必须在仓库内）、`-ApiBindAddress`、`-AllowSelfRegistration`（默认关闭；开启时警告）、`-SkipBuild` 时校验镜像存在。
- 生成 compose 后执行 `docker compose -f ... config -q` 校验模板。
- 输出中显式显示绑定地址与 `RH_ALLOW_SELF_REGISTRATION` 状态；`SHA256SUMS.txt` 仅在所有产物成功后写入。

### 1.4 新增验证脚本（`scripts/verify-docker-compose.ps1`）

- 使用隔离项目名（必须以 `renamehub-dep014-` 开头，杜绝与 `renamehub`/`renamehub-m0` 冲突）、隔离端口（默认 18083）、隔离命名卷；不会触碰 `renamehub-m0-db-1`。
- 渲染模板 → `docker compose up -d` → 等待健康 → 校验非 root/只读根/能力/权限/资源/日志/端口/环境变量/备份卷/`/tmp`/二进制版本 → 管理员登录与 `/api/v1/auth/me` → 自注册被拒绝 → SIGTERM 后自动重启 → 数据库重启恢复与登录持久化 → 检查 m0 容器未变 → `down -v` 清理并确认无残留。
- 证据写入 `artifacts/release/docker-verification/<时间戳>/`（`compose.redacted.yml`、`inspect-*.redacted.json`、`api.log`、`summary.md`、`result.json` 等）；口令/token 不落盘、不打印。
- `-DryRun` 只打印计划；`-KeepRunning` 保留现场供人工检查（会提示清理命令）。

## 2. 已执行验证（2026-12-30，Windows 11 26200 开发机）

### 2.1 测试镜像构建

```powershell
docker build -t renamehub-control-plane:dep014-test --provenance=false --sbom=false `
  --build-arg GO_IMAGE=docker.m.daocloud.io/library/golang:1.27.5-bookworm `
  --build-arg RUNTIME_IMAGE=debian:bookworm-slim `
  --build-arg GOPROXY=https://goproxy.cn,direct `
  --build-arg VERSION=0.1.0 --build-arg BUILD_ID=dep014-test .\services\control-plane
```

结果：成功；镜像 ID `sha256:79c29f097480f56fe1168e8a4a720fbeef89f4eade8071ff9e9c75510f2579fa`；无 `useradd` 警告。构建期间 Go 编译约 1.5–2 分钟（首次约 3 分钟）。测试镜像 tag 为 `dep014-test`，未覆盖现有 `renamehub-control-plane:0.1.0`。

### 2.2 Compose 冒烟（32 PASS / 0 FAIL）

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-docker-compose.ps1 `
  -ImageTag renamehub-control-plane:dep014-test -ApiPort 18083 -BindAddress 127.0.0.1 -TimeoutSeconds 180
```

结果：`Overall PASS (32 PASS / 0 FAIL / 0 WARN / 0 SKIP / 0 INFO)`，退出 0；证据 `artifacts/release/docker-verification/20261230-165745/`。

关键结果：

| 检查 | 结果 |
|---|---|
| `docker compose up -d`、api/db 健康 | PASS（api healthy、db healthy；`/api/v1/health` ok=true，version=0.1.0，build=dep014-test） |
| api 非 root（User=10001:10001，`id -u`=10001） | PASS |
| api 只读根文件系统（ReadonlyRootfs=true；`touch /app/readonly-probe` 失败） | PASS |
| api `CapDrop=ALL`、`no-new-privileges:true` | PASS |
| api 资源限制 512 MiB / 1.0 CPU；日志 `json-file` 10m×3 | PASS |
| db 资源限制 1 GiB / 2.0 CPU；日志 10m×3；`no-new-privileges:true`；restart `unless-stopped` | PASS |
| 端口：`8080/tcp -> 127.0.0.1:18083`；db 无发布端口 | PASS |
| `/app/backups` 可写（非 root 写入成功）、`/tmp` tmpfs 可写 | PASS |
| `RH_ALLOW_SELF_REGISTRATION=0`、`RH_BACKUP_DIR=/app/backups`、登录锁定参数生效 | PASS |
| 管理员登录 + `/api/v1/auth/me`（Bearer token，不落盘） | PASS |
| 自注册 `POST /api/v1/auth/register` 被拒绝（HTTP 403） | PASS |
| SIGTERM 终止 api 进程后由 `unless-stopped` 自动重启并恢复健康（RestartCount 0→1） | PASS |
| `docker compose restart db` 后 api 恢复健康、管理员仍可登录（卷持久化） | PASS |
| 现有 `renamehub-m0-db-1` 状态前后一致（running healthy） | PASS |
| `docker compose down -v` 清理；无残留容器/卷 | PASS |

说明：本机 Docker 引擎把 `docker kill` 当作“手动停止”，不会触发 restart policy（实测 RestartCount 不增加）；因此脚本改为在容器内向 PID 1 发送 SIGTERM，验证进程退出后由 `restart: unless-stopped` 自动拉起并恢复健康。`docker kill` 路径未作为自动恢复证据。

### 2.3 构建脚本成功/失败路径

| 场景 | 命令 | 结果 |
|---|---|---|
| 成功（不重建镜像，隔离输出） | `build-docker-bundle.ps1 -SkipBuild -OutputDir build\docker-bundle-test -ProjectName renamehub-dep014-bundle -ApiPort 18083 -ApiBindAddress 127.0.0.1` | 退出 0；生成 `docker-compose.yml`、`DEPLOY-NOTES.txt`、`renamehub-images-0.1.0.tar`（约 146 MB）、`SHA256SUMS.txt`；`docker compose config -q` 通过；`RH_ALLOW_SELF_REGISTRATION: "0"`、端口 `127.0.0.1:18083:8080` 正确；测试输出已删除 |
| 失败（无效基础镜像） | `build-docker-bundle.ps1 -OutputDir build\docker-bundle-fail-test -GoImage invalid.invalid/nonexistent:tag` | **退出 1**；docker BuildKit 进度/错误正常输出（无 `RemoteException` 噪声）；未生成正式目录与 `.partial`；错误信息含 `docker build failed with exit code 1`；测试输出已删除 |
| 模板校验 | `docker compose -f <generated> config -q` | 通过 |

> 注意：`build-docker-bundle.ps1` 默认会重建 `renamehub-control-plane:0.1.0` 并覆盖 `artifacts/docker-synology/renamehub-docker-0.1.0/`。本次未运行默认全量打包（按要求留给 lead/最终构建）；上面的成功路径使用 `-SkipBuild` 与隔离 `-OutputDir`，避免覆盖现有发布产物。

## 3. 群晖 / Synology 部署注意事项

1. **镜像更新**：`renamehub-control-plane:0.1.0` 目前仍是旧 Dockerfile 构建的镜像；部署加固版前需按最终流程重新构建并生成新 bundle（`scripts/build-docker-bundle.ps1`），再在 Container Manager 中重新导入镜像并重建项目。旧镜像 `0.1.0` 与测试镜像 `dep014-test` 不应作为交付物。
2. **新增备份卷**：加固版 Compose 新增 `renamehub_backups` 卷（挂载到 `/app/backups`）。升级现有项目时保留 `renamehub_pgdata`；`renamehub_backups` 会新建。若从旧版本升级，确认备份目录权限（镜像内为 `10001:10001`；Docker 命名卷首次挂载会继承该属主）。
3. **只读根文件系统**：`api` 的 `read_only: true` 依赖 `/app/backups` 卷与 `/tmp` tmpfs；若群晖 Compose 版本不支持 `read_only`/`cap_drop`/`tmpfs` 或 `mem_limit`，需在 DSM 上实测确认（本次仅用本机 Docker Compose v5.8.1 验证，未在 DSM Container Manager 实机验证）。
4. **资源限制**：`mem_limit`/`cpus` 在 Compose v2 生效；若 DSM 使用旧版 compose v1，可能忽略这些字段（不会报错），需在 DSM 上确认。
5. **日志轮转**：`json-file` + `max-size/max-file` 是 Docker 标准配置；群晖默认日志驱动通常为 `json-file`，若 DSM 强制其他驱动需调整。
6. **端口与 TLS**：模板默认 `0.0.0.0:18081:8080`。群晖部署建议：
   - 通过反向代理（群晖 Application Portal / Nginx）提供 HTTPS，不要直接把 8080/18081 暴露到公网；
   - 防火墙仅允许可信网段；
   - 如只在本机验证，构建时传 `-ApiBindAddress 127.0.0.1`。
7. **默认关闭自助注册**：`RH_ALLOW_SELF_REGISTRATION=0`；需要开放时显式 `-AllowSelfRegistration`，并知悉新账号固定为 operator。登录失败锁定默认 5 次/15 分钟。
8. **口令与证据**：渲染后的 `docker-compose.yml` 与 `DEPLOY-NOTES.txt` 含随机生成的数据库/管理员口令，不得提交 Git 或上传 AcceptanceHub 证据；`SHA256SUMS.txt` 可上传，compose 需脱敏。验证脚本已对证据做脱敏。
9. **现有环境**：本机现有 `renamehub-m0-db-1`（55433）、18081 控制面与 `renamehub` 群晖项目均未被本次验证改动；冒烟使用独立项目 `renamehub-dep014-*`、端口 18083、独立卷并在结束时 `down -v`。
10. **数据备份**：升级/重建前备份 `renamehub_pgdata` 卷与 `DEPLOY-NOTES.txt`；`docker compose down`（不带 `-v`）保留卷，`down -v` 会删除卷，禁止对生产项目使用 `-v`。

## 4. 建议 lead 执行的命令

```powershell
# A. 只读冒烟计划（检查镜像/端口/现有项目，不改任何东西）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-docker-compose.ps1 `
  -ImageTag renamehub-control-plane:0.1.0 -ApiPort 18083 -DryRun

# B. 使用现有镜像做隔离冒烟（会创建并清理独立项目；不触碰 18081/55433/m0）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-docker-compose.ps1 `
  -ImageTag renamehub-control-plane:0.1.0 -ApiPort 18083 -BindAddress 127.0.0.1

# C. 重建加固镜像 + 完整 bundle（正式候选构建时执行；会覆盖 artifacts/docker-synology/renamehub-docker-0.1.0）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build-docker-bundle.ps1

# D. 用新镜像再跑一次隔离冒烟（推荐 tag 与候选一致）
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-docker-compose.ps1 `
  -ImageTag renamehub-control-plane:0.1.0 -ApiPort 18083 -BindAddress 127.0.0.1

# E. 群晖升级（人工）：备份 -> 导入新镜像 -> 重建项目 -> 检查健康/登录 -> 保留卷
```

## 5. 限制与未测项（不写成通过）

- 未在群晖 DS923+ / DSM Container Manager 上重新部署加固版；`read_only`/`cap_drop`/`tmpfs`/`mem_limit`/日志轮转在 DSM 的实际兼容性待实测。
- 未做真实 TLS/反向代理/公网暴露测试；当前仅 `127.0.0.1:18083` 本机冒烟。
- 未对备份 API 做端到端写入/恢复测试（仅验证 `/app/backups` 卷可写、权限正确）。
- 未做高并发/长稳/资源打满测试；资源限制值（api 512m/1 CPU、db 1g/2 CPU）为保守默认，需按实际负载评估。
- 未做镜像漏洞扫描/SBOM（镜像级）；未签名。
- 测试镜像 `dep014-test` 非发布候选；正式候选必须从统一提交重新构建。
- 本机 Docker 引擎把 `docker kill` 当手动停止，自动恢复测试使用 SIGTERM；不同 Docker 版本行为可能不同。
- 现有 `artifacts/docker-synology/renamehub-docker-0.1.0/` 仍是旧模板生成的 bundle，需 lead 重新运行 `build-docker-bundle.ps1` 更新。
