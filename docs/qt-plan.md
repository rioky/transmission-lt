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

## Plan

### Q1 — skeleton
- CMake option `ENABLE_QT` (default OFF), `qt/` directory.
- Dependencies: Qt 6 (Widgets + Network). On Arch: `qt6-base`.
- RPC client on `QNetworkAccessManager`: POST to
  `/transmission/rpc`, `X-Transmission-Session-Id` handling (409
  retry), request queue (upstream `RpcQueue` idea), JSON via
  Qt JSON or nlohmann_json.
- Main window with a torrent model (`QAbstractItemModel`) fed by a
  `torrent-get` poll; delta sync by torrent `id`; reconnect with
  backoff.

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
- Settings: server URL, credentials, polling interval, download
  directory defaults; persisted locally (not in `settings.json`).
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
