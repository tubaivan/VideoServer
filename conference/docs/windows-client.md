# Windows client

The Windows client is cross-compiled on Linux (Debian 13) and shipped as an
NSIS `setup.exe`, built here with `makensis`. The installer only uses what
NSIS itself ships with. On Windows it needs nothing beyond Windows 10/11: no
PowerShell, no scripts. The server stays Linux-only.

## One-time setup (Linux build machine)

```sh
sudo apt install g++-mingw-w64-ucrt64 mingw-w64-tools wine wine64 nsis
cd conference
python3 -I scripts/win/fetch_sysroot.py        # MSYS2 UCRT64 libraries, ~2.7 GB in ~/win-sysroot
scripts/win/build_libstrophe.sh                # chat library (not packaged by MSYS2)
```

## Package for a server

The client has the server's pin compiled in, so a package belongs to one
server. Take the pin from any client bundle of that server:

```sh
python3 -I scripts/win/package.py --bundle clients.tar.gz
#   -> dist/Conference-<version>-win64-<pin8>-setup.exe  (~67 MB)
```

You can also give `--pin <64 hex>`, e.g. from
`cat /var/lib/conference/server.pin` on the server. That makes an update
package. The bundle itself is not built in, because it holds a private key.
All the ways to make packages, Linux included, are in
`docs/client-packages.md`.

### One file with everything (`--with-key`)

On a machine whose own client already works with the server:

```sh
python3 -I scripts/win/package.py --from-local-client --with-key
#   -> dist/Conference-<version>-win64-<pin8>-<cert>-with-key-setup.exe
```

`--from-local-client` makes the client bundle here:

- the server address, port and certificate come from
  `~/.config/conference/client.conf`;
- the server pin comes from the local Linux client build (`build-client`),
  or from `--pin`;
- it checks that the key is RSA and belongs to the certificate.

`--with-key` builds that bundle into `setup.exe`, so on Windows that one file
is all that is needed. `--bundle X.tar.gz --with-key` builds in an existing
bundle instead.

That `setup.exe` contains the private key, so:

- it is mode 600 and named `...-with-key-setup.exe`;
- the staging copy is deleted;
- the script refuses an output folder that git does not ignore (`dist/` is
  ignored).

Keep it like the key: no chat or e-mail, delete it after installing.

## Install (on the Windows PC, no administrator rights)

1. Without `-with-key`: put the client bundle (`.tar.gz`, from
   `scripts/install.sh add-client` or the server installation) next to
   `setup.exe`. Otherwise the installer asks for it on a page.
2. Run `setup.exe`. It asks the server address (the bundle's is suggested) and
   the display name. The language is English or Bulgarian, following Windows.
3. Start "Conference" from the Start menu or the desktop. Delete the bundle,
   or the `-with-key` setup.exe, afterwards.

| What | Where |
|---|---|
| program, `uninstall.exe`, `server.pin` | `%LOCALAPPDATA%\Programs\Conference` |
| settings + certificate | `%APPDATA%\conference\client.conf` (`audio_source` / `audio_sink` are WASAPI device ids; `camera = mf:<device path>`) |
| log | `%LOCALAPPDATA%\conference\client.log` (previous run: `client.log.1`) |
| uninstall | "Apps & features" → Conference, or `uninstall.exe` |

The installer:

- refuses a bundle of another server (the pins differ);
- restricts the key file to the user (`icacls`);
- adds Start menu and desktop shortcuts and an "Apps & features" entry
  (HKCU).

`client.conf` is written by the program itself (`conference-client-gui.exe
--apply-setup FILE`). NSIS writes FILE as UTF-16, and the program writes the
config as UTF-8, so names in Cyrillic work, and every other setting is kept.

**Update:** run a newer `setup.exe` without a bundle. It updates the
installed client of the same server and keeps the name, levels, devices,
camera and certificate. It refuses one for another server. Installations made
with the old `install.bat` need the bundle once more.

**Uninstall:** "Apps & features", or `uninstall.exe`. It asks whether to also
delete the settings and the key.

**Silent:**

- `setup.exe /S [/BUNDLE=x.tar.gz] [/SERVER=addr] [/NAME="Ivan S"]`
- `uninstall.exe /S [/PURGE]`

The exit code is 0 on success and 2 on an error (wrong bundle or server).

Windows asks on the first call whether to allow network access: allow it for
private networks (WebRTC media is UDP). The installer is unsigned, so
SmartScreen may warn when it came from the Internet ("More info" → "Run
anyway").

## Develop and test

```sh
cmake -S . -B build-win -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-ucrt64.cmake \
  -DCONF_CLIENT_PIN=<pin>
cmake --build build-win
scripts/win/run_tests.sh            # 9 tests under wine, incl. a DTLS-SRTP call
```

Under wine: no microphone/camera/screen capture tests (and device
enumeration may hang there; the GUI enumerates in the background). Run the
GUI with `CONF_LOG_TO_STDERR=1` to see the log in the terminal.

The installer can be tested under wine silently:

```sh
WINEPREFIX=~/.wine-conference wine dist/...-setup.exe /S /NAME=Test
WINEPREFIX=~/.wine-conference wine ~/.wine-conference/drive_c/users/$USER/AppData/Local/Programs/Conference/uninstall.exe /S /PURGE
```

Wine has no `tar.exe`, so the path with a separate bundle (and the
installer's pages) can only be tested on Windows.

Design notes (sysroot, static libstdc++, DTLS policy via import-table hooks,
RSA-4096 DTLS certificate on GStreamer 1.28, DTLS 1.3 suites, devices):
`docs/decisions.md`, "Windows client".
