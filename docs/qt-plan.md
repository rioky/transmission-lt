# Qt client plan (branch `qt`)

## Research: what upstream Transmission does

- `qt/Session.cc: Session::start()` has two modes:
  - `remote_session_enabled` → `RpcClient` over HTTP to the given
    host/port/URL path (HTTPS, auth, custom RPC path supported).
  - otherwise → embedded `tr_sessionInit()` + `rpc_.start(session_)`
    in-process. Both modes go through the same RPC-shaped API
    (`exec()`, `torrentSet()`, ...), so the UI code is uniform.
- Remote mode is actively maintained: #7561 (remote RPC URL path,
  merged Nov 2025), #5886 / #977 (custom path), #1294 (HTTPS),
  #1538 (server list — still open), #1490 (local/remote settings
  mixing — fixed).
- The embedded mode exists because Qt historically shipped as a
  standalone client; the RPC layer was kept so one UI could serve
  both.

## Why transmission-lt differs

The engine lives inside the daemon process (libtorrent is internal
to `transmission-lt`), so embedding is not an option. The Qt client
is therefore the remote mode only — the same design as the Fyne
client — and works against any Transmission-compatible daemon
(transmission-lt or upstream `transmission-daemon`), since the wire
protocol is the same (rpc-version 19). This also drops the whole
`Prefs` ↔ `settings.json` sync layer upstream needs for embedded
mode; client preferences stay local.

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

### Q1 — skeleton
- CMake option `ENABLE_QT` (default OFF), `qt/` directory.
- Dependencies: Qt 6 (Widgets + Network). On Arch: `qt6-base`.
- RPC client on `QNetworkAccessManager`: POST to
  `/transmission/rpc`, `X-Transmission-Session-Id` handling (409
  retry), request queue (upstream `RpcQueue` idea), JSON via
  Qt JSON or nlohmann_json.
- Local daemon manager on `QProcess`: probe → attach or spawn
  `transmission-lt --config-dir <default>` as a child process,
  wait for `session-get`, terminate the child on clean quit.
- Main window with a torrent model (`QAbstractItemModel`) fed by a
  `torrent-get` poll; delta sync by torrent `id`; reconnect with
  backoff. Keep the list to name/status/size/progress; no power
  columns until Q3.

### Q2 — actions
- Start / stop / pause, queue up/down, remove (+ delete data),
  verify, reannounce.
- Add torrent (.torrent file) and magnet link.
- Filters (all / active / downloading / seeding / completed /
  error) and sorting by the standard columns.

### Q3 — details
- Details dialog: files (with wanted priorities), trackers
  (announce state, seeder/leecher counts, `N/A` when unknown),
  peers, session/statistics tab.
- Speed / ratio / ETA formatting shared with the daemon's field
  names from `docs/rpc-parity.md`.

### Q4 — preferences and polish
- Settings: server URL (empty = local daemon), credentials,
  polling interval, download directory defaults; persisted locally
  (not in `settings.json`). A single "Use a remote server" toggle
  switches local/remote mode; everything else stays hidden in an
  Advanced section.
- i18n (en + ru) via Qt Linguist, mirroring `transgui-fyne` strings.
- System tray icon (optional, after Q1/Q2).

### Q5 — packaging
- Arch package `transmission-lt-qt`, built on `ai-cuda` like the
  daemon.
- Windows with `windeployqt`, only after Q4 works on Linux.

## Non-goals

- No embedded engine, no `libtransmission` dependency.
- No server list initially (upstream #1538 is still open; one
  server first).
- No separate `transmission-remote`-style CLI (that already exists
  as `transmission-remote` in upstream; out of scope here).
