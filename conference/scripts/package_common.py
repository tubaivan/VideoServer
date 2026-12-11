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
"""Shared parts of the client packagers (scripts/win, scripts/linux).

Both take the server pin and, optionally, a client bundle (certificate +
private key) from either an existing bundle (--bundle) or this machine's
working client (--from-local-client), and refuse to write a package with a
key anywhere git could pick it up.
"""

import io
import os
import re
import subprocess
import tarfile

SRC = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))  # conference/


def log(msg):
    print(msg, flush=True)


def version():
    text = open(os.path.join(SRC, "common", "version.cpp")).read()
    m = re.search(r'return "([0-9A-Za-z.\-]+)";', text)
    return m.group(1) if m else "0"


def _bundle_member(path, member):
    with tarfile.open(path) as t:
        for m in t.getmembers():
            if m.name.lstrip("./") == member and m.isfile():
                return t.extractfile(m).read().decode()
    return None


def pin_from_bundle(path):
    text = _bundle_member(path, "server.pin")
    if text is None:
        raise SystemExit(f"error: {path} has no server.pin (not a client bundle?)")
    return text.strip()


def bundle_name(path):
    """The certificate name in a bundle's bundle.conf."""
    for line in (_bundle_member(path, "bundle.conf") or "").splitlines():
        if line.startswith("name="):
            return line[5:].strip()
    return "bundle"


def read_client_conf(path):
    """server_ip, port, cert, key from a client.conf (paths resolved)."""
    vals = {}
    for line in open(path, encoding="utf-8"):
        line = line.split("#", 1)[0].strip()
        if "=" in line:
            k, v = (x.strip() for x in line.split("=", 1))
            vals[k] = v
    base = os.path.dirname(os.path.abspath(path))

    def resolve(p):
        p = os.path.expanduser(p)
        return p if os.path.isabs(p) else os.path.join(base, p)

    for k in ("server_ip", "cert", "key"):
        if not vals.get(k):
            raise SystemExit(f"error: {path} has no '{k}'")
    return (vals["server_ip"], vals.get("port", "8443"),
            resolve(vals["cert"]), resolve(vals["key"]))


def openssl(*args, data=None):
    return subprocess.run(["openssl", *args], input=data, check=True,
                          capture_output=True).stdout


def check_client_key(crt, key):
    """The key must be RSA and belong to the certificate."""
    text = openssl("pkey", "-in", key, "-noout", "-text").decode()
    if "modulus:" not in text:
        raise SystemExit(f"error: {key} is not an RSA key")
    pub_cert = openssl("x509", "-in", crt, "-pubkey", "-noout")
    pub_key = openssl("pkey", "-in", key, "-pubout")
    if pub_cert != pub_key:
        raise SystemExit(f"error: {key} does not belong to {crt}")


def make_bundle(dest, name, pin, addresses, port, crt, key):
    """A client bundle as scripts/install.sh makes it."""
    files = {
        "bundle.conf": f"name={name}\nserver_addresses={addresses}\n"
                       f"port={port}\n".encode(),
        "server.pin": (pin + "\n").encode(),
        f"{name}.crt": open(crt, "rb").read(),
        f"{name}.key": open(key, "rb").read(),
    }
    old = os.umask(0o077)
    try:
        with tarfile.open(dest, "w:gz") as t:
            for fname, data in files.items():
                info = tarfile.TarInfo("./" + fname)
                info.size = len(data)
                info.mode = 0o600 if fname.endswith(".key") else 0o644
                t.addfile(info, io.BytesIO(data))
    finally:
        os.umask(old)
    os.chmod(dest, 0o600)


def git_ignored(path):
    """True if directory `path` is outside any git work tree or ignored by it."""
    inside = subprocess.run(["git", "-C", path, "rev-parse", "--is-inside-work-tree"],
                            capture_output=True, text=True)
    if inside.returncode != 0 or inside.stdout.strip() != "true":
        return True
    probe = os.path.join(path, "probe-with-key.zip")
    return subprocess.run(["git", "-C", path, "check-ignore", "-q", probe]).returncode == 0


def add_client_args(ap, default_out):
    """The arguments both packagers take."""
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--bundle", help="client bundle (.tar.gz) to take the pin from")
    g.add_argument("--from-local-client", action="store_true",
                   help="make the bundle from this machine's client.conf")
    ap.add_argument("--pin", help="server SPKI pin (64 hex digits)")
    ap.add_argument("--client-conf", default=os.path.expanduser(
        "~/.config/conference/client.conf"))
    ap.add_argument("--local-build", default=os.path.join(SRC, "build-client"),
                    help="Linux client build whose pin --from-local-client uses")
    ap.add_argument("--with-key", action="store_true",
                    help="put the client bundle (with the private key) into the package")
    ap.add_argument("--out", default=default_out)


def resolve_client(a):
    """Checks the arguments; returns (pin, local) where local is
    (name, server_ip, port, crt, key) for --from-local-client, else None."""
    if not (a.bundle or a.from_local_client or a.pin):
        raise SystemExit("error: give --bundle, --from-local-client or --pin")
    if a.with_key and not (a.bundle or a.from_local_client):
        raise SystemExit("error: --with-key needs --bundle or --from-local-client")
    if a.with_key:
        os.makedirs(a.out, exist_ok=True)
        if not git_ignored(os.path.abspath(a.out)):
            raise SystemExit(f"error: {a.out} is not ignored by git; a package "
                             "with a private key must never be committed")
    local = None
    if a.from_local_client:
        server_ip, port, crt, key = read_client_conf(a.client_conf)
        check_client_key(crt, key)
        pin = a.pin
        if not pin:
            cache = os.path.join(a.local_build, "CMakeCache.txt")
            m = re.search(r"^CONF_CLIENT_PIN:STRING=([0-9a-fA-F]{64})$",
                          open(cache).read() if os.path.exists(cache) else "", re.M)
            if not m:
                raise SystemExit(f"error: no server pin in {cache}; give --pin")
            pin = m.group(1)
        name = os.path.splitext(os.path.basename(crt))[0]
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]{0,63}", name):
            raise SystemExit(f"error: unusable certificate file name: {crt}")
        local = (name, server_ip, port, crt, key)
        log(f"local client: server {server_ip}:{port}, certificate {name}")
    else:
        pin = a.pin or pin_from_bundle(a.bundle)
    pin = pin.strip().lower()
    if not re.fullmatch(r"[0-9a-f]{64}", pin):
        raise SystemExit("error: the pin must be 64 hex digits")
    if a.bundle and a.pin and pin_from_bundle(a.bundle).lower() != pin:
        raise SystemExit("error: --pin differs from the bundle's pin")
    return pin, local


def package_name(a, local, platform, pin):
    name = f"Conference-{version()}-{platform}-{pin[:8]}"
    if a.with_key:
        name += f"-{local[0] if local else bundle_name(a.bundle)}-with-key"
    return name


def put_bundle(a, local, pin, stage):
    """Writes the client bundle (with the private key) into `stage`."""
    if local:
        cname, server_ip, port, crt, key = local
        dst = os.path.join(stage, cname + ".tar.gz")
        make_bundle(dst, cname, pin, server_ip, port, crt, key)
    else:
        dst = os.path.join(stage, os.path.basename(a.bundle))
        with open(a.bundle, "rb") as src:
            data = src.read()
        old = os.umask(0o077)
        try:
            open(dst, "wb").write(data)
        finally:
            os.umask(old)
        os.chmod(dst, 0o600)
    log("bundle: included (certificate + private key)")
    return dst


KEY_WARNING = ("WARNING: this package contains a private key: keep it like the "
               "key, do not send it by chat or e-mail, delete it after installing.")
