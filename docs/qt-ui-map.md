# Qt client UI map (upstream `transmission-qt`, Qt 6)

Source: `qt/*.ui` (Qt Designer files, `qt/application.qrc`),
`qt/MainWindow.cc`, `qt/FilterBar.cc`, `qt/TorrentModel.h`,
`qt/Torrent.h`. Custom widgets: `FilterBar`, `PathButton`,
`SqueezeLabel`, `FreeSpaceLabel`, `TorrentView`/`TorrentDelegate`,
`FileTreeView`.

## Main window (`MainWindow.ui`, `QMainWindow`)

- **Menu bar** (`menubar`): File (Open file, Add URL, ...),
  Edit, View (Filterbar / Toolbar toggles), Torrent, Queue,
  Help. Tray menu is built in code (`MainWindow.cc`).
- **Tool bar** (`toolBar`): Open, Add URL, Start, Pause, Stop,
  Remove, Details, Queue Up/Down/Top/Bottom, Session (local/
  remote switch), Preferences, Statistics, Alt-speed.
- **Filter bar** (code-built `FilterBar`, inserted above the list):
  activity combo (All / Active / Downloading / Seeding /
  Completed / Paused / Error, with counts), tracker combo
  (host, with counts), free-text `QLineEdit`.
- **Torrent list** (`TorrentView listView`, `QAbstractItemModel`
  via `TorrentFilter` over `TorrentModel`): sortable table.
  Columns are the `Torrent::Field` set in `qt/Torrent.h` —
  name, status, progress (percent done / recheck), peers,
  down/up speed, size when done, ratio, ETA, queue position,
  added date, hash, etc. Header double-click clears the filter.
- **Status bar** (`statusBar`): `optionsButton`, `altSpeedButton`
  (turtle), `networkLabel`, `downloadSpeedLabel`,
  `uploadSpeedLabel`, `statsLabel`, `statsModeButton`
  (current session vs total).

## Details dialog (`DetailsDialog.ui`, `QTabWidget` — 4 tabs)

1. **Info** — activity group (have, availability, uploaded,
   downloaded, state, running time, remaining time, last
   activity, error) and details group (size, location, hash,
   privacy, origin, added date, labels, comment via
   `QPlainTextEdit`).
2. **Peers** — `QTreeWidget peersView`.
3. **Trackers** — `QListView trackersView` + Add / Edit / Remove
   tracker buttons; `showTrackerScrapesCheck`,
   `showBackupTrackersCheck`.
4. **Files** — `FileTreeView filesView` (recursive file tree).
5. **Options** — speed group (honour session limits, per-torrent
   up/down limit checkboxes + spin boxes, bandwidth priority
   combo), seeding limits (ratio / idle), peer connections
   (peer limit spin).

## Preferences dialog (`PrefsDialog.ui`, `QTabWidget` — 8 tabs)

Speed (limits, alt-speed limits + schedule), Downloading (watch
dir, show options, start on add, clipboard detection, download
dir via `PathButton` + `FreeSpaceLabel`, download queue,
incomplete-dir / suffix / done script), Seeding (ratio/idle
stop, done script), Privacy (encryption, blocklist), Network
(peer port, port forwarding, peer limits, uTP/PEX/DHT/LPD,
default trackers), Desktop (tray icon, start minimised,
notifications), Remote (RPC enable/port/auth/whitelist, open
web client). Note: the Remote tab configures the *embedded*
daemon's RPC; the local/remote switch itself lives in
`SessionDialog.ui`.

## Session dialog (`SessionDialog.ui`)

Local / Remote session radios; remote fields: host, port,
auth (username/password), RPC URL path. This is the only place
the embedded-vs-remote choice is made (see `docs/qt-plan.md`).

## Other dialogs

- `OptionsDialog.ui` (add torrent): source/destination via
  `PathButton` + `QStackedWidget`, `FileTreeView` with
  per-file priorities (`priorityCombo`), start / trash
  checkboxes, `FreeSpaceLabel`.
- `MakeDialog.ui` + `MakeProgressDialog.ui`: create torrent
  (source folder/file radios, piece-size slider, trackers
  `QPlainTextEdit`, comment/source/private), progress bar.
- `RelocateDialog.ui`: new location, move-data vs find-data
  radios.
- `TrackersDialog.ui`: bulk tracker list (`QPlainTextEdit`)
  with backup/primary sections.
- `StatsDialog.ui`: current-session and total stats groups
  (uploaded, downloaded, ratio, duration, start count).
- `AboutDialog.ui` / `LicenseDialog.ui`: static text.

## What to take for transmission-lt Qt

Keep the menu + toolbar + filter bar + sortable table shape and
the Details tabs, but drop the embedded-session prefs: no Remote
tab, no Session dialog — one "Use a remote server" toggle
decides local (spawn daemon) vs remote. Simple UI by default:
name/status/size/progress columns only, the rest behind Details
and an Advanced section.
