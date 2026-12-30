# GTK client UI map (upstream `transmission-gtk`, GTK 4)

Source: `gtk/ui/gtk4/*.ui` (GTK 3 variants live in `gtk/ui/gtk3/`),
`gtk/MainWindow.cc`, `gtk/TorrentCellRenderer.cc`, `gtk/Actions.cc`.
The window itself is `GtkApplicationWindow`; the UI is loaded from a
gresource (`transmission.gresource.xml`).

## Main window (`MainWindow.ui`)

Layout is a vertical `GtkBox` (`window_layout`):

1. **Toolbar** (`GtkBox`, css `toolbar horizontal`) — action buttons
   only, no menubar in the window itself (menus live in the app menu /
   gear menu):
   - `open_file_button` (Open a torrent) → `win.open-torrent`
   - `start_torrent_button` (Start)
   - `pause_torrent_button` (Pause)
   - `remove_torrent_button` (Remove)
   - `torrent_properties_button` (Properties → DetailsDialog)
   - `filterbar` — custom `FilterBar` widget (see below)
   - `torrents_view_scroll` → `GtkListView torrents_view`
2. **Status bar** (`statusbar` GtkBox):
   - `gear_button` (GtkMenuButton) — app menu: preferences, stats,
     message log, about, quit
   - `alt_speed_button` (GtkToggleButton) — turtle / alt-speed toggle
   - `download_speed_label`, `upload_speed_label`
   - `statistics_label` — session totals / ratio
   - `ratio_button` (GtkMenuButton) — seed ratio limit presets

## Filter bar (`FilterBar.ui`, custom widget `gtk/FilterBar.cc`)

- `show_mode_combo` — All / Active / Downloading / Seeding /
  Completed / Paused / Error (activity filter)
- `tracker_combo` — filter by tracker (host), with counts
- `text_entry` — free-text search by torrent name

## Torrent list (`GtkListView` + `TorrentCellRenderer.cc`)

Single custom column, rendered by C++ (`render_compact` /
`render_full`): icon, torrent name, short status text
(e.g. "Downloading", "Seeding", "Paused") and a progress bar
coloured by activity (down = blue-ish, seed = green-ish, idle =
grey). No sortable table columns in GTK 4; sorting is via app
actions (`sort-torrents` radio actions in `Actions.cc`).

Model: `Session` (gtkmm) owns a `Gio::ListModel` of `Torrent`
objects backed by `tr_session`; change flags in `gtk/Torrent.h`
(ETA, speeds, ratio, queue position, ...) drive re-renders.

## Details dialog (`DetailsDialog.ui`, `GtkNotebook` — 5 tabs)

1. **Info** — activity grid (size, have, uploaded, downloaded,
   state, running time, remaining time, last activity, error) and
   details grid (location, hash, privacy, origin, added date,
   comment via `GtkTextView`).
2. **Peers** — `GtkPaned` with `webseeds_view` and `peers_view`
   `GtkTreeView`s; `more_peer_details_check` toggles extra columns.
3. **Trackers** — `trackers_view` `GtkTreeView` + Add / Edit /
   Remove tracker buttons; `more_tracker_details_check`,
   `backup_trackers_check`.
4. **Files** — `files_view` `GtkTreeView` (recursive file tree).
5. **Options** — speed section (honour session limits, per-torrent
   download/upload limit checkboxes + spin buttons, bandwidth
   priority combo), seeding limits (ratio / idle limit
   combo+spin), peer connections (max peers spin).

## Preferences dialog (`PrefsDialog.ui`, `GtkNotebook` — 8 tabs)

Speed (upload/download limits, alt-speed limits + schedule),
Downloading (watch dir, show options on add, start on add,
download dir via `PathButton`, download queue, incomplete-dir /
suffix / done script), Seeding (ratio/idle stop, done script),
Privacy (encryption mode, blocklist), Network (listening port,
port forwarding, peer limits, uTP/PEX/DHT/LPD, default trackers),
Desktop (inhibit hibernation, systray, notifications), Remote
(RPC enable/port/auth/whitelist, open web client). Buttons:
Help, Close. Note: there is **no** local/remote session switch —
GTK is embedded-only.

## Other dialogs

- `OptionsDialog.ui` (add torrent): source/destination `PathButton`s,
  file tree with per-file priorities (`priority_combo`), start /
  trash checkboxes, free-space label.
- `MakeDialog.ui` + `MakeProgressDialog.ui`: create torrent
  (source folder/file, piece size slider, trackers text view,
  comment/source/private), progress bar.
- `RelocateDialog.ui`: new location `PathButton`, move-data vs
  find-data radios.
- `StatsDialog.ui`: current-session and total stats grids
  (uploaded, downloaded, ratio, duration, start count), Reset.
- `MessageLogWindow.ui`: separate window, toolbar (Save as, Clear,
  Pause, level combo), `GtkTreeView` of messages.
- `AddTrackerDialog.ui` / `EditTrackersDialog.ui` /
  `TorrentUrlChooserDialog.ui`: single URL entry / bulk tracker
  text view.

## What to take for transmission-lt GTK

Keep the shape (toolbar actions + filter bar + single-column list
with progress), but drop the menubar complexity: the simple UI
needs Open / Pause / Resume / Remove, filters, and Details. Prefs
shrink to server URL + credentials + Advanced (daemon lifecycle
and limits). No embedded-session prefs, no Remote tab — that tab
becomes the local/remote switch from `docs/gtk-plan.md`.
