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

## Two modes and a simple interface

The client is aimed at less advanced users, so the interface stays
simple and the daemon management is invisible unless something is
wrong.

- **Local mode (default).** If no remote server is configured, the
  client starts the daemon itself and stops it on exit:
  - Find `transmission-lt` next to the client binary, then in `PATH`.
  - First probe the RPC port (default 9091, from `settings.json`):
    if a daemon already answers, just attach — never spawn a second
    one.
  - Otherwise launch `transmission-lt --config-dir <dir>` as a child
    process using the default config dir (shared with a standalone
    daemon, so torrents/settings are the same), wait for
    `session-get` to answer, then connect.
  - On clean quit, terminate the child. If the client is killed,
    the daemon may linger (note for later: process-group cleanup).
- **Remote mode.** When the user configures a server URL, the client
  never spawns a daemon and only talks to that server. An
  unreachable server shows a friendly "server not responding" state
  with Retry, not a raw error.
- **Simple UI by default.** Main window: torrent list (name, status,
  size, progress) with Add / Pause / Resume / Remove actions.
  Queue moves, priorities, ratios and tracker/peer details live
  behind a Details view; power settings behind an Advanced section.
  First-run defaults need no configuration at all.

## Plan

### G1 — skeleton
- CMake option `ENABLE_GTK` (default OFF), `gtk/` directory.
- Dependencies: GTK 4 + gtkmm-4 on Linux (Arch: `gtkmm4`).
  libadwaita is optional later; start with plain GTK 4.
- Minimal HTTP JSON-RPC client: POST to `/transmission/rpc`,
  `X-Transmission-Session-Id` handling (409 retry), JSON via
  nlohmann_json (already a dependency), `session-get` /
  `session-stats` sanity check.
- Local daemon manager: probe → attach or spawn
  `transmission-lt --config-dir <default>` as a child process,
  wait for `session-get`, terminate the child on clean quit.
- Main window showing the daemon version and a torrent list
  populated by a `torrent-get` poll; delta sync by torrent `id`
  (same approach as the Fyne client), reconnect with backoff.
  Keep the list to name/status/size/progress; no power columns
  until G3.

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
- Settings: server URL (empty = local daemon), credentials,
  polling interval, download directory defaults; persisted locally
  (not in `settings.json`). A single "Use a remote server" toggle
  switches local/remote mode; everything else stays hidden in an
  Advanced section.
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
