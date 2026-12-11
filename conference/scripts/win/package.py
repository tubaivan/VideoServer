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

The client bundle itself is not put into the zip (it holds a private key):
hand it over separately, or put it next to install.bat.
"""

import argparse
import io
import os
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.abspath(os.path.join(HERE, "..", ".."))       # .../conference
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


def log(msg):
    print(msg, flush=True)


def version():
    text = open(os.path.join(SRC, "common", "version.cpp")).read()
    m = re.search(r'return "([0-9A-Za-z.\-]+)";', text)
    return m.group(1) if m else "0"


def pin_from_bundle(path):
    with tarfile.open(path) as t:
        for m in t.getmembers():
            if m.name.lstrip("./") == "server.pin" and m.isfile():
                return t.extractfile(m).read().decode().strip()
    raise SystemExit(f"error: {path} has no server.pin (not a client bundle?)")


def imports(pe):
    out = subprocess.run([TRIPLE + "-objdump", "-p", pe], check=True,
                         capture_output=True, text=True).stdout
    return re.findall(r"DLL Name: (\S+)", out)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--bundle", help="client bundle (.tar.gz) to take the pin from")
    g.add_argument("--pin", help="server SPKI pin (64 hex digits)")
    ap.add_argument("--out", default=os.path.join(SRC, "dist"))
    ap.add_argument("--build-dir", default=os.path.join(SRC, "build-win-release"))
    ap.add_argument("--sysroot", default=os.environ.get(
        "WIN_SYSROOT", os.path.expanduser("~/win-sysroot")))
    ap.add_argument("--no-build", action="store_true",
                    help="package the existing build (its pin must match)")
    a = ap.parse_args()

    pin = (a.pin or pin_from_bundle(a.bundle)).strip().lower()
    if not re.fullmatch(r"[0-9a-f]{64}", pin):
        raise SystemExit("error: the pin must be 64 hex digits")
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
    name = f"Conference-{version()}-win64-{pin[:8]}"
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

    # 5. Zip (the folder inside the zip carries the name).
    zpath = os.path.join(a.out, name + ".zip")
    if os.path.exists(zpath):
        os.remove(zpath)
    with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for root, _, files in os.walk(stage):
            for f in sorted(files):
                full = os.path.join(root, f)
                z.write(full, os.path.relpath(full, a.out))
    size = os.path.getsize(zpath) / (1 << 20)
    log(f"package: {zpath} ({size:.0f} MB)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
