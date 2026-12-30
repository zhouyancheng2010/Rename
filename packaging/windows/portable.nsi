Unicode true

; Build with /INPUTCHARSET UTF8 (scripts/build-windows-packages.ps1 does this)
; so the Chinese strings are read as UTF-8.

!include "LogicLib.nsh"
!include "FileFunc.nsh"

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

Name "RenameHub Portable ${APP_VERSION}"
OutFile "${OUT_FILE}"
RequestExecutionLevel user
SetCompressor /SOLID lzma
Icon "${APP_ICON}"
SilentInstall silent
AutoCloseWindow true
ShowInstDetails nevershow

VIProductVersion "${APP_VERSION}.0"
VIAddVersionKey /LANG=2052 "ProductName" "RenameHub Portable"
VIAddVersionKey /LANG=2052 "FileDescription" "RenameHub 单文件便携版"
VIAddVersionKey /LANG=2052 "FileVersion" "${APP_VERSION}"
VIAddVersionKey /LANG=2052 "ProductVersion" "${APP_VERSION}"
VIAddVersionKey /LANG=2052 "CompanyName" "RenameHub"
VIAddVersionKey /LANG=2052 "LegalCopyright" "RenameHub"

Var TargetDir
Var ExtractOnly

Function .onInit
  StrCpy $ExtractOnly "0"
  ${GetParameters} $R0
  ${GetOptions} $R0 "/EXTRACT" $R1
  ${If} $R1 == "1"
    StrCpy $ExtractOnly "1"
  ${EndIf}
  StrCpy $TargetDir "$LOCALAPPDATA\RenameHub\Portable\${APP_VERSION}-${APP_BUILD}"
FunctionEnd

Section "Extract"
  SetShellVarContext current
  IfFileExists "$TargetDir\RenameHub.exe" 0 extract
    Goto launch
  extract:
    CreateDirectory "$TargetDir"
    SetOutPath "$TargetDir"
    File /r "${STAGE_DIR}\*.*"
  launch:
    ${If} $ExtractOnly == "1"
      SetErrorLevel 0
      Quit
    ${EndIf}
    Exec '"$TargetDir\RenameHub.exe"'
    SetErrorLevel 0
    Quit
SectionEnd
