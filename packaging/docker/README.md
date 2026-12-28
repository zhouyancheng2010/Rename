# Docker/Web 部署包（群晖 Container Manager）

本目录提供群晖 Container Manager 项目面板使用的 Compose 模板与构建脚本。

## 产物

运行：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build-docker-bundle.ps1
```

默认生成 `artifacts/docker-synology/renamehub-docker-<版本>/`，包含：

| 文件 | 说明 |
|---|---|
| `renamehub-images-<版本>.tar` | 单 tar 镜像包，含 Go 控制面镜像与 PostgreSQL 镜像 |
| `docker-compose.yml` | 群晖项目面板使用的编排文件，已写入本次随机生成的口令 |
| `DEPLOY-NOTES.txt` | 群晖导入镜像、创建项目、访问地址与账号说明 |
| `SHA256SUMS.txt` | 产物校验和 |

`docker-compose.yml` 中的口令为随机生成，仅存在于本地产物目录，不进入仓库。

## 群晖部署流程

1. 将产物目录上传到群晖共享文件夹。
2. Container Manager → 映像 → 导入 → 选择 `renamehub-images-<版本>.tar`。
3. Container Manager → 项目 → 新增 → 选择 `docker-compose.yml` 创建项目。
4. 访问 `http://<群晖IP>:18081/`，账号 `admin`，口令见 `DEPLOY-NOTES.txt`。

如果项目是通过 Container Manager 项目 API 注册的，会出现在 Container Manager → 项目 列表中，名称为 `renamehub`，状态为 running(2)；之后可直接在项目面板执行启动、停止、重建、查看日志等操作。

## M0 边界

当前 Docker/Web 形态是 M0 中央控制面：健康检查、登录、会话 API、PostgreSQL 与 M0 控制台页面。完整文件重命名工作台由 Windows 本机 Web / Electron 形态提供；中央 Web 的文件执行能力需要在后续版本接入 Linux Agent 或端点 Agent。

## 本地验证

```powershell
# 使用测试项目名与端口，避免影响本机开发环境
docker compose -f artifacts/docker-synology/renamehub-docker-0.1.0/docker-compose.yml -p renamehub-bundle-test up -d
# 访问 http://127.0.0.1:18082/ 并检查健康
# 停止但保留数据卷
docker compose -f artifacts/docker-synology/renamehub-docker-0.1.0/docker-compose.yml -p renamehub-bundle-test down
```
