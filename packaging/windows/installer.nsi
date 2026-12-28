Unicode true

!include "MUI2.nsh"
!include "LogicLib.nsh"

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

Name "RenameHub"
OutFile "${OUT_FILE}"
InstallDir "$LOCALAPPDATA\Programs\RenameHub"
InstallDirRegKey HKCU "Software\RenameHub" "InstallDir"
RequestExecutionLevel user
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
!define MUI_FINISHPAGE_RUN "$INSTDIR\RenameHub.exe"
!define MUI_FINISHPAGE_RUN_TEXT "启动 RenameHub"
!define MUI_FINISHPAGE_SHOWREADME "$INSTDIR\README.txt"
!define MUI_FINISHPAGE_SHOWREADME_TEXT "查看使用说明"
!define MUI_FINISHPAGE_SHOWREADME_NOTCHECKED

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "SimpChinese"

Section "RenameHub" SecMain
  SectionIn RO
  SetShellVarContext current
  SetOutPath "$INSTDIR"
  File /r "${STAGE_DIR}\*.*"
  WriteUninstaller "$INSTDIR\Uninstall.exe"

  CreateDirectory "$SMPROGRAMS\RenameHub"
  CreateShortcut "$SMPROGRAMS\RenameHub\RenameHub.lnk" "$INSTDIR\RenameHub.exe" "" "$INSTDIR\RenameHub.exe" 0
  CreateShortcut "$SMPROGRAMS\RenameHub\卸载 RenameHub.lnk" "$INSTDIR\Uninstall.exe"
  CreateShortcut "$DESKTOP\RenameHub.lnk" "$INSTDIR\RenameHub.exe" "" "$INSTDIR\RenameHub.exe" 0

  WriteRegStr HKCU "Software\RenameHub" "InstallDir" "$INSTDIR"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "DisplayName" "RenameHub"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "DisplayVersion" "${APP_VERSION}"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "Publisher" "RenameHub"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "DisplayIcon" "$INSTDIR\RenameHub.exe"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "UninstallString" '"$INSTDIR\Uninstall.exe"'
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
  WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "NoModify" 1
  WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub" "NoRepair" 1
SectionEnd

Section "Uninstall"
  SetShellVarContext current
  Delete "$DESKTOP\RenameHub.lnk"
  Delete "$SMPROGRAMS\RenameHub\RenameHub.lnk"
  Delete "$SMPROGRAMS\RenameHub\卸载 RenameHub.lnk"
  RMDir "$SMPROGRAMS\RenameHub"
  RMDir /r "$INSTDIR"
  DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\RenameHub"
  DeleteRegKey HKCU "Software\RenameHub"
SectionEnd
