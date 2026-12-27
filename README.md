# transmission-lt

Transmission-compatible RPC server on libtorrent-rasterbar.

Goal: a cross-platform daemon with the same `settings.json` format and
RPC protocol (Transmission 4.x, rpc-version 19) as upstream
Transmission, but with libtorrent's multithreaded core (IO threads,
disk-job pool, DHT, µTP, webseeds) instead of a single libevent loop.

GUI (Qt/Gtk/web) comes last; the daemon + RPC are the product.

## Status

- **M0 — scaffold + settings.** CMake (C++20), `settings.json` load/save
  with upstream defaults, unknown keys preserved, `--print-settings`.
  Verified with MSVC and MinGW/clang (Windows); code is plain
  std + nlohmann/json, so GCC on Linux should build unchanged.
- **M1 — libtorrent session.** FetchContent: libtorrent 2.0.16 +
  Boost 1.88 + OpenSSL 3.5.10 (MinGW/Windows; system deps used when
  available). `Engine` wraps `libtorrent::session` with an alert
  thread; `settings_map` maps `settings.json` onto
  `libtorrent::settings_pack` (verified against 2.0 headers).
  `docs/rpc-parity.md` inventories all 24 RPC methods and the
  `torrent-get` / `session-get` fields. Tests pass with MinGW/clang
  and `ENABLE_LIBTORRENT=OFF` (MSVC).
- M2 — HTTP RPC server: `session-get`, `session-set`, `torrent-get`,
  `torrent-add`/`torrent-start`/`torrent-stop`/`torrent-pause`,
  `torrent-remove`, `torrent-verify`, `torrent-set`, `port-test`,
  `free-space`, `blocklist-*`.
- M3+ — remaining RPC parity, resume files, scripts, port forwarding.

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Windows with MinGW (clang in `C:\MinGW`):

```sh
cmake -S . -B build-mingw -G "MinGW Makefiles" \
  -DCMAKE_CXX_COMPILER=C:/MinGW/bin/clang++.exe \
  -DCMAKE_MAKE_PROGRAM=C:/MinGW/bin/mingw32-make.exe
cmake --build build-mingw --parallel
ctest --test-dir build-mingw --output-on-failure
```

## Settings

`settings.json` lives in the config dir (XDG `~/.config/transmission-daemon`
on Linux, `%APPDATA%\transmission\daemon` on Windows) and is
interchangeable with upstream Transmission's file: all ~70 keys are
read, missing keys keep upstream defaults, unknown keys survive a
load/save round-trip.
