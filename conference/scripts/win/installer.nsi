; SPDX-License-Identifier: GPL-3.0-or-later
; Copyright (C) 2026 Ivan Stoev
;
; This file is part of VideoServer.
;
; VideoServer is free software: you can redistribute it and/or modify it under
; the terms of the GNU General Public License as published by the Free Software
; Foundation, either version 3 of the License, or (at your option) any later
; version.
;
; VideoServer is distributed in the hope that it will be useful, but WITHOUT
; ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
; FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
;
; You should have received a copy of the GNU General Public License along with
; VideoServer. If not, see <https://www.gnu.org/licenses/>.
;
; Conference client setup.exe (NSIS 3, only the plugins NSIS ships with).
; Built by scripts/win/package.py, which defines:
;   VERSION, PIN (server SPKI pin), APPDIR (staged program: bin, lib, libexec),
;   LICENSE, OUTFILE, and with --with-key BUNDLEDIR (the unpacked client
;   bundle: bundle.conf, server.pin, NAME.crt, NAME.key).
;
; Per user, no administrator rights:
;   program   %LOCALAPPDATA%\Programs\Conference (+ uninstall.exe, server.pin)
;   settings  %APPDATA%\conference\client.conf + the client certificate
;   shortcuts Start menu, desktop; "Apps & features" entry (HKCU)
;
; Install: with the bundle built in (--with-key), or a .tar.gz bundle next to
; setup.exe (or /BUNDLE=path, or chosen on a page). Without a bundle it updates
; an installed client of the same server, keeping all settings.
; Silent: setup.exe /S [/BUNDLE=x.tar.gz] [/SERVER=addr] [/NAME=name]
;         uninstall.exe /S [/PURGE]   (/PURGE also deletes settings and key)

Target amd64-unicode
ManifestDPIAware true
RequestExecutionLevel user
SetCompressor /SOLID lzma

!include MUI2.nsh
!include nsDialogs.nsh
!include LogicLib.nsh
!include FileFunc.nsh
!include WinVer.nsh
!include WordFunc.nsh

!define APPNAME "Conference"
!define EXE "conference-client-gui.exe"
!define UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\Conference"
!define CONFDIR "$APPDATA\conference"

Name "${APPNAME}"
OutFile "${OUTFILE}"
InstallDir "$LOCALAPPDATA\Programs\Conference"
BrandingText "${APPNAME} ${VERSION}"
VIProductVersion "${VERSION}.0"
VIAddVersionKey /LANG=0 "ProductName" "${APPNAME}"
VIAddVersionKey /LANG=0 "ProductVersion" "${VERSION}"
VIAddVersionKey /LANG=0 "FileVersion" "${VERSION}"
VIAddVersionKey /LANG=0 "FileDescription" "${APPNAME} client setup"
VIAddVersionKey /LANG=0 "LegalCopyright" "Ivan Stoev, GPL-3.0-or-later"

Var Mode        ; install | update
Var Bundle      ; external bundle path ("" when built in)
Var BDir        ; unpacked bundle
Var CertName
Var Port
Var Addr
Var DispName
Var HasConf     ; 1 if client.conf exists
Var Err
Var FBundle
Var FAddr
Var FName

!define MUI_ABORTWARNING

Page custom BundlePage BundleLeave
Page custom SettingsPage SettingsLeave
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_TEXT "$(FinishText)"
!define MUI_FINISHPAGE_RUN "$INSTDIR\bin\${EXE}"
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"
!insertmacro MUI_LANGUAGE "Bulgarian"

; --- texts ---------------------------------------------------------------------
LangString OldWindows ${LANG_ENGLISH} "Windows 10 or newer is needed."
LangString OldWindows ${LANG_BULGARIAN} "Нужен е Windows 10 или по-нов."
LangString BundleTitle ${LANG_ENGLISH} "Client bundle"
LangString BundleTitle ${LANG_BULGARIAN} "Клиентски пакет"
LangString BundleSub ${LANG_ENGLISH} "Your certificate, from the server administrator"
LangString BundleSub ${LANG_BULGARIAN} "Вашият сертификат, от администратора на сървъра"
LangString BundleText ${LANG_ENGLISH} "Choose the client bundle (.tar.gz) you got from the server administrator. It holds your certificate and private key: delete it after the installation."
LangString BundleText ${LANG_BULGARIAN} "Изберете клиентския пакет (.tar.gz) от администратора на сървъра. Той съдържа сертификата и частния ви ключ: изтрийте го след инсталирането."
LangString Browse ${LANG_ENGLISH} "Browse..."
LangString Browse ${LANG_BULGARIAN} "Избор..."
LangString NoBundle ${LANG_ENGLISH} "Choose the client bundle file."
LangString NoBundle ${LANG_BULGARIAN} "Изберете файла с клиентския пакет."
LangString SettingsTitle ${LANG_ENGLISH} "Settings"
LangString SettingsTitle ${LANG_BULGARIAN} "Настройки"
LangString SettingsSub ${LANG_ENGLISH} "Server address and your name"
LangString SettingsSub ${LANG_BULGARIAN} "Адрес на сървъра и вашето име"
LangString AddrLabel ${LANG_ENGLISH} "Server address:"
LangString AddrLabel ${LANG_BULGARIAN} "Адрес на сървъра:"
LangString NameLabel ${LANG_ENGLISH} "Your display name (others see it):"
LangString NameLabel ${LANG_BULGARIAN} "Вашето име (другите го виждат):"
LangString NameKeep ${LANG_ENGLISH} "Leave the name empty to keep the current one."
LangString NameKeep ${LANG_BULGARIAN} "Оставете името празно, за да запазите сегашното."
LangString BadAddr ${LANG_ENGLISH} "Enter the server address (letters, digits, '.', ':', '-')."
LangString BadAddr ${LANG_BULGARIAN} "Въведете адреса на сървъра (букви, цифри, '.', ':', '-')."
LangString BadName ${LANG_ENGLISH} "The name must not be empty or contain '#'."
LangString BadName ${LANG_BULGARIAN} "Името не може да е празно или да съдържа '#'."
LangString NotBundle ${LANG_ENGLISH} "This is not a client bundle:"
LangString NotBundle ${LANG_BULGARIAN} "Това не е клиентски пакет:"
LangString OtherServer ${LANG_ENGLISH} "This client bundle is for another server than this program (the server pins differ)."
LangString OtherServer ${LANG_BULGARIAN} "Клиентският пакет е за друг сървър, не за тази програма (пиновете на сървъра се различават)."
LangString OtherInstalled ${LANG_ENGLISH} "The installed Conference client is for another server. Run setup with a client bundle for this one."
LangString OtherInstalled ${LANG_BULGARIAN} "Инсталираният клиент е за друг сървър. Пуснете инсталацията с клиентски пакет за този."
LangString NeedBundle ${LANG_ENGLISH} "No client bundle: put it next to setup.exe or give /BUNDLE=file."
LangString NeedBundle ${LANG_BULGARIAN} "Няма клиентски пакет: сложете го до setup.exe или дайте /BUNDLE=файл."
LangString Running ${LANG_ENGLISH} "Close the Conference program first, then click Retry."
LangString Running ${LANG_BULGARIAN} "Затворете програмата Conference и натиснете Retry."
LangString KeyAcl ${LANG_ENGLISH} "Cannot restrict access to the private key:"
LangString KeyAcl ${LANG_BULGARIAN} "Достъпът до частния ключ не може да се ограничи:"
LangString SetupFailed ${LANG_ENGLISH} "Writing the settings failed:"
LangString SetupFailed ${LANG_BULGARIAN} "Записът на настройките не успя:"
LangString Updating ${LANG_ENGLISH} "Updating the installed client; settings and certificate are kept."
LangString Updating ${LANG_BULGARIAN} "Обновяване на инсталирания клиент; настройките и сертификатът се запазват."
LangString FinishText ${LANG_ENGLISH} "Conference is installed: start it from the Start menu or the desktop.$\r$\n$\r$\nOn the first call Windows may ask about network access: allow it for private networks.$\r$\n$\r$\nThe client bundle (or a setup file with the key built in) contains your private key: delete it now."
LangString FinishText ${LANG_BULGARIAN} "Conference е инсталиран: стартирайте го от менюто Старт или от работния плот.$\r$\n$\r$\nПри първия разговор Windows може да попита за мрежов достъп: разрешете го за частни мрежи.$\r$\n$\r$\nКлиентският пакет (или инсталация с вграден ключ) съдържа частния ви ключ: изтрийте го сега."
LangString PurgeAsk ${LANG_ENGLISH} "Also delete your settings and client certificate (${CONFDIR})?"
LangString PurgeAsk ${LANG_BULGARIAN} "Да се изтрият ли и настройките и клиентският сертификат (${CONFDIR})?"

; --- helpers -------------------------------------------------------------------
; Fail message: shown (or only the exit code when silent), then quit.
!macro FAIL msg
  MessageBox MB_OK|MB_ICONSTOP "${msg}" /SD IDOK
  SetErrorLevel 2
  Quit
!macroend
; The same inside a section: stop the installation.
!macro FAIL_INSTALL msg
  MessageBox MB_OK|MB_ICONSTOP "${msg}" /SD IDOK
  SetErrorLevel 2
  Abort
!macroend

; $R0 -> $R1 = 1 if $R0 contains '#', else 0.
Function HasHash
  Push $R2
  Push $R3
  StrCpy $R1 0
  StrCpy $R2 0
  ${Do}
    StrCpy $R3 $R0 1 $R2
    ${If} $R3 == ""
      ${ExitDo}
    ${EndIf}
    ${If} $R3 == "#"
      StrCpy $R1 1
      ${ExitDo}
    ${EndIf}
    IntOp $R2 $R2 + 1
  ${Loop}
  Pop $R3
  Pop $R2
FunctionEnd

; $R0 -> $R0 without trailing CR, LF, spaces and tabs.
Function TrimRight
  Push $R1
  loop:
    StrCpy $R1 $R0 1 -1
    ${If} $R1 == "$\r"
    ${OrIf} $R1 == "$\n"
    ${OrIf} $R1 == " "
    ${OrIf} $R1 == "$\t"
      StrCpy $R0 $R0 -1
      Goto loop
    ${EndIf}
  Pop $R1
FunctionEnd

; Reads $BDir (bundle.conf, server.pin, NAME.crt/.key). Sets CertName, Port,
; Addr (if not given); $Err = "" or the reason.
Function ReadBundle
  Push $0
  Push $1
  Push $R0
  StrCpy $Err ""
  StrCpy $CertName ""
  StrCpy $Port "8443"
  ClearErrors
  FileOpen $0 "$BDir\bundle.conf" r
  ${If} ${Errors}
    StrCpy $Err "$(NotBundle) $Bundle"
    Goto done
  ${EndIf}
  ${Do}
    ClearErrors
    FileRead $0 $R0
    ${If} ${Errors}
      ${ExitDo}
    ${EndIf}
    Call TrimRight
    StrCpy $1 $R0 5
    ${If} $1 == "name="
      StrCpy $CertName $R0 "" 5
    ${ElseIf} $1 == "port="
      StrCpy $Port $R0 "" 5
    ${EndIf}
    StrCpy $1 $R0 17
    ${If} $1 == "server_addresses="
    ${AndIf} $Addr == ""
      StrCpy $Addr $R0 "" 17
      ${WordFind} $Addr "," "+1" $1   ; first address
      StrCpy $Addr $1
    ${EndIf}
  ${Loop}
  FileClose $0
  ${If} $CertName == ""
  ${OrIfNot} ${FileExists} "$BDir\$CertName.crt"
  ${OrIfNot} ${FileExists} "$BDir\$CertName.key"
  ${OrIfNot} ${FileExists} "$BDir\server.pin"
    StrCpy $Err "$(NotBundle) $Bundle"
    Goto done
  ${EndIf}
  FileOpen $0 "$BDir\server.pin" r
  FileRead $0 $R0
  FileClose $0
  Call TrimRight
  ${If} $R0 != "${PIN}"
    StrCpy $Err "$(OtherServer)"
  ${EndIf}
done:
  Pop $R0
  Pop $1
  Pop $0
FunctionEnd

; Unpacks $Bundle into $BDir with Windows' tar.exe; then ReadBundle.
Function ExtractBundle
  RMDir /r "$PLUGINSDIR\bundle"
  CreateDirectory "$PLUGINSDIR\bundle"
  StrCpy $BDir "$PLUGINSDIR\bundle"
  nsExec::ExecToStack '"$SYSDIR\tar.exe" -xzf "$Bundle" -C "$BDir"'
  Pop $0
  Pop $1
  ${If} $0 != 0
    StrCpy $Err "$(NotBundle) $Bundle"
    Return
  ${EndIf}
  Call ReadBundle
FunctionEnd

Function .onInit
  ${IfNot} ${AtLeastWin10}
    !insertmacro FAIL "$(OldWindows)"
  ${EndIf}
  InitPluginsDir
  StrCpy $Mode "install"
  ${GetParameters} $0
  ClearErrors
  ${GetOptions} $0 "/BUNDLE=" $Bundle
  ${GetOptions} $0 "/SERVER=" $Addr
  ${GetOptions} $0 "/NAME=" $DispName
  StrCpy $HasConf 0
  ${If} ${FileExists} "${CONFDIR}\client.conf"
    StrCpy $HasConf 1
  ${EndIf}

!ifdef BUNDLEDIR
  ; The bundle is built in (package.py --with-key).
  StrCpy $Bundle ""
  StrCpy $BDir "$PLUGINSDIR\bundle"
  SetOutPath $BDir
  File /r "${BUNDLEDIR}\*.*"
  Call ReadBundle
  ${If} $Err != ""
    !insertmacro FAIL "$Err"
  ${EndIf}
!else
  ${If} $Bundle == ""
    ; A bundle next to setup.exe (the first .tar.gz there).
    FindFirst $1 $2 "$EXEDIR\*.tar.gz"
    ${If} $2 != ""
      StrCpy $Bundle "$EXEDIR\$2"
    ${EndIf}
    FindClose $1
  ${EndIf}
  ${If} $Bundle != ""
    Call ExtractBundle
    ${If} $Err != ""
      ${If} ${Silent}
        !insertmacro FAIL "$Err"
      ${EndIf}
      ; Not usable (another .tar.gz?): the bundle page asks.
      StrCpy $BDir ""
    ${EndIf}
  ${ElseIf} ${FileExists} "$INSTDIR\server.pin"
  ${AndIf} $HasConf == 1
    ; No bundle: update the installed client, if it is for this server.
    FileOpen $1 "$INSTDIR\server.pin" r
    FileRead $1 $R0
    FileClose $1
    Call TrimRight
    ${If} $R0 != "${PIN}"
      !insertmacro FAIL "$(OtherInstalled)"
    ${EndIf}
    StrCpy $Mode "update"
  ${ElseIf} ${Silent}
    !insertmacro FAIL "$(NeedBundle)"
  ${EndIf}
!endif

  ${If} ${Silent}
  ${AndIf} $Mode == "install"
  ${AndIf} $DispName == ""
  ${AndIf} $HasConf == 0
    ReadEnvStr $DispName "USERNAME"
  ${EndIf}
FunctionEnd

; --- pages ---------------------------------------------------------------------
Function BundlePage
  ${If} $Mode == "update"
  ${OrIf} $BDir != ""
    Abort
  ${EndIf}
  !insertmacro MUI_HEADER_TEXT "$(BundleTitle)" "$(BundleSub)"
  nsDialogs::Create 1018
  Pop $0
  ${NSD_CreateLabel} 0 0 100% 36u "$(BundleText)"
  Pop $0
  ${NSD_CreateFileRequest} 0 44u 75% 13u "$Bundle"
  Pop $FBundle
  ${NSD_CreateBrowseButton} 77% 43u 23% 15u "$(Browse)"
  Pop $0
  ${NSD_OnClick} $0 OnBrowse
  nsDialogs::Show
FunctionEnd

Function OnBrowse
  ${NSD_GetText} $FBundle $1
  nsDialogs::SelectFileDialog open "$1" "*.tar.gz|*.tar.gz|*.*|*.*"
  Pop $1
  ${If} $1 != ""
    ${NSD_SetText} $FBundle $1
  ${EndIf}
FunctionEnd

Function BundleLeave
  ${NSD_GetText} $FBundle $Bundle
  ${IfNot} ${FileExists} "$Bundle"
    MessageBox MB_OK|MB_ICONEXCLAMATION "$(NoBundle)"
    Abort
  ${EndIf}
  Call ExtractBundle
  ${If} $Err != ""
    MessageBox MB_OK|MB_ICONEXCLAMATION "$Err"
    StrCpy $BDir ""
    Abort
  ${EndIf}
FunctionEnd

Function SettingsPage
  ${If} $Mode == "update"
    Abort
  ${EndIf}
  !insertmacro MUI_HEADER_TEXT "$(SettingsTitle)" "$(SettingsSub)"
  ${If} $DispName == ""
  ${AndIf} $HasConf == 0
    ReadEnvStr $DispName "USERNAME"
  ${EndIf}
  nsDialogs::Create 1018
  Pop $0
  ${NSD_CreateLabel} 0 0 100% 10u "$(AddrLabel)"
  Pop $0
  ${NSD_CreateText} 0 12u 60% 13u "$Addr"
  Pop $FAddr
  ${NSD_CreateLabel} 0 34u 100% 10u "$(NameLabel)"
  Pop $0
  ${NSD_CreateText} 0 46u 60% 13u "$DispName"
  Pop $FName
  ${If} $HasConf == 1
    ${NSD_CreateLabel} 0 64u 100% 10u "$(NameKeep)"
    Pop $0
  ${EndIf}
  nsDialogs::Show
FunctionEnd

Function SettingsLeave
  ${NSD_GetText} $FAddr $Addr
  ${NSD_GetText} $FName $DispName
  ${If} $Addr == ""
    MessageBox MB_OK|MB_ICONEXCLAMATION "$(BadAddr)"
    Abort
  ${EndIf}
  StrCpy $R0 $DispName
  Call HasHash
  ${If} $R1 == 1
    MessageBox MB_OK|MB_ICONEXCLAMATION "$(BadName)"
    Abort
  ${EndIf}
  ${If} $DispName == ""
  ${AndIf} $HasConf == 0
    MessageBox MB_OK|MB_ICONEXCLAMATION "$(BadName)"
    Abort
  ${EndIf}
FunctionEnd

; --- install -------------------------------------------------------------------
; Waits until the program is closed (a running .exe cannot be opened for writing).
!macro WAIT_CLOSED un
Function ${un}WaitClosed
  ${DoWhile} ${FileExists} "$INSTDIR\bin\${EXE}"
    ClearErrors
    FileOpen $0 "$INSTDIR\bin\${EXE}" a
    ${IfNot} ${Errors}
      FileClose $0
      ${ExitDo}
    ${EndIf}
    MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "$(Running)" /SD IDCANCEL IDRETRY retry
    SetErrorLevel 3
    Quit
  retry:
  ${Loop}
FunctionEnd
!macroend
!insertmacro WAIT_CLOSED ""
!insertmacro WAIT_CLOSED "un."

Section "Conference"
  Call WaitClosed
  ${If} $Mode == "update"
    DetailPrint "$(Updating)"
  ${EndIf}

  ; Program: replace the old files completely.
  RMDir /r "$INSTDIR\bin"
  RMDir /r "$INSTDIR\lib"
  RMDir /r "$INSTDIR\libexec"
  SetOutPath "$INSTDIR"
  File /r "${APPDIR}\*.*"
  File "/oname=LICENSE.txt" "${LICENSE}"
  ; The server this installation is for: later setups update it without a bundle.
  FileOpen $0 "$INSTDIR\server.pin" w
  FileWrite $0 "${PIN}$\r$\n"
  FileClose $0
  WriteUninstaller "$INSTDIR\uninstall.exe"

  ${If} $Mode == "install"
    ; Certificate and key (the key readable by this user only).
    CreateDirectory "${CONFDIR}"
    CopyFiles /SILENT "$BDir\$CertName.crt" "${CONFDIR}"
    CopyFiles /SILENT "$BDir\$CertName.key" "${CONFDIR}"
    ReadEnvStr $1 "USERDOMAIN"
    ReadEnvStr $2 "USERNAME"
    nsExec::ExecToStack '"$SYSDIR\icacls.exe" "${CONFDIR}\$CertName.key" /inheritance:r /grant:r "$1\$2:(F)"'
    Pop $0
    Pop $3
    ${If} $0 != 0
      RMDir /r "$BDir"
      !insertmacro FAIL_INSTALL "$(KeyAcl) ${CONFDIR}\$CertName.key$\r$\n$3"
    ${EndIf}
    RMDir /r "$BDir"

    ; client.conf: the program writes it (UTF-8, other settings kept).
    FileOpen $0 "$PLUGINSDIR\setup.txt" w
    FileWriteUTF16LE /BOM $0 "server_ip=$Addr$\r$\n"
    FileWriteUTF16LE $0 "port=$Port$\r$\n"
    FileWriteUTF16LE $0 "name=$DispName$\r$\n"
    FileWriteUTF16LE $0 "cert=$CertName.crt$\r$\n"
    FileWriteUTF16LE $0 "key=$CertName.key$\r$\n"
    FileClose $0
    ExecWait '"$INSTDIR\bin\${EXE}" --apply-setup "$PLUGINSDIR\setup.txt"' $0
    ${If} $0 != 0
      StrCpy $1 ""
      ClearErrors
      FileOpen $2 "$PLUGINSDIR\setup.txt.err" r
      ${IfNot} ${Errors}
        FileRead $2 $1
        FileClose $2
      ${EndIf}
      !insertmacro FAIL_INSTALL "$(SetupFailed) $1"
    ${EndIf}
    DetailPrint "${CONFDIR}\client.conf"
  ${EndIf}

  ; Shortcuts and the "Apps & features" entry.
  SetShellVarContext current
  CreateShortcut "$SMPROGRAMS\${APPNAME}.lnk" "$INSTDIR\bin\${EXE}"
  CreateShortcut "$DESKTOP\${APPNAME}.lnk" "$INSTDIR\bin\${EXE}"
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayName" "${APPNAME}"
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "${UNINST_KEY}" "Publisher" "VideoServer"
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayIcon" "$INSTDIR\bin\${EXE}"
  WriteRegStr HKCU "${UNINST_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNINST_KEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr HKCU "${UNINST_KEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  WriteRegDWORD HKCU "${UNINST_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINST_KEY}" "NoRepair" 1
  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  WriteRegDWORD HKCU "${UNINST_KEY}" "EstimatedSize" $0
SectionEnd

; --- uninstall -----------------------------------------------------------------
Section "Uninstall"
  Call un.WaitClosed
  SetShellVarContext current
  Delete "$SMPROGRAMS\${APPNAME}.lnk"
  Delete "$DESKTOP\${APPNAME}.lnk"
  DeleteRegKey HKCU "${UNINST_KEY}"
  RMDir /r "$INSTDIR\bin"
  RMDir /r "$INSTDIR\lib"
  RMDir /r "$INSTDIR\libexec"
  Delete "$INSTDIR\server.pin"
  Delete "$INSTDIR\LICENSE.txt"
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"

  ${un.GetParameters} $0
  ClearErrors
  ${un.GetOptions} $0 "/PURGE" $1
  ${If} ${Errors}
    MessageBox MB_YESNO|MB_ICONQUESTION "$(PurgeAsk)" /SD IDNO IDYES purge
    Goto end
  ${EndIf}
purge:
  RMDir /r "${CONFDIR}"
end:
SectionEnd
