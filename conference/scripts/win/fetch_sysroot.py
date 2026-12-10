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
"""Windows sysroot for cross-compiling the client on Linux.

Downloads the MSYS2 UCRT64 packages the client needs (Qt5, GStreamer and its
plugins, OpenSSL, Boost, ...) with all their dependencies from the MSYS2
mirror, checks each file against the SHA-256 in the repository index, and
unpacks them into SYSROOT (default ~/win-sysroot). The libraries are then in
SYSROOT/ucrt64/{bin,lib,include}.

Usage: fetch_sysroot.py [--sysroot DIR] [--mirror URL] [--list]

Re-running is cheap: downloaded packages are cached in SYSROOT/_cache and a
package already unpacked at the same version is skipped.
"""

import argparse
import hashlib
import io
import os
import re
import subprocess
import sys
import tarfile
import urllib.request

REPO = "ucrt64"
PREFIX = "mingw-w64-ucrt-x86_64-"

# What the client needs; everything they depend on is added.
ROOTS = [
    "qt5-base",
    "gstreamer",
    "gst-plugins-base",
    "gst-plugins-good",      # vp8, rtp, videomixer, ...
    "gst-plugins-bad",       # webrtc, dtls, srtp, webrtcdsp, mediafoundation, d3d11
    "gst-libav",             # H.264 RTP cameras
    "libnice",               # ICE (+ its GStreamer plugin)
    "openssl",
    "boost",
    "nlohmann-json",
    "sqlite",
    "expat",                 # libstrophe (built from source)
]


def log(msg):
    print(msg, flush=True)


def fetch(url, dest):
    tmp = dest + ".part"
    req = urllib.request.Request(url, headers={"User-Agent": "fetch-sysroot"})
    with urllib.request.urlopen(req, timeout=120) as r, open(tmp, "wb") as f:
        while True:
            chunk = r.read(1 << 20)
            if not chunk:
                break
            f.write(chunk)
    os.replace(tmp, dest)


def zstd_decompress(path):
    return subprocess.run(["zstd", "-dc", path], check=True,
                          stdout=subprocess.PIPE).stdout


def parse_db(raw):
    """Package name -> {filename, version, sha256, depends, provides}."""
    pkgs = {}
    with tarfile.open(fileobj=io.BytesIO(raw)) as t:
        for m in t.getmembers():
            if not m.name.endswith("/desc"):
                continue
            text = t.extractfile(m).read().decode("utf-8")
            fields, key = {}, None
            for line in text.splitlines():
                if line.startswith("%") and line.endswith("%"):
                    key = line.strip("%")
                    fields[key] = []
                elif line and key:
                    fields[key].append(line)
            name = fields["NAME"][0]
            pkgs[name] = {
                "filename": fields["FILENAME"][0],
                "version": fields["VERSION"][0],
                "sha256": fields["SHA256SUM"][0],
                "depends": fields.get("DEPENDS", []),
                "provides": fields.get("PROVIDES", []),
            }
    return pkgs


def dep_name(d):
    return re.split(r"[<>=]", d, maxsplit=1)[0]


def resolve(pkgs, roots):
    provides = {}
    for name, p in pkgs.items():
        for pr in p["provides"]:
            provides.setdefault(dep_name(pr), name)
    want, missing, todo = [], [], [PREFIX + r for r in roots]
    seen = set()
    while todo:
        n = todo.pop()
        if n in seen:
            continue
        seen.add(n)
        real = n if n in pkgs else provides.get(n)
        if real is None:
            missing.append(n)
            continue
        if real != n:
            if real in seen:
                continue
            seen.add(real)
        want.append(real)
        todo.extend(dep_name(d) for d in pkgs[real]["depends"])
    return sorted(set(want)), missing


def safe_members(t, dest):
    """Tar members that stay inside dest; skips the package's metadata."""
    root = os.path.realpath(dest)
    for m in t.getmembers():
        if m.name.startswith(".") or "/." in "/" + m.name.split("/")[0]:
            continue  # .PKGINFO, .MTREE, .BUILDINFO, .INSTALL
        target = os.path.realpath(os.path.join(dest, m.name))
        if target != root and not target.startswith(root + os.sep):
            raise RuntimeError("unsafe path in package: " + m.name)
        if m.islnk() or m.issym():
            link = os.path.realpath(os.path.join(os.path.dirname(target),
                                                 m.linkname))
            if not link.startswith(root + os.sep):
                raise RuntimeError("unsafe link in package: " + m.name)
        yield m


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--sysroot", default=os.path.expanduser("~/win-sysroot"))
    ap.add_argument("--mirror", default="https://repo.msys2.org/mingw/" + REPO)
    ap.add_argument("--list", action="store_true",
                    help="only print the packages that would be installed")
    a = ap.parse_args()

    cache = os.path.join(a.sysroot, "_cache")
    os.makedirs(cache, exist_ok=True)
    db_path = os.path.join(cache, REPO + ".db")
    log("index: " + a.mirror + "/" + REPO + ".db")
    fetch(a.mirror + "/" + REPO + ".db", db_path)
    pkgs = parse_db(zstd_decompress(db_path))

    want, missing = resolve(pkgs, ROOTS)
    if missing:
        log("warning: not in the repository (skipped): " + ", ".join(missing))
    total = 0
    if a.list:
        for n in want:
            log(f"{n} {pkgs[n]['version']}")
        log(f"{len(want)} packages")
        return 0

    state_dir = os.path.join(a.sysroot, "_installed")
    os.makedirs(state_dir, exist_ok=True)
    for i, n in enumerate(want, 1):
        p = pkgs[n]
        stamp = os.path.join(state_dir, n)
        if os.path.exists(stamp) and open(stamp).read().strip() == p["version"]:
            continue
        f = os.path.join(cache, p["filename"])
        if not os.path.exists(f):
            log(f"[{i}/{len(want)}] download {p['filename']}")
            fetch(a.mirror + "/" + p["filename"], f)
        h = hashlib.sha256(open(f, "rb").read()).hexdigest()
        if h != p["sha256"]:
            os.remove(f)
            raise SystemExit(f"error: checksum mismatch for {p['filename']}")
        raw = zstd_decompress(f) if f.endswith(".zst") else open(f, "rb").read()
        with tarfile.open(fileobj=io.BytesIO(raw)) as t:
            t.extractall(a.sysroot, members=list(safe_members(t, a.sysroot)))
        with open(stamp, "w") as s:
            s.write(p["version"] + "\n")
        total += 1
    log(f"done: {len(want)} packages in {a.sysroot} ({total} newly unpacked)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
