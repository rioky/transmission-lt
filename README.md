# transmission-lt

**Experimental** Transmission-compatible daemon built on
[libtorrent-rasterbar](https://github.com/arvidn/libtorrent).

## What is it

Transmission's own core (`libtransmission`) runs on a single libevent
loop. `transmission-lt` keeps the daemon and RPC surface of Transmission
but swaps the engine for libtorrent-rasterbar: a multithreaded core with
separate IO threads and a disk-job pool, plus DHT, µTP, PEX and
webseeds. The idea is to see how far the same protocol and config files
get on a different engine — the daemon + RPC are the product, a GUI
(Qt/Gtk/web) comes last.

It is a drop-in replacement at the file level:

- `settings.json` — the same format and keys as upstream Transmission
  (~70 keys; missing keys keep upstream defaults, unknown keys survive
  a load/save round-trip).
- `resume/*.resume` and `torrents/*.torrent` — written in the upstream
  bencode format, so the two daemons share one config dir.
- RPC — Transmission 4.x, `rpc-version` 19, legacy and JSON-RPC 2.0
  dialects, all 24 upstream methods plus `blocklist-size`. Any
  client that talks to upstream works unchanged (tested with
  `transgui-fyne` and the original transmission-qt/gtk).

Switching daemons is just stopping one and starting the other: the
second one reads the same `resume/` and continues without re-checking.

## Done

- **Engine.** C++20, libtorrent 2.0.16 via FetchContent (Boost 1.88,
  OpenSSL 3.5.10 on Windows/MinGW; system deps when available).
  `Engine` wraps `libtorrent::session` with an alert thread;
  `settings_map` maps `settings.json` onto `settings_pack`.
- **RPC.** Raw-socket HTTP server, `X-Transmission-Session-Id` 409
  handshake, Basic auth (SHA1-digest passwords), `rpc-url` prefix
  handling, JSON-RPC 2.0 + legacy dialect, batch requests,
  `torrent-get` `format:"table"`, `session-get` `fields` filter.
  Field inventory: `docs/rpc-parity.md` (79 of 81 upstream
  `torrent-get` fields plus legacy extras; 79 `session-get` — all 62
  upstream plus 17 extras; all 52 upstream `session-set` keys plus
  `settings.json`-only keys).
- **Queues and limits.** Own download/seed queues drive
  `queue_position` and statuses 3/5 (`queue-move-*`,
  `torrent-start-now`); `ids="recently-active"` returns a `removed`
  hash list (capped at 32, drained on poll). A 15 s sweep enforces
  seed ratio / idle limits (session / global / per-torrent modes).
  Bandwidth groups, alt-speed schedule, `script_torrent_*`,
  `default-trackers`, incomplete-dir move on completion.
- **Resume and config.** One Transmission-format `resume/` (including
  the 16 KiB `blocks` bitfield), `.torrent` copies mirrored into
  `torrents/`, legacy upstream resumes restored on first start, and
  cumulative `session-stats` folded across restarts via `stats.json`.
  Blocklist loads from file or HTTP/HTTPS into `ip_filter`.
- **Verification.** 4/4 ctest on GCC (Arch Linux) and MinGW/clang
  (Windows), loopback-only tests, plus a live round-trip on a real
  config: lt → upstream and upstream → lt, 1816 torrents, 227
  complete, 0 percent mismatches either way.
- **Packaging.** Arch `PKGBUILD`, Debian, RPM and a Windows Inno
  Setup installer (`packaging/`, `setup/windows/`): shared
  `~/.config/transmission-daemon` config dir on Linux,
  `Conflicts=transmission-daemon.service` so both daemons never run at
  once. Releases are tagged (`v0.2.0` is current) and ship Arch, Debian,
  RPM and Windows installer packages built from the tag.
- **RPC details (M16).** `rpc-host-whitelist` (exact addresses, CIDR
  ranges, `*`) and `anti-brute-force` (pause after N failed logins)
  are enforced per remote address; `torrent-add` fetches `http://` /
  `https://` `.torrent` files, and `peer-port` changes apply live via
  `session::apply_settings()`.

## TODO / known approximations

- **GUI last.** Qt/Gtk/web front-ends on top of the RPC daemon
  (0.2.0 closes the server work; GUI work starts in 0.2+).
- **Packaging.** macOS only so far (Arch, Debian, RPM and Windows are
  done).
- **Approximate fields** where libtorrent has no direct equivalent:
  `metadata_percent_complete` is binary (0.0/1.0 for magnets),
  `error`/`error_string`, some `peers_from` sources and
  `webseeds_ex` rates. `eta_idle` is only computed when the sweep
  has seen activity for the torrent; `primary_mime_type` is an
  extension guess.
- **Tracker seeder/leecher counts** come only from the scrape
  (stock libtorrent behaviour, as in Deluge): a tracker without a
  scrape endpoint reports `-1` (`hasScraped` false) — clients show
  `N/A` / `Н/д` rather than a number. The announce peer list alone
  carries no seed/leecher split, and mixing connected-peer counts
  with per-tracker totals would mix different swarms, so no
  approximation is made.
- **Performance tuning** for very large libraries (thousands of
  torrents): `trackerStats` payload is still the heaviest field.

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

Settings-only build (no libtorrent): `-DENABLE_LIBTORRENT=OFF`.

## Settings

`settings.json` lives in the config dir (XDG
`~/.config/transmission-daemon` on Linux, `%APPDATA%\transmission\daemon`
on Windows) or in the directory given by `--config-dir`. Use the same
config dir as upstream Transmission to share torrents, resume data and
settings between the two daemons. Per-key implementation status is
tracked in `docs/settings-parity.md`.
