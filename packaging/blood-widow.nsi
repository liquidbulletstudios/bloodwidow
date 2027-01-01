; Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
; Source available, not open source: LICENSE.txt in the project root says what is allowed.
; Blood Widow installer (NSIS 3). Built by packaging\build-installer.ps1, which passes:
;   VERSION  x.y.z from package.blood    EXE    path to the release blood-widow.exe
;   SRC      project root                ICON   path to blood-widow.ico
;   THIRD    third-party license file    OUTFILE installer to write
;   SIGN     only when signing; BLOODWIDOW_SIGN is then the command
;
; Per-user install: no admin prompt, which suits a tray app whose hotkeys,
; autostart and settings all live under HKCU anyway. It shares nothing with Widow:
; both can be installed, and removing one leaves the other alone.

Unicode true
ManifestDPIAware true
SetCompressor /SOLID lzma
RequestExecutionLevel user

!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "FileFunc.nsh"
!include "WinVer.nsh"
!include "x64.nsh"

!define APP        "Blood Widow"
!define PUBLISHER  "LIQUIDBULLET Studios"
!define LEGAL      "LIQUIDBULLET Studios LLC"
!define UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\Blood Widow"
!define OLD_KEY    "Software\Microsoft\Windows\CurrentVersion\Uninstall\Blood Snipe"
!define WIDOW_KEY  "Software\Microsoft\Windows\CurrentVersion\Uninstall\Widow"
!define RUN_KEY    "Software\Microsoft\Windows\CurrentVersion\Run"
!define APPROVED_KEY "Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run"
!define ADV_KEY    "Software\Microsoft\Windows\CurrentVersion\Explorer\Advanced"

Name "${APP}"
OutFile "${OUTFILE}"
!ifdef SIGN
  !uninstfinalize '$%BLOODWIDOW_SIGN% "%1"' = 0
!endif
InstallDir "$LOCALAPPDATA\Programs\Blood Widow"
InstallDirRegKey HKCU "${UNINST_KEY}" "InstallLocation"
BrandingText "${PUBLISHER}"

VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "${APP}"
VIAddVersionKey "CompanyName" "${LEGAL}"
VIAddVersionKey "FileDescription" "${APP} installer"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "Copyright (c) ${LEGAL}"

; --- Pages -------------------------------------------------------------------

!define MUI_ICON "${ICON}"
!define MUI_UNICON "${ICON}"
!define MUI_WELCOMEFINISHPAGE_BITMAP "${SRC}\assets\setup-side.bmp"
!define MUI_ABORTWARNING
!define MUI_WELCOMEPAGE_TEXT "Blood Widow ${VERSION} is a fast, free screenshot tool and editor.$\r$\n$\r$\nPress Win+Shift+X, drag over what you want, and press Enter to copy it.$\r$\n$\r$\nIt is installed for you only and needs no administrator.$\r$\n$\r$\nClick Next to continue."
!define MUI_FINISHPAGE_RUN "$INSTDIR\blood-widow.exe"
!define MUI_FINISHPAGE_RUN_TEXT "Start Blood Widow"

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${SRC}\LICENSE.txt"
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_COMPONENTS
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"

; --- Helpers -----------------------------------------------------------------

; Ask any running Blood Widow to quit (a second launch with --quit forwards it to the
; running instance), then wait until the installed exe is no longer locked.
!macro CLOSE_RUNNING QUITTER
  ${If} ${FileExists} "${QUITTER}"
    ExecWait '"${QUITTER}" --quit'
  ${EndIf}
  ; A running exe can't be opened for writing; poll for up to 5 s.
  StrCpy $R9 0
  ${DoWhile} $R9 < 50
    ${IfNot} ${FileExists} "$INSTDIR\blood-widow.exe"
      ${Break}
    ${EndIf}
    ClearErrors
    FileOpen $R8 "$INSTDIR\blood-widow.exe" a
    ${IfNot} ${Errors}
      FileClose $R8
      ${Break}
    ${EndIf}
    Sleep 100
    IntOp $R9 $R9 + 1
    ; A copy that is only just starting may have been too busy to hear it: ask again.
    IntOp $R8 $R9 % 10
    ${If} $R8 == 5
    ${AndIf} ${FileExists} "${QUITTER}"
      ExecWait '"${QUITTER}" --quit'
    ${EndIf}
    ${If} $R9 == 50
      MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "Blood Widow is still running. Right-click its icon in the taskbar, choose Quit Blood Widow, then click Retry." /SD IDCANCEL IDRETRY +3
      SetErrorLevel 2
      Quit
      StrCpy $R9 0
    ${EndIf}
  ${Loop}
!macroend

; An update started by Blood Widow itself: "/S /UPDATED=<the version it had>". The new version is then
; started with that, so that it can say what it was updated from.
Var Updated

Function .onInit
  StrCpy $Updated ""
  ${GetParameters} $R0
  ClearErrors
  ${GetOptions} $R0 "/UPDATED=" $R1
  ${IfNot} ${Errors}
    StrCpy $Updated $R1
  ${EndIf}
  ${IfNot} ${RunningX64}
  ${OrIfNot} ${AtLeastWin10}
  ${OrIfNot} ${AtLeastBuild} 17763
    MessageBox MB_OK|MB_ICONSTOP "Blood Widow needs 64-bit Windows 11, or Windows 10 version 1809 or newer." /SD IDOK
    SetErrorLevel 2
    Quit
  ${EndIf}
FunctionEnd

Function .onInstSuccess
  ${If} ${Silent}
  ${AndIf} $Updated != ""
    Exec '"$INSTDIR\blood-widow.exe" --updated=$Updated'
  ${EndIf}
FunctionEnd

; The update did not go through: what was there before is started again, if it is still there.
Function .onInstFailed
  ${If} ${Silent}
  ${AndIf} $Updated != ""
  ${AndIf} ${FileExists} "$INSTDIR\blood-widow.exe"
    Exec '"$INSTDIR\blood-widow.exe" --background'
  ${EndIf}
FunctionEnd

; --- Install -----------------------------------------------------------------

Section "Blood Widow" SecMain
  SectionIn RO

  ; Use the new exe to close whatever Blood Widow is running, wherever it lives.
  InitPluginsDir
  File "/oname=$PLUGINSDIR\blood-widow.exe" "${EXE}"
  !insertmacro CLOSE_RUNNING "$PLUGINSDIR\blood-widow.exe"

  SetOutPath "$INSTDIR"
  File "/oname=blood-widow.exe" "${EXE}"
  File "/oname=LICENSE.txt" "${SRC}\LICENSE.txt"
  File "/oname=THIRD-PARTY-LICENSES.txt" "${THIRD}"
  SetOutPath "$INSTDIR\fonts"
  File "${SRC}\assets\fonts\JetBrainsMono-Regular.ttf"
  File "${SRC}\assets\fonts\JetBrainsMono-Bold.ttf"
  File "${SRC}\assets\fonts\OFL.txt"
  SetOutPath "$INSTDIR"
  WriteUninstaller "$INSTDIR\uninstall.exe"

  CreateShortcut "$SMPROGRAMS\Blood Widow.lnk" "$INSTDIR\blood-widow.exe" "" "$INSTDIR\blood-widow.exe" 0 SW_SHOWNORMAL "" "Blood Widow - fast screenshots"

  WriteRegStr   HKCU "${UNINST_KEY}" "DisplayName" "${APP}"
  WriteRegStr   HKCU "${UNINST_KEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr   HKCU "${UNINST_KEY}" "Publisher" "${PUBLISHER}"
  WriteRegStr   HKCU "${UNINST_KEY}" "DisplayIcon" "$INSTDIR\blood-widow.exe,0"
  WriteRegStr   HKCU "${UNINST_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr   HKCU "${UNINST_KEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr   HKCU "${UNINST_KEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  WriteRegDWORD HKCU "${UNINST_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINST_KEY}" "NoRepair" 1
  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  IntFmt $0 "0x%08X" $0
  WriteRegDWORD HKCU "${UNINST_KEY}" "EstimatedSize" "$0"

  ; Blood Snipe is what this program was called before. It goes, without its settings: the new one
  ; reads them the first time. Start with Windows and Win+Shift+S stay as they were set.
  ReadRegStr $5 HKCU "${OLD_KEY}" "InstallLocation"
  ${If} $5 != ""
  ${AndIf} ${FileExists} "$5\uninstall.exe"
    ReadRegStr $6 HKCU "${ADV_KEY}" "DisabledHotkeys"
    ReadRegStr $7 HKCU "${RUN_KEY}" "Blood Snipe"
    ExecWait '"$5\uninstall.exe" /S _?=$5'
    Delete "$5\uninstall.exe"
    RMDir "$5"
    ${If} $6 != ""
      WriteRegStr HKCU "${ADV_KEY}" "DisabledHotkeys" "$6"
    ${EndIf}
    ${If} $7 != ""
      WriteRegStr HKCU "${RUN_KEY}" "${APP}" '"$INSTDIR\blood-widow.exe" --background'
    ${EndIf}
  ${EndIf}
SectionEnd

; --- Uninstall ---------------------------------------------------------------

Section "un.Blood Widow" UnSecMain
  SectionIn RO
  !insertmacro CLOSE_RUNNING "$INSTDIR\blood-widow.exe"

  Delete "$INSTDIR\blood-widow.exe"
  Delete "$INSTDIR\LICENSE.txt"
  Delete "$INSTDIR\THIRD-PARTY-LICENSES.txt"
  Delete "$INSTDIR\fonts\JetBrainsMono-Regular.ttf"
  Delete "$INSTDIR\fonts\JetBrainsMono-Bold.ttf"
  Delete "$INSTDIR\fonts\OFL.txt"
  RMDir "$INSTDIR\fonts"
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"

  Delete "$SMPROGRAMS\Blood Widow.lnk"

  ; Start-with-Windows entry, only when it launches this copy.
  ReadRegStr $0 HKCU "${RUN_KEY}" "Blood Widow"
  StrLen $1 '"$INSTDIR\blood-widow.exe"'
  StrCpy $2 $0 $1
  ${If} $2 == '"$INSTDIR\blood-widow.exe"'
    DeleteRegValue HKCU "${RUN_KEY}" "Blood Widow"
    DeleteRegValue HKCU "${APPROVED_KEY}" "Blood Widow"
  ${EndIf}

  ; Give Win+Shift+S back to Windows: drop "S" from DisabledHotkeys, keep the rest. Not while
  ; Widow is installed: it may be the one that needs it.
  ReadRegStr $0 HKCU "${ADV_KEY}" "DisabledHotkeys"
  ReadRegStr $4 HKCU "${WIDOW_KEY}" "InstallLocation"
  ${If} $4 != ""
    StrCpy $0 ""
  ${EndIf}
  ${If} $0 != ""
    StrCpy $1 ""
    StrCpy $2 0
    ${Do}
      StrCpy $3 $0 1 $2
      ${If} $3 == ""
        ${Break}
      ${EndIf}
      ${If} $3 S!= "S"
        StrCpy $1 "$1$3"
      ${EndIf}
      IntOp $2 $2 + 1
    ${Loop}
    ${If} $1 S!= $0
      ${If} $1 == ""
        DeleteRegValue HKCU "${ADV_KEY}" "DisabledHotkeys"
      ${Else}
        WriteRegStr HKCU "${ADV_KEY}" "DisabledHotkeys" "$1"
      ${EndIf}
    ${EndIf}
  ${EndIf}

  DeleteRegKey HKCU "${UNINST_KEY}"
SectionEnd

Section /o "un.Settings" UnSecSettings
  RMDir /r "$APPDATA\LIQUIDBULLET\Blood Widow"
  RMDir /r "$APPDATA\LIQUIDBULLET\Blood Snipe"
  RMDir "$APPDATA\LIQUIDBULLET"
SectionEnd

LangString DESC_UnMain ${LANG_ENGLISH} "Remove Blood Widow, its Start menu entry and its start-with-Windows entry. Win+Shift+S goes back to Windows unless Widow needs it."
LangString DESC_UnSettings ${LANG_ENGLISH} "Also delete your Blood Widow settings (hotkeys, capture mode, editor colors)."

!insertmacro MUI_UNFUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${UnSecMain} $(DESC_UnMain)
  !insertmacro MUI_DESCRIPTION_TEXT ${UnSecSettings} $(DESC_UnSettings)
!insertmacro MUI_UNFUNCTION_DESCRIPTION_END
