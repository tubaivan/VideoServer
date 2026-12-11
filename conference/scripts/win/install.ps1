# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Ivan Stoev
#
# This file is part of VideoServer.
#
# VideoServer is free software: you can redistribute it and/or modify it under
# the terms of the GNU General Public License as published by the Free Software
# Foundation, either version 3 of the License, or (at your option) any later
# version.
#
# VideoServer is distributed in the hope that it will be useful, but WITHOUT
# ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
# FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License along with
# VideoServer. If not, see <https://www.gnu.org/licenses/>.
#
# Conference client installer for Windows 10/11, started by install.bat.
# Installs for the current user only (no administrator rights):
#   program   %LOCALAPPDATA%\Programs\Conference
#   settings  %APPDATA%\conference\client.conf + the client certificate
#   shortcuts Start menu and desktop
# The client bundle (.tar.gz from the server administrator) holds the client
# certificate, its private key and the server address. Re-running updates
# the program and keeps your settings (levels, devices, camera); without a
# bundle it updates an installation for the same server (server.pin).

param([string]$Bundle)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$appDir = Join-Path $env:LOCALAPPDATA 'Programs\Conference'
$confDir = Join-Path $env:APPDATA 'conference'
$exeName = 'conference-client-gui'

function Fail([string]$msg) {
  Write-Host ''
  Write-Host "ERROR: $msg" -ForegroundColor Red
  exit 1
}
function Ok([string]$msg) { Write-Host "  $msg" -ForegroundColor Green }

function Install-Program {
  if (Get-Process -Name $exeName -ErrorAction SilentlyContinue) {
    Fail 'close the Conference program first, then run install.bat again'
  }
  if (Test-Path $appDir) { Remove-Item -LiteralPath $appDir -Recurse -Force }
  New-Item -ItemType Directory -Path $appDir | Out-Null
  Copy-Item -Path (Join-Path $here 'app\*') -Destination $appDir -Recurse
  Copy-Item -LiteralPath (Join-Path $here 'uninstall.bat') -Destination $appDir
  # The server this installation is for: later packages update it without a bundle.
  Copy-Item -LiteralPath (Join-Path $here 'server.pin') -Destination $appDir
  # Files from a downloaded zip carry the "downloaded from the Internet" mark.
  Get-ChildItem -LiteralPath $appDir -Recurse -File | Unblock-File
  Ok "program: $appDir"
}

function Install-Shortcuts {
  $shell = New-Object -ComObject WScript.Shell
  $target = Join-Path $appDir "bin\$exeName.exe"
  foreach ($folder in @([Environment]::GetFolderPath('Programs'),
                        [Environment]::GetFolderPath('Desktop'))) {
    $lnk = $shell.CreateShortcut((Join-Path $folder 'Conference.lnk'))
    $lnk.TargetPath = $target
    $lnk.WorkingDirectory = Split-Path $target
    $lnk.Description = 'Conference: audio/video rooms and chat'
    $lnk.Save()
  }
  Ok 'shortcuts: Start menu and desktop ("Conference")'
}

function Write-Done {
  Write-Host ''
  Write-Host 'Done. Start "Conference" from the Start menu or the desktop.' -ForegroundColor Cyan
  Write-Host 'On the first call Windows may ask to allow network access: allow it for'
  Write-Host 'private networks (audio/video use UDP).'
  Write-Host "Log file: $env:LOCALAPPDATA\conference\client.log"
}

Write-Host 'Conference client installation' -ForegroundColor Cyan
Write-Host ''

if (-not (Test-Path (Join-Path $here 'app\bin\conference-client-gui.exe'))) {
  Fail "run install.bat from the unpacked package folder (app\bin is missing)"
}
if (-not (Get-Command tar.exe -ErrorAction SilentlyContinue)) {
  Fail 'tar.exe not found (Windows 10 1803 or newer is needed)'
}

$programPin = (Get-Content -LiteralPath (Join-Path $here 'server.pin') -Raw).Trim().ToLower()

# --- the client bundle -------------------------------------------------------
if (-not $Bundle) {
  $found = @(Get-ChildItem -Path $here -Filter '*.tar.gz' -File)
  if ($found.Count -eq 1) { $Bundle = $found[0].FullName }
  elseif ($found.Count -gt 1) { Fail 'several .tar.gz files here: give the bundle as an argument: install.bat <bundle>' }
}

# --- update: no bundle, and a client for the same server is installed -------
$installedPinFile = Join-Path $appDir 'server.pin'
if (-not $Bundle -and (Test-Path $installedPinFile) -and
    (Test-Path (Join-Path $confDir 'client.conf'))) {
  $installedPin = (Get-Content -LiteralPath $installedPinFile -Raw).Trim().ToLower()
  if ($installedPin -ne $programPin) {
    Fail 'the installed client is for another server: run install.bat with a client bundle for this one'
  }
  Write-Host 'Updating the installed client (settings and certificate are kept).'
  Install-Program
  Install-Shortcuts
  Write-Done
  exit 0
}
if (-not $Bundle) {
  Write-Host 'The client bundle (.tar.gz) comes from the server administrator.'
  $Bundle = (Read-Host 'Path to the client bundle').Trim('" ')
}
if (-not $Bundle -or -not (Test-Path -LiteralPath $Bundle -PathType Leaf)) {
  Fail "client bundle not found: $Bundle"
}

$tmp = Join-Path $env:TEMP ('conference-bundle-' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $tmp | Out-Null
try {
  & tar.exe -xzf $Bundle -C $tmp
  if ($LASTEXITCODE -ne 0) { Fail "cannot unpack $Bundle" }

  $info = @{}
  $bundleConf = Join-Path $tmp 'bundle.conf'
  if (-not (Test-Path $bundleConf)) { Fail "$Bundle is not a client bundle" }
  foreach ($line in Get-Content -LiteralPath $bundleConf) {
    if ($line -match '^([a-z_]+)=(.*)$') { $info[$Matches[1]] = $Matches[2].Trim() }
  }
  $certName = $info['name']
  if (-not $certName -or $certName -notmatch '^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$') {
    Fail 'the bundle has no valid certificate name'
  }
  $crt = Join-Path $tmp "$certName.crt"
  $key = Join-Path $tmp "$certName.key"
  if (-not (Test-Path $crt) -or -not (Test-Path $key)) { Fail 'the bundle lacks the certificate or its key' }
  $port = $info['port']
  if ($port -notmatch '^[0-9]{1,5}$') { $port = '8443' }

  # This program accepts only the server it was built for (its pin).
  $bundlePin = (Get-Content -LiteralPath (Join-Path $tmp 'server.pin') -Raw).Trim().ToLower()
  if ($bundlePin -ne $programPin) {
    Fail 'this bundle is for another server than this program package (server pins differ)'
  }

  # --- questions -------------------------------------------------------------
  $conf = Join-Path $confDir 'client.conf'
  $oldLines = @()
  $oldName = ''
  if (Test-Path $conf) {
    $oldLines = @(Get-Content -LiteralPath $conf -Encoding UTF8)
    foreach ($l in $oldLines) {
      if ($l -match '^\s*name\s*=\s*(.*?)\s*$') { $oldName = $Matches[1] }
    }
  }
  $addresses = @(($info['server_addresses'] -split ',') | Where-Object { $_ })
  $defAddr = if ($addresses.Count -gt 0) { $addresses[0] } else { '' }
  $addr = (Read-Host "Server address [$defAddr]").Trim()
  if (-not $addr) { $addr = $defAddr }
  if ($addr -notmatch '^[A-Za-z0-9.:-]+$') { Fail "invalid server address: $addr" }

  $defName = if ($oldName) { $oldName } else { $env:USERNAME }
  $name = (Read-Host "Your display name [$defName]").Trim()
  if (-not $name) { $name = $defName }
  if ($name -match '[#\r\n]' -or $name.Length -gt 64) { Fail 'the name must not contain # and must be at most 64 characters' }

  Install-Program

  # --- settings and certificate ---------------------------------------------
  New-Item -ItemType Directory -Path $confDir -Force | Out-Null
  $crtDst = Join-Path $confDir "$certName.crt"
  $keyDst = Join-Path $confDir "$certName.key"
  Copy-Item -LiteralPath $crt -Destination $crtDst -Force
  Copy-Item -LiteralPath $key -Destination $keyDst -Force
  # The private key: readable by this user only.
  $sid = [System.Security.Principal.WindowsIdentity]::GetCurrent().User.Value
  & icacls.exe $keyDst /inheritance:r /grant:r "*${sid}:(F)" | Out-Null
  if ($LASTEXITCODE -ne 0) { Fail "cannot restrict access to $keyDst" }

  # Keep the user's other settings (levels, devices, camera).
  $keep = @($oldLines | Where-Object {
      $_ -notmatch '^\s*(server_ip|port|name|cert|key)\s*=' -and
      $_ -notmatch '^# Conference client settings' })
  $lines = @(
    '# Conference client settings (written by install.bat; Save in the program keeps them)',
    "server_ip = $addr",
    "port      = $port",
    "name      = $name",
    "cert      = $certName.crt",
    "key       = $certName.key") + $keep
  # UTF-8 without BOM (the client reads plain UTF-8).
  [System.IO.File]::WriteAllLines($conf, [string[]]$lines, (New-Object System.Text.UTF8Encoding $false))
  Ok "settings: $conf"

  Install-Shortcuts
}
finally {
  Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Done
Write-Host "The bundle contains your private key: delete it now ($Bundle)."
