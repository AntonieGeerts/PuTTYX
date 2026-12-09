; PuTTYX Windows installer (NSIS 3, Unicode).
;
; Built by puttyx/build-installer.sh, which passes:
;   VERSION  x.y.z (from version.h)
;   DIST     directory holding the built .exe files
;   SRC      repository root (icons, README)
;   LICFILE  LICENCE with CRLF line endings
;   OUTFILE  output path of the setup .exe
;
; Installs PuTTYX into its own folder (default C:\Program Files\PuTTYX),
; next to any official PuTTY. Saved sessions live in the registry under
; PuTTY's usual key, so they are shared with PuTTY and are never touched
; by installing or uninstalling. Supports the standard NSIS switches:
;   PuTTYX-x.y.z-setup.exe /S [/D=C:\path]     silent install
;   uninstall.exe /S                           silent uninstall

Unicode true
ManifestDPIAware true
SetCompressor /SOLID lzma
RequestExecutionLevel admin

!macro RequireDefine NAME
  !ifndef ${NAME}
    !error "${NAME} is not defined: build with puttyx/build-installer.sh"
  !endif
!macroend
!insertmacro RequireDefine VERSION
!insertmacro RequireDefine DIST
!insertmacro RequireDefine SRC
!insertmacro RequireDefine LICFILE
!insertmacro RequireDefine OUTFILE

!define APPNAME   "PuTTYX"
!define PUBLISHER "PuTTYX (unofficial PuTTY fork)"
!define URL       "https://github.com/AntonieGeerts/PuTTYX"
!define UNINSTKEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\PuTTYX"
; Must match get_app_user_model_id() in windows/putty.c, so that pinned
; shortcuts, running windows and the jump list share one taskbar entry.
!define APPID     "SimonTatham.PuTTY"

Name "${APPNAME} ${VERSION}"
OutFile "${OUTFILE}"
InstallDir "$PROGRAMFILES64\PuTTYX"
BrandingText "${APPNAME} ${VERSION}"

VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "${APPNAME}"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "FileDescription" "${APPNAME} ${VERSION} Setup"
VIAddVersionKey "CompanyName" "${PUBLISHER}"
VIAddVersionKey "LegalCopyright" "PuTTY is copyright 1997-2026 Simon Tatham and contributors (MIT licence)"

!include MUI2.nsh
!include LogicLib.nsh
!include x64.nsh
!include FileFunc.nsh
!include Win\COM.nsh
!include Win\Propkey.nsh

!define MUI_ICON   "${SRC}/windows/puttyins.ico"
!define MUI_UNICON "${SRC}/windows/puttyins.ico"
!define MUI_ABORTWARNING

!define MUI_WELCOMEPAGE_TEXT "This will install ${APPNAME} ${VERSION}: PuTTY 0.85 with drag-and-drop tab groups, Close All Other PuTTY Windows, and Upload/Download File over your open SSH session.$\r$\n$\r$\nIt installs next to any existing PuTTY and uses the same saved sessions.$\r$\n$\r$\nClick Next to continue."
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${LICFILE}"
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_RUN
!define MUI_FINISHPAGE_RUN_TEXT "Start ${APPNAME}"
!define MUI_FINISHPAGE_RUN_FUNCTION LaunchPuTTYX
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"

Function .onInit
  ${IfNot} ${RunningX64}
    MessageBox MB_OK|MB_ICONSTOP "${APPNAME} is a 64-bit program and needs 64-bit Windows." /SD IDOK
    Abort
  ${EndIf}
  SetRegView 64
  ; Upgrades go where the last install went, unless /D= chose a folder.
  ${If} $INSTDIR == "$PROGRAMFILES64\PuTTYX"
    ReadRegStr $0 HKLM "${UNINSTKEY}" "InstallLocation"
    ${If} $0 != ""
      StrCpy $INSTDIR $0
    ${EndIf}
  ${EndIf}
FunctionEnd

Function un.onInit
  SetRegView 64
FunctionEnd

; Start PuTTYX from the Finish page without inheriting the installer's
; administrator rights (an elevated PuTTY can't join normal tab groups).
Function LaunchPuTTYX
  Exec '"$WINDIR\explorer.exe" "$INSTDIR\putty.exe"'
FunctionEnd

; Stop before overwriting a tool that is running from $INSTDIR (an
; upgrade while PuTTYX or Pageant is open): a running .exe can't be
; opened for writing.
!macro CheckNotRunning NAME
  ${If} ${FileExists} "$INSTDIR\${NAME}.exe"
    ${Do}
      ClearErrors
      FileOpen $0 "$INSTDIR\${NAME}.exe" a
      ${IfNot} ${Errors}
        FileClose $0
        ${Break}
      ${EndIf}
      ${IfCmd} MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "${NAME}.exe is running from $INSTDIR.$\r$\n$\r$\nClose all ${APPNAME} windows (and Pageant, if it is running), then click Retry." /SD IDCANCEL IDCANCEL ${||} Abort ${|}
    ${Loop}
  ${EndIf}
!macroend

Function CheckNotRunning
  Push $0
  !insertmacro CheckNotRunning putty
  !insertmacro CheckNotRunning puttytel
  !insertmacro CheckNotRunning plink
  !insertmacro CheckNotRunning pscp
  !insertmacro CheckNotRunning psftp
  !insertmacro CheckNotRunning puttygen
  !insertmacro CheckNotRunning pageant
  Pop $0
FunctionEnd

; Create shortcut $R0 -> $R1, tagged with the PuTTY AppUserModelID.
Function MakeShortcut
  Push $0
  Push $1
  Push $2
  Push $3
  Push $4
  !insertmacro ComHlpr_CreateInProcInstance ${CLSID_ShellLink} ${IID_IShellLink} r0 ""
  ${If} $0 P<> 0
    ${IShellLink::SetPath} $0 '("$R1").r1'
    ${IShellLink::SetWorkingDirectory} $0 '("$INSTDIR")'
    ${IShellLink::SetIconLocation} $0 '("$R1",0)'
    ${If} $1 = 0
      ${IUnknown::QueryInterface} $0 '("${IID_IPropertyStore}",.r1)'
      ${If} $1 P<> 0
        System::Call '*(&w64 "${APPID}")p.r4'
        System::Call '*(&i2 ${VT_LPWSTR}, &i6 0, p r4, &i4 0, &i4 0)p.r3'
        System::Call '*${SYSSTRUCT_PROPERTYKEY}(${PKEY_AppUserModel_ID})p.r2'
        ${IPropertyStore::SetValue} $1 '($2,$3)'
        ${IPropertyStore::Commit} $1 ""
        System::Free $2
        System::Free $3
        System::Free $4
        ${IUnknown::Release} $1 ""
      ${EndIf}
      ${IUnknown::QueryInterface} $0 '("${IID_IPersistFile}",.r1)'
      ${If} $1 P<> 0
        ${IPersistFile::Save} $1 '("$R0",1)'
        ${IUnknown::Release} $1 ""
      ${EndIf}
    ${EndIf}
    ${IUnknown::Release} $0 ""
  ${EndIf}
  ${IfNot} ${FileExists} "$R0"
    CreateShortcut "$R0" "$R1"        ; plain fallback
  ${EndIf}
  Pop $4
  Pop $3
  Pop $2
  Pop $1
  Pop $0
FunctionEnd

!macro Shortcut LNK TARGET
  StrCpy $R0 "${LNK}"
  StrCpy $R1 "${TARGET}"
  Call MakeShortcut
!macroend

Section "${APPNAME} and tools" SecMain
  SectionIn RO
  Call CheckNotRunning
  SetOutPath "$INSTDIR"
  File "${DIST}/putty.exe"
  File "${DIST}/puttytel.exe"
  File "${DIST}/plink.exe"
  File "${DIST}/pscp.exe"
  File "${DIST}/psftp.exe"
  File "${DIST}/puttygen.exe"
  File "${DIST}/pageant.exe"
  File "/oname=LICENCE.txt" "${LICFILE}"
  File "/oname=README.md" "${SRC}/README.md"
  WriteUninstaller "$INSTDIR\uninstall.exe"

  WriteRegStr HKLM "${UNINSTKEY}" "DisplayName" "${APPNAME}"
  WriteRegStr HKLM "${UNINSTKEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKLM "${UNINSTKEY}" "Publisher" "${PUBLISHER}"
  WriteRegStr HKLM "${UNINSTKEY}" "DisplayIcon" "$INSTDIR\putty.exe,0"
  WriteRegStr HKLM "${UNINSTKEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKLM "${UNINSTKEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr HKLM "${UNINSTKEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  WriteRegStr HKLM "${UNINSTKEY}" "URLInfoAbout" "${URL}"
  WriteRegStr HKLM "${UNINSTKEY}" "HelpLink" "${URL}"
  WriteRegDWORD HKLM "${UNINSTKEY}" "NoModify" 1
  WriteRegDWORD HKLM "${UNINSTKEY}" "NoRepair" 1
  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  WriteRegDWORD HKLM "${UNINSTKEY}" "EstimatedSize" $0
SectionEnd

Section "Start Menu shortcuts" SecStartMenu
  SetShellVarContext all
  CreateDirectory "$SMPROGRAMS\${APPNAME}"
  !insertmacro Shortcut "$SMPROGRAMS\${APPNAME}\${APPNAME}.lnk" "$INSTDIR\putty.exe"
  !insertmacro Shortcut "$SMPROGRAMS\${APPNAME}\PuTTYgen.lnk" "$INSTDIR\puttygen.exe"
  !insertmacro Shortcut "$SMPROGRAMS\${APPNAME}\Pageant.lnk" "$INSTDIR\pageant.exe"
  !insertmacro Shortcut "$SMPROGRAMS\${APPNAME}\PSFTP.lnk" "$INSTDIR\psftp.exe"
SectionEnd

Section "Desktop shortcut" SecDesktop
  SetShellVarContext all
  !insertmacro Shortcut "$DESKTOP\${APPNAME}.lnk" "$INSTDIR\putty.exe"
SectionEnd

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SecMain} "PuTTYX, PuTTYtel, Plink, PSCP, PSFTP, PuTTYgen and Pageant."
  !insertmacro MUI_DESCRIPTION_TEXT ${SecStartMenu} "A ${APPNAME} folder in the Start Menu."
  !insertmacro MUI_DESCRIPTION_TEXT ${SecDesktop} "A ${APPNAME} icon on the desktop."
!insertmacro MUI_FUNCTION_DESCRIPTION_END

Section "Uninstall"
  SetShellVarContext all
  Delete "$DESKTOP\${APPNAME}.lnk"
  Delete "$SMPROGRAMS\${APPNAME}\${APPNAME}.lnk"
  Delete "$SMPROGRAMS\${APPNAME}\PuTTYgen.lnk"
  Delete "$SMPROGRAMS\${APPNAME}\Pageant.lnk"
  Delete "$SMPROGRAMS\${APPNAME}\PSFTP.lnk"
  RMDir "$SMPROGRAMS\${APPNAME}"

  Delete "$INSTDIR\putty.exe"
  Delete "$INSTDIR\puttytel.exe"
  Delete "$INSTDIR\plink.exe"
  Delete "$INSTDIR\pscp.exe"
  Delete "$INSTDIR\psftp.exe"
  Delete "$INSTDIR\puttygen.exe"
  Delete "$INSTDIR\pageant.exe"
  Delete "$INSTDIR\LICENCE.txt"
  Delete "$INSTDIR\README.md"
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"                    ; only if empty

  DeleteRegKey HKLM "${UNINSTKEY}"
  ; Saved sessions (HKCU\Software\SimonTatham) are shared with PuTTY: kept.
SectionEnd
