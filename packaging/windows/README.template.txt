RenameHub __VERSION__ - Windows 安装与便携说明
================================================

启动：双击 RenameHub.exe。
本机工作台：http://127.0.0.1:18420/
数据目录：
- 桌面端配置与日志：%APPDATA%\RenameHub
- 本机 Hub 数据（任务记录、备份等）：%LOCALAPPDATA%\RenameHub\data
- RenameHubAgent 服务日志：C:\ProgramData\RenameHub\service
日志目录：%APPDATA%\RenameHub\logs

一、安装版（NSIS setup.exe / MSI）
- 安装程序会复制应用文件，并自动注册：
  - Windows 服务 RenameHubAgent：延迟自动启动、失败重启；服务以 LocalSystem 运行，只负责拉起本机 Hub，实际文件操作由以当前登录用户身份运行的 Hub 执行；
  - 经典资源管理器右键菜单“使用 RenameHub 重命名”（文件、文件夹、驱动器）；
  - AppPath 注册表项（HKLM 与当前用户 HKCU）。
- 安装与卸载需要管理员权限（UAC 提示）。静默安装/卸载（setup.exe /S、msiexec /qn）请在管理员权限的终端中执行。
- 升级/覆盖安装会先停止并删除旧服务、结束安装目录下的 RenameHub.exe 与 rh-hub.exe 进程，再替换文件并重新注册服务；请先退出 RenameHub 窗口。
- 卸载会停止并删除 RenameHubAgent 服务、清理右键菜单与 AppPath、删除快捷方式与程序文件。
- 卸载默认保留用户数据：%APPDATA%\RenameHub、%LOCALAPPDATA%\RenameHub\data 与 C:\ProgramData\RenameHub\service（服务日志）。如需彻底删除，请手动删除这些目录。

二、便携版（单文件 portable.exe / ZIP 解压目录）
- 便携版默认不写系统目录、不注册服务与右键菜单，直接运行 RenameHub.exe 即可。
- 如需注册服务与机器级右键，请在解压目录运行（需要管理员权限）：
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\renamehub-service.ps1 -Action RegisterAll
- 仅注册当前用户右键（无需管理员）：
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\renamehub-service.ps1 -Action RegisterContextMenu -Scope User
- 查看服务、右键与路径状态：
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\renamehub-service.ps1 -Action Status
- 卸载服务与右键（需要管理员权限）：
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\renamehub-service.ps1 -Action UnregisterAll
- 便携目录移动后，已注册的服务路径会失效；请先执行 UnregisterAll，移动目录后再执行 RegisterAll。Status 会提示失效路径。
- 便携版卸载 = 删除解压目录；用户数据同样保留在 %APPDATA%\RenameHub 与 %LOCALAPPDATA%\RenameHub\data。

三、安全与网络
- 本机 Hub 默认只监听 127.0.0.1:18420；文件内容不出本机。
- 请以普通用户身份启动 RenameHub 桌面端；只有安装/卸载与注册服务/机器级右键才需要管理员权限。不要以管理员身份运行桌面端。
- 关闭窗口默认最小化到系统托盘；退出请使用托盘菜单“退出 RenameHub”。
