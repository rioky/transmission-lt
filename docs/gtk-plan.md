# GTK client plan (branch `gtk`)

## Research: what upstream Transmission does

- Single `transmission-gtk` binary; no separate remote client in the
  modern tree. `gtk/Application.cc` calls
  `tr_sessionInit(config_dir, true, ...)` — the engine is embedded
  in-process and the UI talks to it through an in-process RPC-shaped
  request (`gtk/Session.cc: send_rpc_request()` →
  `tr_rpc_request_exec()`, no HTTP).
- No remote mode: `send_rpc_request()` errors with
  "GTK+ client doesn't support connections to remote servers yet."
  Issue #6980 "Remote session support for GTK client (?)" has been
  open since 2024 (`feature disparity`, `pr welcome`); the old
  standalone `gtk-remote-gtk` is long gone.
- The client is currently being ported to libadwaita (#9205), i.e.
  the upstream focus is on the embedded client's look and feel, not
  on remote connections.

## Why transmission-lt differs

The engine lives inside the daemon process (libtorrent is internal
to `transmission-lt`), so there is nothing to embed. The GTK client
is therefore a pure RPC client — like the Qt client's remote mode
and transgui-fyne — and works against any Transmission-compatible
daemon (transmission-lt or upstream `transmission-daemon`), since
the wire protocol is the same (rpc-version 19).

## Plan

### G1 — skeleton
- CMake option `ENABLE_GTK` (default OFF), `gtk/` directory.
- Dependencies: GTK 4 + gtkmm-4 on Linux (Arch: `gtkmm4`).
  libadwaita is optional later; start with plain GTK 4.
- Minimal HTTP JSON-RPC client: POST to `/transmission/rpc`,
  `X-Transmission-Session-Id` handling (409 retry), JSON via
  nlohmann_json (already a dependency), `session-get` /
  `session-stats` sanity check.
- Main window showing the daemon version and a torrent list
  populated by a `torrent-get` poll; delta sync by torrent `id`
  (same approach as the Fyne client), reconnect with backoff.

### G2 — actions
- Start / stop / pause, queue up/down, remove (+ delete data),
  verify, reannounce.
- Add torrent (.torrent file) and magnet link, add-watched folder
  if cheap.
- Filters (all / active / downloading / seeding / completed /
  error) and sorting by the standard columns.

### G3 — details
- Details view: files (with wanted priorities), trackers
  (announce state, seeder/leecher counts, `N/A` when unknown),
  peers, session/statistics tab.
- Speed / ratio / ETA formatting shared with the daemon's field
  names from `docs/rpc-parity.md`.

### G4 — preferences and polish
- Settings: server URL, credentials, polling interval, download
  directory defaults; persisted locally (not in `settings.json`).
- i18n (en + ru) via gettext, mirroring `transgui-fyne` strings.
- Tray icon (optional, GTK4 AppIndicator is finicky — decide after
  G1/G2).

### G5 — packaging
- Arch package `transmission-lt-gtk` (binary + desktop file +
  metainfo), built on `ai-cuda` like the daemon.
- Windows via MSYS2 + gtkmm4, only after G4 works on Linux.

## Non-goals

- No embedded engine, no `libtransmission` dependency.
- No libadwaita port until the plain GTK 4 UI is stable.
- No multiple-server support initially (Qt upstream still lists
  #1538 as open; one server first).
