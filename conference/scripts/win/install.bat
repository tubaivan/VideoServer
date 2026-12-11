@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Copyright (C) 2026 Ivan Stoev
rem
rem Conference client installer: double-click, or
rem   install.bat [client-bundle.tar.gz]
rem Installs for the current user (no administrator rights). The work is done
rem by install.ps1 next to this file.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" %*
echo.
pause
