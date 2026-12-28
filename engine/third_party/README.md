# Engine third-party dependencies

本目录只包含许可兼容、版本固定的头文件依赖；许可证随依赖保存。

| 依赖 | 版本 | 用途 | 许可证 | 来源 |
|---|---|---|---|---|
| cpp-httplib | v0.73.0 | 本机 Hub HTTP 服务 | MIT | https://github.com/yhirose/cpp-httplib |
| nlohmann/json | v3.12.0 | JSON API 与规则解析 | MIT | https://github.com/nlohmann/json |
| doctest | v2.5.3 | C++ 单元测试 | MIT | https://github.com/doctest/doctest |

本地持久化在 Windows 上链接 Windows SDK 自带的 `winsqlite3`（Windows 10/11 组件）；Linux Agent 落地时改为链接发行版 SQLite，并增加跨平台验证。

新增依赖必须：

1. 固定版本/提交，记录来源与许可证；
2. 提交许可证原文；
3. 通过 SBOM/许可证门禁检查；
4. 不得把 GPL/AGPL 依赖放入闭源核心。
