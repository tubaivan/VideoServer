#!/usr/bin/env python3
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
"""Windows client package: a zip with the program and install.bat.

Builds the client for one server (its pin is compiled in), collects the
program, every DLL it needs (followed through the import tables), the
GStreamer and Qt plugins it uses, and the installer scripts, and zips them:

    Conference-<version>-win64-<pin8>.zip
      install.bat / install.ps1 / uninstall.bat   (per user, no admin rights)
      server.pin                                   (checked against bundles)
      README.txt, LICENSE
      app/bin/conference-client-gui.exe + DLLs + Qt plugins
      app/lib/gstreamer-1.0/*.dll
      app/libexec/gstreamer-1.0/gst-plugin-scanner.exe

Usage:
  package.py --bundle clients.tar.gz [--out DIR]   pin from a client bundle
  package.py --pin <64 hex> [--out DIR]
  package.py --from-local-client [--with-key]      everything from this
                                                   machine's working client

--from-local-client takes the server address, port and client certificate
from this machine's client.conf (~/.config/conference/client.conf, or
--client-conf) and the server pin from the local Linux client build
(build-client, or --pin), and makes the client bundle from them.

--with-key puts the client bundle (certificate + PRIVATE KEY) into the zip,
so install.bat needs nothing else: then the zip is as secret as the key.
The output directory must be ignored by git, the zip is mode 600 and named
...-with-key.zip, and the unpacked staging copy is deleted. Without
--with-key the bundle is not in the zip: hand it over separately, or put it
next to install.bat.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))                    # scripts/
from package_common import (SRC, KEY_WARNING, add_client_args, log,  # noqa: E402
                            package_name, put_bundle, resolve_client)

TRIPLE = "x86_64-w64-mingw32ucrt"

# GStreamer plugins the client uses (elements in common/media and client/).
GST_PLUGINS = [
    "coreelements", "app", "audioconvert", "audioresample", "audiotestsrc",
    "volume", "autodetect", "videoconvertscale", "videorate", "videotestsrc",
    "playback", "typefindfunctions",            # decodebin
    "opus", "rtp", "rtpmanager", "srtp", "dtls", "nice", "webrtc",
    "webrtcdsp", "vpx", "udp",
    "videoparsersbad", "libav", "jpeg",         # RTP / USB camera inputs
    "mediafoundation", "d3d11", "wasapi2",      # Windows devices
]
QT_PLUGINS = ["platforms/qwindows.dll", "styles/qwindowsvistastyle.dll"]


def imports(pe):
    out = subprocess.run([TRIPLE + "-objdump", "-p", pe], check=True,
                         capture_output=True, text=True).stdout
    return re.findall(r"DLL Name: (\S+)", out)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    add_client_args(ap, os.path.join(SRC, "dist"))
    ap.add_argument("--build-dir", default=os.path.join(SRC, "build-win-release"))
    ap.add_argument("--sysroot", default=os.environ.get(
        "WIN_SYSROOT", os.path.expanduser("~/win-sysroot")))
    ap.add_argument("--no-build", action="store_true",
                    help="package the existing build (its pin must match)")
    a = ap.parse_args()
    pin, local = resolve_client(a)
    prefix = os.path.join(a.sysroot, "ucrt64")
    if not os.path.isdir(os.path.join(prefix, "bin")):
        raise SystemExit(f"error: no sysroot at {a.sysroot} (fetch_sysroot.py)")

    # 1. Build (Release) with this server's pin.
    if not a.no_build:
        log(f"build: {a.build_dir} (pin {pin[:16]}...)")
        subprocess.run(["cmake", "-S", SRC, "-B", a.build_dir, "-G", "Ninja",
                        "-DCMAKE_TOOLCHAIN_FILE=" +
                        os.path.join(SRC, "cmake", "mingw-ucrt64.cmake"),
                        "-DCMAKE_BUILD_TYPE=Release", "-DCONF_CLIENT_PIN=" + pin,
                        "-DWIN_SYSROOT=" + a.sysroot],
                       check=True, stdout=subprocess.DEVNULL)
        subprocess.run(["cmake", "--build", a.build_dir, "--target",
                        "conference-client-gui"], check=True,
                       stdout=subprocess.DEVNULL)
    cache = open(os.path.join(a.build_dir, "CMakeCache.txt")).read()
    if f"CONF_CLIENT_PIN:STRING={pin}" not in cache:
        raise SystemExit("error: the build was made for another pin")

    # 2. Stage.
    name = package_name(a, local, "win64", pin)
    stage = os.path.join(a.out, name)
    shutil.rmtree(stage, ignore_errors=True)
    app_bin = os.path.join(stage, "app", "bin")
    app_plugins = os.path.join(stage, "app", "lib", "gstreamer-1.0")
    app_libexec = os.path.join(stage, "app", "libexec", "gstreamer-1.0")
    for d in (app_bin, app_plugins, app_libexec):
        os.makedirs(d)

    exe = os.path.join(app_bin, "conference-client-gui.exe")
    shutil.copy2(os.path.join(a.build_dir, "client", "conference-client-gui.exe"), exe)
    roots = [exe]
    for p in GST_PLUGINS:
        src = os.path.join(prefix, "lib", "gstreamer-1.0", f"libgst{p}.dll")
        if not os.path.exists(src):
            raise SystemExit(f"error: GStreamer plugin {p} not in the sysroot")
        dst = os.path.join(app_plugins, os.path.basename(src))
        shutil.copy2(src, dst)
        roots.append(dst)
    scanner = os.path.join(app_libexec, "gst-plugin-scanner.exe")
    shutil.copy2(os.path.join(prefix, "libexec", "gstreamer-1.0",
                              "gst-plugin-scanner.exe"), scanner)
    roots.append(scanner)
    for q in QT_PLUGINS:
        dst = os.path.join(app_bin, q)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy2(os.path.join(prefix, "share", "qt5", "plugins", q), dst)
        roots.append(dst)

    # 3. DLLs: everything reachable through the import tables that the
    #    sysroot provides (the rest are Windows' own).
    available = {f.lower(): os.path.join(prefix, "bin", f)
                 for f in os.listdir(os.path.join(prefix, "bin"))
                 if f.lower().endswith(".dll")}
    copied, todo = set(), list(roots)
    while todo:
        for dll in imports(todo.pop()):
            key = dll.lower()
            if key in copied or key not in available:
                continue
            copied.add(key)
            dst = os.path.join(app_bin, os.path.basename(available[key]))
            shutil.copy2(available[key], dst)
            todo.append(dst)
    log(f"stage: {len(copied)} DLLs, {len(GST_PLUGINS)} GStreamer plugins")

    # 4. Installer, pin, docs. Windows scripts get CRLF line ends.
    for f in ("install.bat", "install.ps1", "uninstall.bat", "README.txt"):
        text = open(os.path.join(HERE, f), encoding="utf-8").read()
        text = text.replace("\r\n", "\n").replace("\n", "\r\n")
        # PowerShell 5 reads a BOM-less script as ANSI: add the BOM.
        enc = "utf-8-sig" if f.endswith(".ps1") else "utf-8"
        open(os.path.join(stage, f), "w", encoding=enc, newline="").write(text)
    with open(os.path.join(stage, "server.pin"), "w", newline="") as f:
        f.write(pin + "\r\n")
    shutil.copy2(os.path.join(SRC, "..", "LICENSE"), os.path.join(stage, "LICENSE"))

    # 4b. The client bundle (with the private key), if asked for.
    if a.with_key:
        put_bundle(a, local, pin, stage)
    # 5. Zip (the folder inside the zip carries the name).
    zpath = os.path.join(a.out, name + ".zip")
    if os.path.exists(zpath):
        os.remove(zpath)
    old = os.umask(0o077 if a.with_key else 0o022)
    try:
        with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
            for root, _, files in os.walk(stage):
                for f in sorted(files):
                    full = os.path.join(root, f)
                    z.write(full, os.path.relpath(full, a.out))
    finally:
        os.umask(old)
    if a.with_key:
        os.chmod(zpath, 0o600)
        shutil.rmtree(stage)  # the unpacked copy holds the key too
    size = os.path.getsize(zpath) / (1 << 20)
    log(f"package: {zpath} ({size:.0f} MB)")
    if a.with_key:
        log(KEY_WARNING)
    return 0


if __name__ == "__main__":
    sys.exit(main())
