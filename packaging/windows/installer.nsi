Unicode true

; Build with /INPUTCHARSET UTF8 (scripts/build-windows-packages.ps1 does this)
; so the Chinese UI and registry strings are read as UTF-8.

!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "x64.nsh"

!ifndef APP_VERSION
  !define APP_VERSION "0.1.0"
!endif
!ifndef APP_BUILD
  !define APP_BUILD "dev"
!endif
!ifndef STAGE_DIR
  !error "STAGE_DIR is required"
!endif
!ifndef OUT_FILE
  !error "OUT_FILE is required"
!endif
!ifndef APP_ICON
  !define APP_ICON "apps\desktop\assets\icon.ico"
!endif

!define SHELL_EXT_CLSID "{6F1D2A3B-4C5E-4A7B-9D8C-1E2F3A4B5C6D}"
!define VERB_TITLE "使用 RenameHub 重命名"
!define DEFAULT_INSTALL_DIR "D:\Program Files\RenameHub"

Name "RenameHub"
OutFile "${OUT_FILE}"
InstallDir "${DEFAULT_INSTALL_DIR}"
RequestExecutionLevel admin
SetCompressor /SOLID lzma
BrandingText "RenameHub ${APP_VERSION}"

VIProductVersion "${APP_VERSION}.0"
VIAddVersionKey /LANG=2052 "ProductName" "RenameHub"
VIAddVersionKey /LANG=2052 "FileDescription" "RenameHub 安装程序"
VIAddVersionKey /LANG=2052 "FileVersion" "${APP_VERSION}"
VIAddVersionKey /LANG=2052 "ProductVersion" "${APP_VERSION}"
VIAddVersionKey /LANG=2052 "CompanyName" "RenameHub"
VIAddVersionKey /LANG=2052 "LegalCopyright" "RenameHub"

!define MUI_ICON "${APP_ICON}"
!define MUI_UNICON "${APP_ICON}"
!define MUI_ABORTWARNING
!define MUI_WELCOMEPAGE_TITLE "欢迎安装 RenameHub"
!define MUI_WELCOMEPAGE_TEXT "本程序将安装 RenameHub 桌面端、本机 Hub、RenameHubAgent Windows 服务与经典资源管理器右键组件。$\r$\n$\r$\n安装需要管理员权限，默认写入 D:\Program Files\RenameHub，并注册系统服务与右键菜单。"
!define MUI_FINISHPAGE_SHOWREADME "$INSTDIR\README.txt"
!define MUI_FINISHPAGE_SHOWREADME_TEXT "查看使用说明"
!define MUI_FINISHPAGE_SHOWREADME_NOTCHECKED
!define MUI_FINISHPAGE_TEXT "RenameHub 已安装。$\r$\n$\r$\n已注册 RenameHubAgent 服务（延迟自动启动、失败重启）与经典资源管理器右键菜单。$\r$\n请从开始菜单或桌面快捷方式以普通用户身份启动 RenameHub；不要以管理员身份运行桌面端。$\r$\n用户数据保存在 %APPDATA%\RenameHub 与 %LOCALAPPDATA%\RenameHub\data。"
!define MUI_UNCONFIRMPAGE_TEXT_TOP "卸载 RenameHub"
!define MUI_UNCONFIRMPAGE_TEXT_LOCATION "将停止并删除 RenameHubAgent 服务、清理右键菜单与程序文件；用户数据默认保留。"

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "SimpChinese"

; ---------------------------------------------------------------------------
; Registry helpers. These mirror the layout written by
; RenameHubShellExt.dll!DllRegisterServer, but support HKLM as well as HKCU so
; a per-machine install exposes the classic menu to every user.
; ---------------------------------------------------------------------------
!macro RegisterContextMenuKeys ROOT
  WriteRegStr ${ROOT} "Software\Classes\CLSID\${SHELL_EXT_CLSID}" "" "RenameHub Shell Extension"
  WriteRegStr ${ROOT} "Software\Classes\CLSID\${SHELL_EXT_CLSID}\InprocServer32" "" "$INSTDIR\RenameHubShellExt.dll"
  WriteRegStr ${ROOT} "Software\Classes\CLSID\${SHELL_EXT_CLSID}\InprocServer32" "ThreadingModel" "Apartment"
  WriteRegStr ${ROOT} "Software\Classes\*\shell\RenameHub" "" "${VERB_TITLE}"
  WriteRegStr ${ROOT} "Software\Classes\*\shell\RenameHub" "MUIVerb" "${VERB_TITLE}"
  WriteRegStr ${ROOT} "Software\Classes\*\shell\RenameHub" "ExplorerCommandHandler" "${SHELL_EXT_CLSID}"
  WriteRegStr ${ROOT} "Software\Classes\*\shell\RenameHub" "MultiSelectModel" "Player"
  WriteRegStr ${ROOT} "Software\Classes\Directory\shell\RenameHub" "" "${VERB_TITLE}"
  WriteRegStr ${ROOT} "Software\Classes\Directory\shell\RenameHub" "MUIVerb" "${VERB_TITLE}"
  WriteRegStr ${ROOT} "Software\Classes\Directory\shell\RenameHub" "ExplorerCommandHandler" "${SHELL_EXT_CLSID}"
  WriteRegStr ${ROOT} "Software\Classes\Directory\shell\RenameHub" "MultiSelectModel" "Player"
  WriteRegStr ${ROOT} "Software\Classes\Directory\Background\shell\RenameHub" "" "${VERB_TITLE}"
  WriteRegStr ${ROOT} "Software\Classes\Directory\Background\shell\RenameHub" "MUIVerb" "${VERB_TITLE}"
  WriteRegStr ${ROOT} "Software\Classes\Directory\Background\shell\RenameHub" "ExplorerCommandHandler" "${SHELL_EXT_CLSID}"
  WriteRegStr ${ROOT} "Software\Classes\Directory\Background\shell\RenameHub" "MultiSelectModel" "Player"
  WriteRegStr ${ROOT} "Software\Classes\Drive\shell\RenameHub" "" "${VERB_TITLE}"
  WriteRegStr ${ROOT} "Software\Classes\Drive\shell\RenameHub" "MUIVerb" "${VERB_TITLE}"
  WriteRegStr ${ROOT} "Software\Classes\Drive\shell\RenameHub" "ExplorerCommandHandler" "${SHELL_EXT_CLSID}"
  WriteRegStr ${ROOT} "Software\Classes\Drive\shell\RenameHub" "MultiSelectModel" "Player"
!macroend

!macro UnregisterContextMenuKeys ROOT
  DeleteRegKey ${ROOT} "Software\Classes\CLSID\${SHELL_EXT_CLSID}"
  DeleteRegKey ${ROOT} "Software\Classes\*\shell\RenameHub"
  DeleteRegKey ${ROOT} "Software\Classes\Directory\shell\RenameHub"
  DeleteRegKey ${ROOT} "Software\Classes\Directory\Background\shell\RenameHub"
  DeleteRegKey ${ROOT} "Software\Classes\Drive\shell\RenameHub"
!macroend

Function .onInit
  SetRegView 64
  ${IfNot} ${RunningX64}
    MessageBox MB_ICONSTOP "RenameHub 仅支持 64 位 Windows 10/11。"
    Abort
  ${EndIf}
  ; D: is the default install target on this deployment; fall back to C: when
  ; the D: drive is not available.
  IfFileExists "D:\*.*" 0 on_init_use_c
    Goto on_init_prev
  on_init_use_c:
    StrCpy $INSTDIR "$PROGRAMFILES64\RenameHub"
  on_init_prev:
  ; Remember a custom install directory from an earlier install, unless /D was used.
  ReadRegStr $0 HKLM "Software\RenameHub" "InstallDir"
  ${If} $0 != ""
    ${If} $INSTDIR == "${DEFAULT_INSTALL_DIR}"
    ${OrIf} $INSTDIR == "$PROGRAMFILES64\RenameHub"
      StrCpy $INSTDIR $0
    ${EndIf}
  ${EndIf}
FunctionEnd

Function un.onInit
  SetRegView 64
FunctionEnd

Function StopAndRemoveOldService
  IfFileExists "$INSTDIR\rh-service.exe" 0 no_old_service_binary
    ClearErrors
    ExecWait '"$INSTDIR\rh-service.exe" uninstall' $0
    IfErrors 0 old_service_exec_ok
      StrCpy $0 1
    old_service_exec_ok:
    ${If} $0 != 0
      nsExec::ExecToStack 'sc.exe stop RenameHubAgent'
      Pop $0
      Pop $1
      Sleep 2500
      nsExec::ExecToStack 'sc.exe delete RenameHubAgent'
      Pop $0
      Pop $1
    ${EndIf}
    Goto old_service_done
  no_old_service_binary:
    nsExec::ExecToStack 'sc.exe query RenameHubAgent'
    Pop $0
    Pop $1
    ${If} $0 == 0
      nsExec::ExecToStack 'sc.exe stop RenameHubAgent'
      Pop $0
      Pop $1
      Sleep 2500
      nsExec::ExecToStack 'sc.exe delete RenameHubAgent'
      Pop $0
      Pop $1
    ${EndIf}
  old_service_done:
  DeleteRegKey HKLM "Software\RenameHubAgent"
FunctionEnd

Function StopRenameHubProcesses
  InitPluginsDir
  File /oname=$PLUGINSDIR\renamehub-service.ps1 "${STAGE_DIR}\scripts\renamehub-service.ps1"
  nsExec::ExecToStack 'powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$PLUGINSDIR\renamehub-service.ps1" -Action StopProcesses -InstallDir "$INSTDIR"'
  Pop $0
  Pop $1
FunctionEnd

Function RegisterContextMenuMachine
  !insertmacro RegisterContextMenuKeys HKLM
FunctionEnd

Function UnregisterContextMenuAll
  !insertmacro UnregisterContextMenuKeys HKLM
  !insertmacro UnregisterContextMenuKeys HKCU
FunctionEnd

Function RollbackInstall
  ; Stop the service first so the guardian cannot relaunch the Hub, then stop
  ; remaining processes, remove registry entries and delete copied files.
  Call StopAndRemoveOldService
  Call StopRenameHubProcesses
  Call UnregisterContextMenuAll
  DeleteRegKey HKLM "Software\RenameHub"
  DeleteRegKey HKCU "Software\RenameHub"
  RMDir /r "$INSTDIR"
FunctionEnd

Function un.StopAndRemoveService
  IfFileExists "$INSTDIR\rh-service.exe" 0 no_un_service_binary
    ClearErrors
    ExecWait '"$INSTDIR\rh-service.exe" uninstall' $0
    IfErrors 0 un_service_exec_ok
      StrCpy $0 1
    un_service_exec_ok:
    ${If} $0 != 0
      nsExec::ExecToStack 'sc.exe stop RenameHubAgent'
      Pop $0
      Pop $1
      Sleep 2500
      nsExec::ExecToStack 'sc.exe delete RenameHubAgent'
      Pop $0
      Pop $1
    ${EndIf}
    Goto un_service_done
  no_un_service_binary:
    nsExec::ExecToStack 'sc.exe query RenameHubAgent'
    Pop $0
    Pop $1
    ${If} $0 == 0
      nsExec::ExecToStack 'sc.exe stop RenameHubAgent'
      Pop $0
      Pop $1
      Sleep 2500
      nsExec::ExecToStack 'sc.exe delete RenameHubAgent'
      Pop $0
      Pop $1
    ${EndIf}
  un_service_done:
  DeleteRegKey HKLM "Software\RenameHubAgent"
FunctionEnd

Function un.StopRenameHubProcesses
  InitPluginsDir
  File /oname=$PLUGINSDIR\renamehub-service.ps1 "${STAGE_DIR}\scripts\renamehub-service.ps1"
  nsExec::ExecToStack 'powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$PLUGINSDIR\renamehub-service.ps1" -Action StopProcesses -InstallDir "$INSTDIR"'
  Pop $0
  Pop $1
FunctionEnd

Function un.UnregisterContextMenuAll
  !insertmacro UnregisterContextMenuKeys HKLM
  !insertmacro UnregisterContextMenuKeys HKCU
FunctionEnd

Section "RenameHub" SecMain
  SectionIn RO
  SetShellVarContext all
  SetRegView 64

  ; Upgrade / overwrite install: stop the old service and running processes
  ; before replacing locked binaries, and clear stale context-menu entries.
  Call StopAndRemoveOldService
  Call UnregisterContextMenuAll
  Call StopRenameHubProcesses

  SetOutPath "$INSTDIR"
  File /r "${STAGE_DIR}\*.*"
  WriteUninstaller "$INSTDIR\Uninstall.exe"

  WriteRegStr HKLM "Software\RenameHub" "InstallDir" "$INSTDIR"
  WriteRegStr HKLM "Software\RenameHub" "AppPath" "$INSTDIR\RenameHub.exe"
  WriteRegStr HKCU "Software\RenameHub" "AppPath" "$INSTDIR\RenameHub.exe"

  Call RegisterContextMenuMachine

  ; Register the Windows service through the same entry point used by manual
  ; verification. It writes HKLM\Software\RenameHubAgent, configures delayed
  ; auto-start and failure actions, and starts the service.
  ClearErrors
  ExecWait '"$INSTDIR\rh-service.exe" install --hub "$INSTDIR\resources\hub\rh-hub.exe" --web-root "$INSTDIR\resources\hub\web"' $0
  IfErrors 0 service_exec_ok
    StrCpy $0 1
  service_exec_ok:
  ${If} $0 != 0
    StrCpy $R0 $0
    Call RollbackInstall
    IfSilent install_failed_silent
    MessageBox MB_ICONSTOP "无法注册 RenameHubAgent 服务（退出码 $R0）。$\r$\n$\r$\n安装已回滚。请确认以管理员身份运行安装程序，并检查系统事件日志后重试。"
    install_failed_silent:
    SetErrorLevel 1
    Quit
  ${EndIf}

  CreateDirectory "$SMPROGRAMS\RenameHub"
  CreateShortcut "$SMPROGRAMS\RenameHub\RenameHub.lnk" "$INSTDIR\RenameHub.exe" "" "$INSTDIR\RenameHub.exe" 0
  CreateShortcut "$SMPROGRAMS\RenameHub\卸载 RenameHub.lnk" "$INSTDIR\Uninstall.exe"
  CreateShortcut "$DESKTOP\RenameHub.lnk" "$INSTDIR\RenameHub.exe" "" "$INSTDIR\RenameHub.exe" 0

  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "DisplayName" "RenameHub"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "DisplayVersion" "${APP_VERSION}"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "Publisher" "RenameHub"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "InstallLocation" "$INSTDIR"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "DisplayIcon" "$INSTDIR\RenameHub.exe"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "UninstallString" '"$INSTDIR\Uninstall.exe"'
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
  WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "NoModify" 1
  WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "NoRepair" 1
SectionEnd

Section "Uninstall"
  SetShellVarContext all
  SetRegView 64

  ; Order matters: remove the service first so the guardian cannot restart the
  ; Hub, then stop remaining processes, then remove registry entries and files.
  Call un.StopAndRemoveService
  Call un.StopRenameHubProcesses
  Call un.UnregisterContextMenuAll

  Delete "$DESKTOP\RenameHub.lnk"
  Delete "$SMPROGRAMS\RenameHub\RenameHub.lnk"
  Delete "$SMPROGRAMS\RenameHub\卸载 RenameHub.lnk"
  RMDir "$SMPROGRAMS\RenameHub"

  DeleteRegKey HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub"
  DeleteRegKey HKLM "Software\RenameHub"
  DeleteRegKey HKCU "Software\RenameHub"
  DeleteRegKey HKLM "Software\RenameHubAgent"

  RMDir /r "$INSTDIR"

  IfFileExists "$INSTDIR\RenameHub.exe" 0 uninstall_files_removed
    DetailPrint "部分文件未能删除（可能仍被占用）：$INSTDIR"
  uninstall_files_removed:

  IfSilent uninstall_done
  MessageBox MB_OK "RenameHub 已卸载。$\r$\n$\r$\n用户数据已保留：$\r$\n- %APPDATA%\RenameHub$\r$\n- %LOCALAPPDATA%\RenameHub\data$\r$\n- C:\ProgramData\RenameHub\service（服务日志）$\r$\n$\r$\n如需彻底删除，请手动删除上述目录。"
  uninstall_done:
SectionEnd
