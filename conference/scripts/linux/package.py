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
"""Linux client package: a tar.gz with the sources and install.sh.

Linux binaries do not travel well between distributions (Debian 13 and
Ubuntu 22.04 have different Qt, GStreamer and libstdc++), so the package
carries the client's sources (git HEAD, never the working tree, so no keys
or local files) and builds them on the target machine with
scripts/install.sh, which also installs the packages it needs:

    Conference-<version>-linux-<pin8>[-<name>-with-key].tar.gz
      Conference-.../
        install.sh       install, or update an existing installation
        uninstall.sh
        server.pin       the server this package is for
        README.txt, LICENSE
        <name>.tar.gz    the client bundle (only with --with-key)
        src/             the sources (conference/ at git HEAD)

Usage:
  package.py --bundle clients.tar.gz [--with-key] [--out DIR]
  package.py --pin <64 hex>                        (update package, no key)
  package.py --from-local-client [--with-key]      from this machine's client

Without --with-key the package installs with a bundle handed over
separately (./install.sh BUNDLE) or updates an installation made for the
same server (./install.sh). --with-key: see scripts/win/package.py; the same
rules apply (git-ignored output, mode 600, ...-with-key.tar.gz).
"""

import argparse
import io
import os
import shutil
import subprocess
import sys
import tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))                    # scripts/
from package_common import (SRC, KEY_WARNING, add_client_args, log,  # noqa: E402
                            package_name, put_bundle, resolve_client)


def git(*args, **kw):
    return subprocess.run(["git", "-C", SRC, *args], check=True,
                          capture_output=True, **kw).stdout


def extract_tree(t, dest):
    """Extract tar `t` into `dest` with path-traversal checks.

    Python >= 3.12 has tarfile.data_filter; older Pythons (this machine has
    3.10) get the same protections here. We archive our own git tree, but the
    checks are kept so the behaviour is identical everywhere.
    """
    if hasattr(tarfile, "data_filter"):
        t.extractall(dest, filter="data")
        return
    root = os.path.realpath(dest)
    for m in t.getmembers():
        target = os.path.realpath(os.path.join(dest, m.name))
        if target != root and not target.startswith(root + os.sep):
            raise SystemExit("unsafe path in archive: " + m.name)
        if m.islnk() or m.issym():
            link = os.path.realpath(os.path.join(
                os.path.dirname(target), m.linkname))
            if not link.startswith(root + os.sep):
                raise SystemExit("unsafe link in archive: " + m.name)
    t.extractall(dest)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    add_client_args(ap, os.path.join(SRC, "dist"))
    ap.add_argument("--ref", default="HEAD", help="git revision to package")
    ap.add_argument("--worktree", action="store_true",
                    help="package the tracked files as they are now, with "
                         "uncommitted changes (for testing)")
    a = ap.parse_args()
    pin, local = resolve_client(a)

    commit = git("rev-parse", "--short", a.ref + "^{commit}", text=True).strip()
    dirty = git("status", "--porcelain", "--untracked-files=no", "--", ".", text=True)
    if a.ref == "HEAD" and dirty.strip() and not a.worktree:
        log("warning: uncommitted changes are NOT in the package "
            "(it is made from git HEAD)")

    name = package_name(a, local, "linux", pin)
    os.makedirs(a.out, exist_ok=True)
    stage = os.path.join(a.out, name)
    shutil.rmtree(stage, ignore_errors=True)
    os.makedirs(stage)

    # 1. Sources: conference/ at the revision, as git has it.
    src_dir = os.path.join(stage, "src")
    if a.worktree:
        # Tracked files only: never untracked or ignored ones (certs/, keys).
        for rel in git("ls-files", "-z", "--", ".").decode().split("\0"):
            full = os.path.join(SRC, rel)
            if rel and os.path.isfile(full):
                os.makedirs(os.path.dirname(os.path.join(src_dir, rel)), exist_ok=True)
                shutil.copy2(full, os.path.join(src_dir, rel))
        commit += "+worktree"
    else:
        prefix = git("rev-parse", "--show-prefix", text=True).strip()  # conference/
        tree = f"{a.ref}:{prefix}" if prefix else a.ref
        # `git archive <tree>` fails with "current working directory is
        # untracked" when run from inside the subdirectory it references, so
        # archive from the repository top level.
        toplevel = git("rev-parse", "--show-toplevel", text=True).strip()
        archive = subprocess.run(
            ["git", "-C", toplevel, "archive", "--format=tar", tree],
            check=True, capture_output=True).stdout
        with tarfile.open(fileobj=io.BytesIO(archive)) as t:
            extract_tree(t, src_dir)
    log(f"sources: {'working tree' if a.worktree else a.ref} ({commit})")

    # 2. Installer, pin, docs.
    for f, mode in (("install.sh", 0o755), ("uninstall.sh", 0o755),
                    ("README.txt", 0o644)):
        dst = os.path.join(stage, f)
        shutil.copy(os.path.join(HERE, f), dst)
        os.chmod(dst, mode)
    with open(os.path.join(stage, "server.pin"), "w") as f:
        f.write(pin + "\n")
    with open(os.path.join(stage, "VERSION"), "w") as f:
        f.write(f"{name}\ncommit {commit}\n")
    shutil.copy(os.path.join(SRC, "..", "LICENSE"), os.path.join(stage, "LICENSE"))

    # 3. The client bundle (with the private key), if asked for.
    if a.with_key:
        put_bundle(a, local, pin, stage)

    # 4. tar.gz (the folder inside carries the name).
    tpath = os.path.join(a.out, name + ".tar.gz")
    if os.path.exists(tpath):
        os.remove(tpath)
    old = os.umask(0o077 if a.with_key else 0o022)
    try:
        with tarfile.open(tpath, "w:gz", compresslevel=9) as t:
            t.add(stage, arcname=name)
    finally:
        os.umask(old)
    if a.with_key:
        os.chmod(tpath, 0o600)
    shutil.rmtree(stage)
    size = os.path.getsize(tpath) / (1 << 20)
    log(f"package: {tpath} ({size:.1f} MB)")
    if a.with_key:
        log(KEY_WARNING)
    return 0


if __name__ == "__main__":
    sys.exit(main())
