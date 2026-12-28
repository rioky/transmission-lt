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
- **M2 — HTTP RPC server.** Raw-socket `HttpServer` (Winsock/POSIX, one
  request per connection), `RpcServer` with the session-id 409
  handshake, optional Basic auth, all 24 methods, and `TorrentStore`
  assigning sequential ids from 1 (default save path = explicit,
  else `incomplete_dir` when enabled, else `download_dir`).
  `session-set` writes through to `settings.json`. The `transmission-lt`
  daemon serves until SIGINT/SIGTERM, then saves settings.
  Verified: 4/4 ctest pass with MinGW/clang (loopback-only tests).
  Simplifications: `recently-active` returns all torrents,
  `torrent-set` covers 6 key groups, `blocklist-*` placeholders,
  `session-stats` counters zeroed, no host-whitelist / anti-brute-force
  enforcement, `port-test` is 8.8.8.8:53 reachability.
- **M3 — full torrent-set, queues, nested torrent-get.** `torrent-set`
  covers bandwidth priority, file priorities/wanted (array + legacy
  maps), rate limits, seed ratio/idle, group, honors-session-limits,
  sequential download and tracker list/add/remove/replace.
  Own download/seed queues drive `queue_position` and status 3/5,
  `queue-move-*` and `torrent-start-now`. Nested `files`,
  `file_stats`, `peers`, `trackers` and `tracker_stats` are real
  (from `file_progress()` / `get_file_priorities()` /
  `get_peer_info()` / `handle.trackers()` in libtorrent 2.0.16).
  `torrent-reannounce` and `torrent-rename-path` work; `session-stats`
  reports session counters, `files_added` and `seconds_active`.
  Simplifications: ratio/idle limits are stored but not yet enforced
  by a sweep, blocklist loading and resume persistence are still
  placeholders, and `tracker_stats` last/next scrape times reuse the
  announce state (no separate scrape timer in 2.0.16).
- **M3.1 - `torrent-add` shape + Linux.** `torrent-add` now returns the
   upstream object `{"torrent-added": {"hashString", "id", "name"}}`
   (and `torrent-duplicate` likewise) instead of a bare `bool`; verified
   against Transmission 4.1.4 on the live daemon. Builds and passes
   4/4 ctest with GCC 16 on Arch (system OpenSSL, no MinGW OpenSSL
   fetch), plus a live loopback smoke test (add / torrent-set /
   session-stats / remove).
- **M4 - limits sweep, resume, blocklist.** A 15 s sweep pauses
   seeding torrents past their effective seed ratio / idle time
   (modes 0 session / 1 global / 2 per-torrent) and demotes
   stalled queued torrents to the end of their queue. Resume
   persists via libtorrent `*.resume` files plus a `torrents.json`
   sidecar (own state, paused flag) in `<config>/resume`, restored
   on startup. Blocklist loads from a file / `http://` URL into
   `session::set_ip_filter()`; `blocklist-size`/`-update` are real.
   Status 1 (check wait) mapped from `queued_for_checking`.
   Still approximate: no separate scrape timer (M5 estimates it).
- **M5 - queue slots, tracker last-times.** `refresh_queue_activation()`
   resumes torrents inside the download/seed queue limits and pauses
   the rest after every queue mutation, so promotion is real; finished
   torrents move to the seed queue in the sweep. `tracker_stats`
   last_* / peer counts come from libtorrent alerts (announce_infohash
   has no such fields in 2.0.16).
- **M6 - blocklist HTTPS, cumulative stats.** `fetch_url()` does
   HTTP/1.0 GET over plain sockets or OpenSSL TLS (peer verification,
   SNI, 10 s timeout) for `blocklist-update`. `session-stats`
   `cumulative_stats` = current session totals + a `stats.json` base
   folded in at `save_resume_all()` (previous sessions' bytes,
   files_added, seconds_active, session_count).
- **M7 - wire shapes.** JSON-RPC 2.0 responses (result = arguments
   object, notifications -> HTTP 204), batch request arrays, and
   `torrent-get` `format:"table"`. `session-get` takes a `fields`
   filter and reports `config-dir` / `session-id` /
   `download-dir-free-space` / `units`; `active-torrent-count` is
   the non-paused count.
- **M8 - add/set completeness.** `torrent-add` honours
   `start-added-torrents`, `peer-limit`, `bandwidth-priority`,
   `sequential-download[-from-piece]`, `files-wanted/unwanted`,
   `priority_*`, and plain `.torrent` files; `default-trackers`
   are appended. `torrent-set` takes `queue-position` and
   `sequential-download-from-piece`. `script_torrent_*` run on
   add / finish / seeding (TR_TORRENT_* env); incomplete-dir
   torrents move to `download-dir` on completion. New
   `torrent-get` fields: `edit_date`, `start_date`, `source`,
   `torrent_file`, `sequential_download_from_piece`, `pieces`.
- **M9 - groups, alt schedule, close.** Real bandwidth groups
   (`group-get`/`group-set`, persisted in `groups.json`, limits
   applied to members); the alt-speed schedule toggles session
   rate limits in the sweep; `session-close` stops the daemon.
- **M10 - rpc-url prefix, SHA1 password.** `rpc-url` is treated as
   an upstream prefix (both `/transmission/` and `/transmission/rpc`
   accepted); `rpc-password` compares as a SHA1 hex digest when it
   is 40 hex chars, else verbatim.
- **M11 - legacy resume restore.** Startup also reads upstream
   Transmission `resume/*.resume` + `torrents/*.torrent` (including
   the sibling `transmission-daemon` config), so a shared config
   dir needs no import pass.
- **M12 - tracker_stats legacy keys.** `lastAnnounce*`/`lastScrape*`
   aliases alongside `announce_last_*`/`scrape_last_*` (upstream
   `rpcimpl.cc` uses only the legacy camelCase keys).
- **M13 - shared config dir.** The Arch user service uses
   `~/.config/transmission-daemon` for both daemons, with
   `Conflicts=transmission-daemon.service` so they never run at once.
- **M14 - files after restore, slimmer tracker_stats.** `info` is
   queried via `handle.torrent_file()` and `.torrent` files are
   reloaded on restore, so `files`/`file_stats` are populated
   immediately; `tracker_stats` emits snake_case + legacy only.
- **M15 - one resume format.** `save_resume_data_alert` is written
   as an upstream Transmission `.resume` (bencode: destination,
   files, `progress` `blocks` 16 KiB bitfield + `pieces`, `dnd` /
   `priority`, limits, ratio/idle, paused, totals), lower-case hex
   file names, and `.torrent` copies mirrored into `torrents/`.
   Verified on ai-cuda: lt -> upstream and upstream -> lt on the
   same copied config, 1816 torrents, 227 complete, 0 pct
   mismatches either way.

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
