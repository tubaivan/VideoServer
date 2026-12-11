@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Copyright (C) 2026 Ivan Stoev
rem
rem Removes the Conference client of the current user: the program and its
rem shortcuts. Asks before removing the settings and the certificate.
setlocal
set "APPDIR=%LOCALAPPDATA%\Programs\Conference"
set "CONFDIR=%APPDATA%\conference"

tasklist /fi "imagename eq conference-client-gui.exe" | find /i "conference-client-gui.exe" >nul
if not errorlevel 1 (
  echo Close the Conference program first.
  pause
  exit /b 1
)

del "%APPDATA%\Microsoft\Windows\Start Menu\Programs\Conference.lnk" 2>nul
del "%USERPROFILE%\Desktop\Conference.lnk" 2>nul
for /f "usebackq delims=" %%D in (`powershell.exe -NoProfile -Command "[Environment]::GetFolderPath('Desktop')"`) do del "%%D\Conference.lnk" 2>nul
echo Removed the shortcuts.

set "ANSWER=n"
set /p "ANSWER=Also remove your settings and client certificate (%CONFDIR%)? [y/N]: "
if /i "%ANSWER%"=="y" (
  rmdir /s /q "%CONFDIR%"
  echo Removed the settings.
) else (
  echo Kept the settings in %CONFDIR%.
)

rem Last: this script may run from inside the program folder.
echo Removing %APPDIR% ...
cd /d "%TEMP%"
start "" /b cmd /c "timeout /t 1 >nul & rmdir /s /q "%APPDIR%""
echo Done.
pause
