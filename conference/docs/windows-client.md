# Windows client

The Windows client is cross-compiled on Linux (Debian 13) and shipped as a zip
with an installer. The server stays Linux-only.

## One-time setup (Linux build machine)

```sh
sudo apt install g++-mingw-w64-ucrt64 mingw-w64-tools wine wine64 zip
cd conference
python3 -I scripts/win/fetch_sysroot.py        # MSYS2 UCRT64 libraries, ~2.7 GB in ~/win-sysroot
scripts/win/build_libstrophe.sh                # chat library (not packaged by MSYS2)
```

## Package for a server

The client has the server's pin compiled in, so a package belongs to one
server. Take the pin from any client bundle of that server:

```sh
python3 -I scripts/win/package.py --bundle clients.tar.gz
#   -> dist/Conference-<version>-win64-<pin8>.zip  (~95 MB)
```

(or `--pin <64 hex>`, e.g. `cat /var/lib/conference/server.pin` on the server:
an update package). The bundle itself is not put into the zip: it holds a
private key. All the ways to make packages, Linux included:
`docs/client-packages.md`.

### One file with everything (`--with-key`)

On a machine whose own client already works with the server:

```sh
python3 -I scripts/win/package.py --from-local-client --with-key
#   -> dist/Conference-<version>-win64-<pin8>-<cert>-with-key.zip
```

`--from-local-client` makes the client bundle here: server address, port and
certificate from `~/.config/conference/client.conf`, the server pin from the
local Linux client build (`build-client`; or `--pin`). It checks that the key
is RSA and belongs to the certificate. `--with-key` puts that bundle into the
zip, so on Windows only `install.bat` has to be run. (`--bundle X.tar.gz
--with-key` includes an existing bundle instead.)

That zip contains the private key: it is mode 600, named `...-with-key.zip`,
the unpacked staging copy is deleted, and the script refuses an output folder
that git does not ignore (`dist/` is ignored). Keep it like the key: no chat
or e-mail, delete it after installing.

## Install (on the Windows PC, no administrator rights)

1. Unzip the package anywhere.
2. Put the client bundle (`.tar.gz`, from `scripts/install.sh add-client` or
   the server installation) next to `install.bat`.
3. Run `install.bat`: it asks the server address and the display name.
4. Start "Conference" (Start menu / desktop). Delete the bundle afterwards.

| What | Where |
|---|---|
| program | `%LOCALAPPDATA%\Programs\Conference` |
| settings + certificate | `%APPDATA%\conference\client.conf` (`audio_source` / `audio_sink` are WASAPI device ids; `camera = mf:<device path>`) |
| log | `%LOCALAPPDATA%\conference\client.log` (previous run: `client.log.1`) |

`install.bat` refuses a bundle of another server (pins differ), keeps the
user's levels/devices/camera when re-run, and without a bundle updates an
installed client of the same server (it keeps `server.pin` in the program
folder; installs before that need the bundle once more), restricts the key file to
the user, and removes the "downloaded from the Internet" mark from the
program files. `uninstall.bat` removes the program and shortcuts and asks
about the settings.

Windows asks on the first call whether to allow network access: allow it for
private networks (WebRTC media is UDP). The client is unsigned, so
SmartScreen may warn when the zip came from the Internet.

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

Design notes (sysroot, static libstdc++, DTLS policy via import-table hooks,
RSA-4096 DTLS certificate on GStreamer 1.28, DTLS 1.3 suites, devices):
`docs/decisions.md`, "Windows client".
