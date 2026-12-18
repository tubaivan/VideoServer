# Building and client packages

How to build the code, and how to make install packages for client
machines (Linux and Windows): what goes in, where the keys come from, and how
users update. Server installation: `docs/server-setup.md`. Windows build
details: `docs/windows-client.md`.

## 1. The pieces

| Piece | What it is | Secret? |
|---|---|---|
| **server pin** | SHA-256 of the server's public key (64 hex). Compiled into every client: a client only talks to that server. | no |
| **client bundle** `<name>.tar.gz` | `bundle.conf` (name, server addresses, port), `server.pin`, `<name>.crt`, **`<name>.key`** | **yes** (private key) |
| **package** | the program (Windows) or its sources (Linux) + installer + `server.pin` | no |
| **package `...-with-key`** | package + the bundle inside: one file, nothing else needed | **yes** |

A package belongs to one server (its pin). The installers refuse a bundle of
another server, and an update for another server.

Secrets never go into git: `certs/`, `*.key`, `*.tar.gz`, `dist/`,
`conference-bundles/` are ignored, and the packagers refuse to write a
`--with-key` package into a folder that git does not ignore. Use
`git add conference`, never `git add .`. Don't send bundles or `-with-key`
packages by chat or e-mail: use `scp`, a USB stick, or something like it.

## 2. Building

### Linux (development, this machine)

```sh
cd conference
cmake -S . -B build-dev -G Ninja                  # no pin: tests, local servers
cmake --build build-dev
ctest --test-dir build-dev -E sfu                 # 29 tests

# a client for the real server (pin of 10.10.0.5):
cmake -S . -B build-client -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCONF_CLIENT_PIN=$(ssh tuba@10.10.0.5 cat /mnt/Main/VideoServer/conference/certs/server.pin)
cmake --build build-client --target conference-client-gui
```

The packages needed are in `docs/server-setup.md`, section 2.
`scripts/install.sh` installs them itself. `CONF_CLIENT_PIN` is remembered in
the build folder. `--from-local-client` (section 4) reads the pin from
`build-client`.

The server pin: with `scripts/install.sh server`, run
`sudo cat /var/lib/conference/server.pin`. With the manual setup, it is
`certs/server.pin` in the server's checkout. Any client bundle of that server
also has it.

### Windows (cross-compiled here)

One-time setup: install mingw, wine and the sysroot, and build libstrophe, as
described in `docs/windows-client.md`. After that, `scripts/win/package.py`
does the release build itself, in `build-win-release`, with the right pin. A
separate build only matters for development:

```sh
cmake -S . -B build-win -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-ucrt64.cmake \
  -DCONF_CLIENT_PIN=<pin>
cmake --build build-win
scripts/win/run_tests.sh                          # 9 tests under wine
```

## 3. A client bundle for a new person or machine

You can skip this section if the new machine shares an existing certificate
(e.g. `tuba` on all your own machines). In that case, use
`--from-local-client` in section 4.

**Server installed with `scripts/install.sh`:**

```sh
# on the server (10.10.0.5):
scripts/install.sh add-client maria           # asks the networks maria may use
#   -> ~/conference-bundles/maria.tar.gz
# on the build machine:
scp tuba@10.10.0.5:conference-bundles/maria.tar.gz dist/
```

**Manual setup (`certs/` in the repository):**

1. Create the certificate with `scripts/gen_client_cert.sh maria certs/clients`.
2. Allow it with `conference-admin ... client add <networks> <pin>`
   (`docs/server-setup.md`, sections 4 and 5).
3. Make the bundle by hand:

   ```sh
   d=$(mktemp -d); cp certs/clients/maria.{crt,key} $d/; cp certs/server.pin $d/
   printf 'name=maria\nserver_addresses=10.10.0.5\nport=8443\n' > $d/bundle.conf
   (umask 077; tar -C $d -czf dist/maria.tar.gz .); rm -rf $d
   ```

The bundle's address must be the one the client reaches the server on (VPN
10.10.0.5). The client machine's address must be inside the networks allowed
for that certificate, otherwise the server refuses it.

## 4. Making packages

Run on the build machine, from `conference/`. Output goes to `dist/`, which
git ignores.

| What | Linux | Windows |
|---|---|---|
| everything in one file, from this machine's working client (`~/.config/conference/client.conf`, pin from `build-client`) | `python3 -I scripts/linux/package.py --from-local-client --with-key` | `python3 -I scripts/win/package.py --from-local-client --with-key` |
| everything in one file, for a bundle from section 3 | `... linux/package.py --bundle dist/maria.tar.gz --with-key` | `... win/package.py --bundle dist/maria.tar.gz --with-key` |
| program only; bundle handed over separately | `... linux/package.py --bundle dist/maria.tar.gz` | `... win/package.py --bundle dist/maria.tar.gz` |
| update package (no key) | `... linux/package.py --pin <pin>` | `... win/package.py --pin <pin>` |

Output names:

- `Conference-<version>-linux-<pin8>[-<cert>-with-key].tar.gz`, about 0.2 MB.
- `Conference-<version>-win64-<pin8>[-<cert>-with-key]-setup.exe`, about 67 MB.

`-with-key` files are mode 600, and the unpacked staging copy is deleted.

`--from-local-client` checks that the key is RSA and belongs to the
certificate. `--pin` overrides the pin taken from `build-client`.

**Linux packages carry sources, not binaries.** Binaries built on Debian 13
don't run on Ubuntu 22.04, because Qt, GStreamer and libstdc++ differ. So
the package contains `conference/` from **git HEAD** and `install.sh` builds it
on the target machine. It installs the packages with apt and takes a few
minutes. Uncommitted changes are therefore **not** in the package (the script
warns about them): commit first. `--worktree` packages the tracked files as
they are now, for testing. `--ref v1.0` packages a tag. The target needs
Debian or Ubuntu, sudo and internet access.

**Windows packages are an NSIS `setup.exe`** with the built program, all
DLLs and plugins, built here with the pin (needs `makensis`, from Debian's
`nsis` package).

Check what went into a package:

```sh
tar -tzvf dist/Conference-*-linux-*.tar.gz | grep -v /src/
```

The only key must be inside `<cert>.tar.gz`, and only in `-with-key`
packages. A Windows `-with-key-setup.exe` has the bundle built in; one
without the key in its name has none (`package.py` adds the bundle only with
`--with-key`).

## 5. Installing (on the client machine)

**Linux**, as the normal user. The script asks for sudo:

```sh
tar xzf Conference-1.0.0-linux-0cef9961-maria-with-key.tar.gz
cd Conference-1.0.0-linux-0cef9961-maria-with-key
./install.sh             # asks the server address and the display name
```

- Without `-with-key`, use `./install.sh maria.tar.gz`, or put the bundle next
  to `install.sh`.
- Other options are passed on to `scripts/install.sh client`, e.g.
  `--name Maria --yes`.
- Result: `/usr/local/bin/conference-client-gui`, a menu entry, and
  `~/.config/conference/`.
- `./uninstall.sh` removes the program and keeps the settings. `--purge` also
  deletes the settings, certificate and key.

**Windows:** run `setup.exe`. It installs for the current user, with no admin
rights. Put the bundle next to it unless it is `-with-key`. Uninstall via
"Apps & features". See `docs/windows-client.md`.

In both cases the user deletes the bundle, or the `-with-key` package,
afterwards.

## 6. Updating clients

1. Commit your changes and make an update package: `--pin <pin>`, or
   `--from-local-client` without `--with-key`.
2. The user runs the new installer (Linux: unpacks it first):
   - Linux: `./install.sh` with no arguments. If no bundle is next to it, it
     updates the installed client. It refuses one made for another server.
   - Windows: the new `setup.exe`, without a bundle. It updates the installed
     client of the same server. Installations made with the old
     `install.bat` need the bundle once more.
3. Levels, devices, camera, name and certificate are kept. The user restarts
   the client.

Update the server and the clients together when the protocol changes (see
the version in `common/version.cpp`). Old and new versions are not always
compatible.

On machines with a git checkout (the server, this machine), use
`git pull && scripts/install.sh update` instead.
