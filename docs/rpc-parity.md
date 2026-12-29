# RPC parity inventory

Target: a `libtorrent`-rasterbar daemon speaking the same RPC as upstream
Transmission, so `transgui-fyne` and other Transmission 4.x clients work
unchanged.

## Sources

| Source | Used for |
|---|---|
| `transmission@f2eae34df` `docs/rpc-spec.md` | Method list, field tables, history |
| `transmission@f2eae34df` `libtransmission/rpcimpl.cc`, `rpcimpl.h` | Authoritative dispatch and field handling; the spec lags the code in a few places (noted below) |
| `transgui-fyne/internal/rpc/{client,actions,details}.go` | What the GUI actually requests/sends (legacy dialect, see below) |
| `transgui-fyne/internal/ui/{settings,ui,details,add,mobile}.go` | Which `Client` methods and `session-set` keys are reachable from the UI |

## Counts

| Surface | Count |
|---|---|
| RPC methods | 24 upstream (20 synchronous + 4 async in `rpcimpl.cc`); `transmission-lt` dispatches all 24 plus `blocklist-size` (`torrent-pause` is an alias for `torrent-stop`) |
| `torrent-get` top-level fields | All 81 upstream in code; plus 8 extras: `info_hash` (alias of `hash_string`), `total_uploaded`, `total_downloaded`, and legacy `seeders`, `leechers`, `last_announce_time`, `next_announce_time`, `announce_response` |
| `torrent-get` nested objects | `peers` 20 distinct (22 spellings, incl. `client`/`flags` aliases), `tracker_stats` 29 (28 upstream + `scrape_last_peer_count`), `trackers` 5, `files` 5, `file_stats` 3, `webseeds_ex` 3, `peers_from` 8 |
| `session-get` fields | 79 in code: all 62 upstream + 17 extras (settings-only `preallocation`, `proxy-url`, `rpc-*`, `message-level`, `umask`; session-stats-only `active-torrent-count`, `download-speed`, `upload-speed`) |
| `session-set` fields | all 52 upstream (62 minus 10 getter-only) + 32 `settings.json`-only keys = 84 distinct destinations (85 spellings; `cache-size-mb` aliases `cache-size-mib`) |
| `torrent-set` keys | all 25 upstream keys + `ids`, plus `location`, `paused`, `upload-slots`, and legacy `priority`/`wanted` index maps |
| `torrent-add` params | 15 names handled: upstream set minus `cookies`, plus `magnet-link` (and `http(s)://` `filename` fetched first) |
| `session_stats` | 7 top-level + 2 × 5-field stats objects |
| `group_get`/`group_set` fields | 6 |

## Version and dialect

- `rpc_version_semver` is **6.1.0** (`RPC_VERSION_VARS(6, 1, 0)` in
  `rpcimpl.h`), also sent as the `X-Transmission-Rpc-Version` header on
  409 responses.
- The deprecated integer `rpc_version` is still **18** in `rpcimpl.cc`
  (`// TODO: 18 == 6.0.0, bump … before releasing 6.1.0`), minimum **14**.
  Report **19** for a 6.1.0 daemon (4.1.1 bumped the integer to 19;
  `transmission-lt` README and the GUI test fixture already assume 19).
  Only the GUI's `RPCVersion >= 16` table-format check depends on it.
- Two wire dialects must both work. Modern JSON-RPC 2.0:
  `{"jsonrpc":"2.0","method":…,"params":{…},"id":…}` →
  `{"jsonrpc":"2.0","result":{…},"error":{…},"id":…}` (or HTTP 204 for
  notifications). Legacy (pre-4.1, `api-compat.cc` translation):
  `{"method":…,"arguments":{…}}` → `{"arguments":{…},"result":"success"}`,
  with kebab-case/camelCase keys. **The GUI uses only the legacy dialect**
  (`doRequest` in `client.go`), and requests `format:"table"` only for
  polling `torrent-get` (RPC ≥ 16); details fetches use object format.
- Transport: `X-Transmission-Session-Id` with HTTP 409 retry, HTTP Basic
  auth, host whitelist, batch requests (array of requests). `ids` is an
  int, an array of ints / SHA1 hash strings, or `"recently_active"`
  (then `torrent-get` also returns `removed`). Integer ids are not
  stable across restarts; hashes are.

## GUI coverage (what must work first)

- **Methods used: 12 of 24** — `torrent-get`, `torrent-add`,
  `torrent-start`, `torrent-stop`, `torrent-verify`, `torrent-remove`,
  `torrent-set`, `session-get`, `session-set`, `free-space`, `port-test`.
  No other method has a `doRequest` call anywhere in `internal/rpc`.
- **`torrent-get`: 44 distinct field strings** requested (legacy
  spellings), the union of `baseTorrentFields` (27, polling) +
  `fullTorrentFields` (+`downloadDir`, `trackerStats`) + details
  (`peers`; `files`, `priorities`, `wanted`, `downloadDir`;
  `trackers`, `trackerStats`, `nextAnnounceTime`; 36-field
  `generalInfoFields`). Four have no modern top-level equivalent;
  `transmission-lt` emits them as top-level extras instead:
  `seeders`/`leechers` from connected-peer counts
  (`num_seeds` / `num_peers - num_seeds`, not swarm counts),
  `nextAnnounceTime` from `status.next_announce`, and
  `announceResponse` always `""`. In snake_case the rest map
  1:1 to §2 (`errorString`→`error_string`, `rateDownload`→
  `rate_download`, `downloadDir`→`download_dir`, …).
- **Sub-objects actually parsed are subsets**: `peers` parses only
  `address, port, clientName/client, flagStr/flags, isDownloadingFrom,
  isUploadingTo, isUTP, progress, rateToClient, rateToPeer`
  (+ legacy `country`, `peerClientVersion`); `files` parses only
  `name, length, bytesCompleted`; `trackers` parses only `announce,
  tier`; `trackerStats` parses `announce/announceURL, announceState/
  status, seederCount/seeders, leecherCount/leechers,
  lastAnnounceSucceeded, lastAnnounceResult, nextAnnounceTime, tier,
  isEnabled` (the last is not a current field). Full sub-object parity
  is still the goal — other clients use the rest.
- **`session-get`**: called with no `fields` (all 79 returned), parsed
  into 27 `SessionInfo` fields, several in legacy spelling
  (`rpc-version`, `min-rpc-version` — matches no upstream key,
  `cache-size-mb`, `seedRatioLimit`, `download-dir`, …).
- **`session-set`**: 24 distinct keys sent from `internal/ui/settings.go`
  (`download-dir`, `seed-ratio-limit[-limited]`, `cache-size-mb`,
  `idle-seeding-limit[-enabled]`, `peer-port`, `peer-limit-global`,
  `speed-limit-down[-enabled]`, `speed-limit-up[-enabled]`,
  `download-queue-size`, `seed-queue-size`, `queue-stalled-minutes`,
  `port-forwarding-enabled`, `encryption`, `pex-enabled`,
  `dht-enabled`, `lpd-enabled`, `utp-enabled`,
  `download-queue-enabled`, `seed-queue-enabled`,
  `queue-stalled-enabled`).
- **`torrent-set`**: only `bandwidthPriority` (torrent-wide) plus the
  legacy per-file maps `"priority": {index: -1|0|1}` and
  `"wanted": {index: bool}`. `rpcimpl.cc` handles only the array forms
  `priority_high/low/normal` and `files_wanted/files_unwanted`, so keep
  a compat shim for the map forms.
- **`torrent-add`**: only `filename` (path or magnet), `metainfo`
  (base64), `download-dir`, `paused`.

## 1. Methods

Priority: **core** = GUI-used, or needed for coherent queue/stats
behaviour; **second** = completeness. "Source idea" is the
libtorrent handle/session API that should back the method; own-state
means a side map keyed by torrent (persisted in the resume file).

| Method | GUI? | Priority | Parameters / response | libtorrent source idea |
|---|---|---|---|---|
| `torrent_get` | Yes | core | `ids?`, `fields` (required), `format?: objects\|table` → `torrents` (+ `removed` for `recently_active`) | §2; `torrent_handle::status()`, `get_peer_info()`, `trackers()`, `file_priorities()`, `piece_availability()` |
| `torrent_add` | Yes | core | `filename` (path, magnet, or `http(s)://` URL fetched first) / `magnet-link` or `metainfo` (base64) + optional (see §5) → `torrent_added` or `torrent_duplicate` (`id`, `name`, `hash_string`) | `session::add_torrent(entry/torrent_info, params)`; async — reply on `torrent_added_alert` / metadata |
| `torrent_start` | Yes | core | `ids?` | `handle::resume()` |
| `torrent_start_now` | No | core | `ids?` | `handle::resume()` + own queue: skip queue, mark active |
| `torrent_stop` | Yes | core | `ids?` | `handle::pause()` |
| `torrent_verify` | Yes | core | `ids?` | `handle::force_recheck()` |
| `torrent_set` | Yes | core | `ids` + 25 upstream keys, plus `location`, `paused`, `upload-slots` and legacy `priority`/`wanted` maps (§5) | per key: `handle::set_*`, `file_priorities`, own state |
| `torrent_remove` | Yes | core | `ids`, `delete_local_data?` | `session::remove_torrent(handle, flags)`; delete files if asked |
| `torrent_set_location` | No | core | `ids`, `location`, `move?` | `handle::move_storage(path, move, cb)` |
| `torrent_reannounce` | No | second | `ids?` | `handle::force_reannounce()` |
| `torrent_rename_path` | No | second | `ids` (exactly 1), `path`, `name` → `id`, `path`, `name` | `handle::rename_file(index, new_name, cb)` (async) |
| `session_get` | Yes | core | `fields?` → requested subset, or all 79 | §3 |
| `session_set` | Yes | core | any §4 key → no result | §4 |
| `session_stats` | No | core | none → `active_torrent_count`, `paused_torrent_count`, `torrent_count`, `download_speed`, `upload_speed`, `current_stats`, `cumulative_stats` (each 5 fields: `uploaded_bytes`, `downloaded_bytes`, `files_added`, `seconds_active`, `session_count`) | own counters + `session::get_status()` rates; `files_added` / `seconds_active` own |
| `session_close` | No | second | none | own flag → main loop shuts down |
| `queue_move_top` / `queue_move_up` / `queue_move_down` / `queue_move_bottom` | No | core | `ids` | own download/seed queue order (§2 `queue_position`) |
| `blocklist_update` | No | core | none → `blocklist_size` (plus hyphenated spelling) | fetch `blocklist_url`, parse into `lt::ip_filter`, apply per handle |
| `blocklist_size` | No | core | none → `total_size`, `last_updated_time` (all spellings) | extra (not upstream): current rule count and last fetch time, without refetching |
| `port_test` | Yes | core | `ip_protocol?: ipv4\|ipv6` → `port_is_open`, `ip_protocol?` | DNS A-query from the peer port (ephemeral if held), reply matched by transaction id, 2 s per server; IPv4: 8.8.8.8:53 then 1.1.1.1:53, IPv6: Google/Cloudflare DNS — proves the router forwards the peer port |
| `free_space` | Yes | core | `path` → `path`, `size_bytes`, `total_size` | `statvfs` on `path` |
| `group_get` | No | second | `name?` (string or array) → `group` array of 6-field objects | own bandwidth groups |
| `group_set` | No | second | `name` + up to 5 limit/honours keys | own groups; apply as `handle::set_upload/download_limit` to members (approx. — libtorrent has no groups) |

## 2. `torrent-get` fields (81 upstream, 79 in code)

Types follow the spec: `int` = JSON integer, `double` = JSON float.
The table lists the upstream 81; the two marked **missing** are not
emitted, and 8 extra entries (`info_hash`, `total_uploaded`,
`total_downloaded`, `seeders`, `leechers`, `last_announce_time`,
`next_announce_time`, `announce_response`) are documented in Counts.
Difficulty: **easy** = direct API, **medium** = mapping/derivation,
**hard** = own state or no direct libtorrent API, **approx** = will
never match upstream exactly. The `torrent_status` / `torrent_handle`
/ `entry` column says where the value comes from.

| Field | Type | libtorrent source | Difficulty / note |
|---|---|---|---|
| `activity_date` | int | `torrent_status::last_seen_complete` | approx: `last_seen_complete`, else `added_date` |
| `added_date` | int | own state (resume) | easy: set at add, persist |
| `availability` | array\<int\> | `handle::piece_availability()` | medium: peer counts per piece; overwrite with `-1` for pieces we have |
| `bandwidth_priority` | int (-1/0/1) | own state | easy (stored only): no libtorrent equivalent, no effect on limits yet |
| `bytes_completed` | array\<int\> | `handle::file_progress()` | medium: bytes present per file; close to upstream, not identical for unwanted files |
| `comment` | string | `entry` / `torrent_info::comment()` | easy |
| `corrupt_ever` | int | own state (resume) | count of `hash_failed_alert`s (2.0.16 name), persisted in `torrents.json`; not upstream's corrupt-byte total |
| `creator` | string | `entry` / `torrent_info::creator()` | easy |
| `date_created` | int | `entry` / `torrent_info::creation_date()` | easy |
| `desired_available` | int | derived | approx: `left_until_done` (`total_wanted - total_wanted_done`) |
| `done_date` | int | `torrent_status::completed_time` | easy: `completed_time` (0 if never complete) |
| `download_dir` | string | `handle::save_path()` | easy |
| `download_limit` | int (KiB/s) | own state + `handle::set_download_limit()` | easy: store KiB/s, apply as B/s |
| `download_limited` | bool | own state | easy: store flag (libtorrent limit `-1` = unlimited) |
| `downloaded_ever` | int | `torrent_status::all_time_download` | easy |
| `edit_date` | int | own state | easy: stamped on add and by most `torrent-set` setters (`record_edit`) |
| `error` | int | `torrent_status::errc` | approx: `5` while checking with `errc` set or counted hash failures, `6` when `errc` is set, else `0` |
| `error_string` | string | `torrent_status::errc` | approx: `errc.message()`, else `""` |
| `eta` | int | derived | approx: `left_until_done / download_payload_rate`, `-1` when seeding or rate 0 |
| `eta_idle` | int | — | `-1` unless seeding, not paused, upload < 1 B/s and an idle limit applies; then seconds left until it fires (sweep's `last_activity_` baseline, `start_date` fallback) |
| `file_count` | int | `entry` / `torrent_info::num_files()` | easy |
| `files` | array\<object\> | `entry` files + `handle::file_progress()` | medium: `begin_piece`/`end_piece` computed from file offset ÷ piece size; `bytes_completed` from `file_progress()` |
| `file_stats` | array\<object\> | `handle::file_progress()` + `file_priorities()` | medium: `priority` maps libtorrent 0/1/2/7 → -1/0/1; `wanted` = priority ≠ 0 |
| `group` | string | own state | easy: store; limits via `group_get/set` are approx. |
| `hash_string` | string | `entry` / `torrent_info::info_hashes().v1` | easy: v1 hex (magnets may be v2-only → return v2 hex as fallback) |
| `have_unchecked` | int | derived | approx: `total_done - have_valid` (downloaded but not in verified pieces) |
| `have_valid` | int | `torrent_status::num_complete_pieces` | approx: `num_complete_pieces × piece_size`, capped at `total_size` |
| `honors_session_limits` | bool | own state | easy: store |
| `id` | int | own state | easy: sequential, not stable across restarts |
| `is_finished` | bool | `torrent_status::is_finished` | easy |
| `is_private` | bool | `entry` private flag | easy |
| `is_stalled` | bool | derived | approx: not paused, downloading/downloading-metadata, both payload rates 0, and (when `queue_stalled_enabled`) idle for `queue_stalled_minutes` from the sweep's last-activity baseline |
| `labels` | array\<string\> | own state (resume) | easy: store; no libtorrent equivalent |
| `left_until_done` | int | derived | easy: `max(0, total_wanted - total_wanted_done)` |
| `magnet_link` | string | derived from `entry` | easy: build `magnet:?xt=urn:btih:…&dn=…&tr=…` from hash + announce list |
| `manual_announce_time` | int | own state | trivial: deprecated, never worked upstream — return `0` |
| `max_connected_peers` | int | own state | easy: legacy alias of `peer_limit` |
| `metadata_percent_complete` | double | `torrent_status::has_metadata` | hard: libtorrent has no fraction; return `1.0` once metadata arrives, else `0.0` |
| `name` | string | `entry` / `torrent_info::name()` | easy |
| `peer_limit` | int | own state + `handle::set_max_connections()` | easy |
| `peers` | array\<object\> | `handle::get_peer_info()` | medium: see nested table; `flag_str` synthesised from flags |
| `peers_connected` | int | `torrent_status::num_peers` | easy |
| `peers_from` | object | `peer_info::source` / `holepunched` flag | approx: `from_cache` and `from_ltep` always `0` (no libtorrent source) |
| `peers_getting_from_us` | int | `handle::get_peer_info()` | approx: count peers with `payload_up_speed > 0` |
| `peers_sending_to_us` | int | `handle::get_peer_info()` | approx: count peers with `payload_down_speed > 0` |
| `percent_complete` | double | `torrent_status::total_done / total` | easy: fraction of **all** bytes downloaded (incl. unwanted, excl. pad files) |
| `percent_done` | double | `torrent_status::total_wanted_done / total_wanted` | easy: fraction of **wanted** bytes downloaded |
| `piece_count` | int | `entry` / `torrent_info::num_pieces()` | easy |
| `piece_size` | int | `entry` / `torrent_info::piece_length()` | easy |
| `pieces` | base64 string | `torrent_status::pieces` | easy: base64 bitfield from the status bitfield, MSB first |
| `primary_mime_type` | string | — | Extension guess from the first non-pad file (video/audio/image/text/pdf/zip/torrent); `""` for unknown or no files |
| `priorities` | array\<int\> | `handle::file_priorities()` | medium: map 0/1/2/7 → -1/0/1 (7 = compact/sequential → 0) |
| `queue_position` | int | own state | **hard**: separate download and seed queues; `start_now` bypass, stalled handling |
| `rate_download` | int | `torrent_status::download_payload_rate` | easy |
| `rate_upload` | int | `torrent_status::upload_payload_rate` | easy |
| `recheck_progress` | double | `torrent_status::progress` while checking | approx: `status.progress` during checking_files / checking_resume_data, else `0.0` |
| `seconds_downloading` | int | `torrent_status::active_duration - finished_duration` | easy: derived, not accumulated |
| `seconds_seeding` | int | `torrent_status::seeding_duration` | easy: derived, not accumulated |
| `seed_idle_limit` | int (min) | own state | medium: store; enforce with own last-activity sweep |
| `seed_idle_mode` | int | own state | easy: 0 session, 1 global, 2 per-torrent |
| `seed_ratio_limit` | double | own state | **hard**: enforce with own sweep over `all_time_upload / all_time_download` |
| `seed_ratio_mode` | int | own state | easy: 0 session, 1 global, 2 per-torrent |
| `sequential_download` | bool | `handle::set_sequential_download()` | easy |
| `sequential_download_from_piece` | int | own state | stored/reported only (-1 = unset): no piece deadlines; the handle's sequential flag is toggled on |
| `size_when_done` | int | `torrent_status::total_wanted` | easy: `total_wanted` (else `total`) |
| `source` | string | own state | easy: `"magnet"` / `"metainfo"` / `"file"` for how it was added, restored from the sidecar |
| `start_date` | int | own state (resume) | easy: stamped by `start()` / `start_now()` |
| `status` | int 0–6 | derived | medium: `handle::is_paused()` + `torrent_status::state` + own queue → 0 stopped, 1 queued verify, 2 verifying, 3 queued download, 4 downloading, 5 queued seed, 6 seeding |
| `torrent_file` | string | own state | easy: `resume_dir/<hash>.torrent` for metainfo adds; the original path for file adds / legacy restores |
| `total_size` | int | `entry` / `torrent_info::total_size()` | easy |
| `tracker_list` | string | `entry` / `torrent_info::trackers()` | medium: serialise tiers, blank line between tiers |
| `tracker_stats` | array\<object\> | `handle::trackers()` (`announce_entry`) + alert-log `TrackerTimes` | **hard**: 29 fields (28 upstream + `scrape_last_peer_count`); announce/scrape state enums, `-1` = unknown counts; 2.0.16 has no `get_tracker_info()` |
| `trackers` | array\<object\> | `handle::trackers()` / `entry` | medium: `id` = index in the live tracker list; `sitename` parsed from host |
| `upload_limit` | int (KiB/s) | own state + `handle::set_upload_limit()` | easy: store KiB/s, apply as B/s |
| `upload_limited` | bool | own state | easy: store flag |
| `upload_ratio` | double | derived | easy: `all_time_upload / all_time_download`, `-1.0` when nothing downloaded; cumulative, not current-session |
| `uploaded_ever` | int | `torrent_status::all_time_upload` | easy |
| `wanted` | array\<bool\> | `handle::file_priorities()` | easy: `priority ≠ 0` |
| `webseeds` | array\<string\> | `entry` / `torrent_info::web_seeds()` | easy: deprecated |
| `webseeds_ex` | array\<object\> | `entry` webseeds | placeholder: `is_downloading` always `false`, `download_bytes_per_second` always `0` (no per-webseed source) |
| `webseeds_sending_to_us` | int | — | placeholder: always `0` |

### Nested `torrent-get` objects

`peers` (20 distinct, 22 spellings) from `peer_info`: `address` (ip),
`port`, `peer_id` (base64), `client_name` (also emitted as `client`),
`flag_str` (also `flags`; synthesised from flags), `progress`
(fraction), `rate_to_client` / `rate_to_peer` (≤/≥ payload rates),
`bytes_to_client` / `bytes_to_peer` (`total_download` /
`total_upload`), `client_is_choked` / `peer_is_choked`,
`client_is_interested` / `peer_is_interested`,
`is_downloading_from`, `is_uploading_to`, `is_incoming`,
`is_encrypted`, `is_utp`. `supports_holepunch` is the `holepunched`
flag.

`peers_from` (8): `from_cache`, `from_dht`, `from_holepunch`,
`from_incoming`, `from_lpd`, `from_ltep`, `from_pex`, `from_tracker`.
Map `peer_info::source` (tracker/dht/lsd/pex/incoming) plus the
`holepunched` flag for `from_holepunch`; `from_cache` and `from_ltep`
stay `0`.

`files` (5): `name` (path), `length` (size), `bytes_completed`
(`file_progress()`), `begin_piece` / `end_piece` (from file offset ÷
piece size). `file_stats` (3): `bytes_completed`, `wanted`,
`priority` — same sources, priority mapped as above.

`trackers` (5): `announce`, `id`, `scrape` (derived from announce,
UDP → same URL), `sitename` (host), `tier`.
`tracker_stats` (29): `announce`, `id`, `scrape`, `tier`, `sitename`,
`host`, `announce_state`, `scrape_state`, `has_announced`,
`has_scraped`, `announce`/`scrape` `last_*` (time, start time,
succeeded, result, timed out; peer count for announce only in
upstream, plus the extra `scrape_last_peer_count` here),
`next_announce_time`, `next_scrape_time`, `download_count`,
`downloader_count`, `seeder_count`, `leecher_count`, `is_backup`.
Live state from `handle::trackers()` (`announce_entry`); `last_*`
times/counts from the alert-log `TrackerTimes`, including
`announce_last_result` (`TrackerTimes::announce_result`: `"Success"`
on `tracker_reply_alert`, else the `tracker_error_alert` text;
per-socket errors are aggregated until the next reply / announce
round, so a later noisy socket does not overwrite a success;
`errors::announce_skipped` per-socket skips and `tracker_error_alert`s
from local-only sockets (loopback, link-local, 172.16.0.0/12) keep
the previous result, with a live-entry fallback mapping the skipping
message to `""`). `scrape_last_result` is always `""`; `next_scrape_time` is
last scrape + 1800 s (falling back to `next_announce_time`). `announce_state` follows upstream
`tr_tracker_state`: 0 inactive (no live entry), 3 active
(`updating`), 1 waiting (`next_announce` in the future), 2 queued
(due now, `fails > 0`), otherwise 1. Counts stay `-1` when unknown.

`webseeds_ex` (3): `url` from `entry`, `is_downloading` /
`download_bytes_per_second` placeholders (`false` / `0`; no per-webseed
rate in `torrent_status`).

## 3. `session-get` fields (62 upstream, 79 in code)

`session-set` accepts the 52 with a setter (§4); the other 10 upstream
fields are getter-only: `blocklist_size`, `config_dir`,
`download_dir_free_space`, `rpc_version`, `rpc_version_minimum`,
`rpc_version_semver`, `session_id`, `units`, `version` — plus
`tcp_enabled`, which `transmission-lt` also stores and accepts in
`session-set` (reported effective, intersected with
`preferred_transports`). Of the 17 extra fields, `active_torrent_count`,
`download_speed` and `upload_speed` are likewise read-only; the rest
are `settings.json`-only keys. The upstream 62:

| Field | Type | libtorrent source | Difficulty / note |
|---|---|---|---|
| `alt_speed_down` | int (KiB/s) | own state | medium: apply on toggle via `session::set_download_rate_limit()` |
| `alt_speed_enabled` | bool | own state | easy: alt limits override normal limits |
| `alt_speed_time_begin` | int (min past midnight) | own state | easy: schedule sweep |
| `alt_speed_time_day` | string | own state | easy: `all`, `weekdays`, `weekends`, weekday names |
| `alt_speed_time_enabled` | bool | own state | easy |
| `alt_speed_time_end` | int (min past midnight) | own state | easy: schedule sweep |
| `alt_speed_up` | int (KiB/s) | own state | medium: apply on toggle via `session::set_upload_rate_limit()` |
| `anti_brute_force_enabled` | bool | own state | easy: RPC-only |
| `anti_brute_force_threshold` | int | own state | easy: code-only, not in spec; RPC-only |
| `blocklist_enabled` | bool | own state | medium: build `lt::ip_filter`, apply per handle |
| `blocklist_size` | int | own state | easy: rule count; getter-only |
| `blocklist_url` | string | own state | easy: used by `blocklist_update` |
| `cache_size_mib` | int | own state | trivial: deprecated, memory cache removed — store and ignore |
| `config_dir` | string | own state | trivial: getter-only |
| `default_trackers` | string | own state | medium: append tier list on add |
| `dht_enabled` | bool | `session_settings::enable_dht` | easy |
| `download_dir` | string | own state | medium: default `save_path` on add |
| `download_dir_free_space` | int | `std::filesystem::space(download_dir)` | easy: deprecated, use `free_space`; getter-only, `-1` on error |
| `download_queue_enabled` | bool | own state | easy: queue policy |
| `download_queue_size` | int | own state | easy: queue policy |
| `encryption` | string | `session_settings::prefer_rc4` | approx: `required`/`preferred` → RC4; `allowed` → plain; libtorrent has no 3-way mode |
| `idle_seeding_limit` | int (min) | own state | medium: enforce with own sweep |
| `idle_seeding_limit_enabled` | bool | own state | easy |
| `incomplete_dir` | string | own state | hard: save there until complete, then move |
| `incomplete_dir_enabled` | bool | own state | easy: flag only |
| `lpd_enabled` | bool | `session_settings::enable_lsd` | easy |
| `peer_limit_global` | int | `session_settings::max_connections` | easy |
| `peer_limit_per_torrent` | int | `session_settings::max_connections_per_torrent` / handle default | medium: apply as default `set_max_connections()` on add |
| `peer_port` | int | `session_settings::listen_interfaces` | easy: `session-set` calls `Engine::apply_settings()` → `session::apply_settings()`, which re-applies `listen_interfaces` live (no `listen_on()` restart) |
| `peer_port_random_on_start` | bool | own state | medium: pick random port in configured range at startup (range is not an RPC field) |
| `pex_enabled` | bool | `session_settings::enable_peer_exchange` | easy |
| `port_forwarding_enabled` | bool | `session_settings::enable_natpmp` + `enable_upnp` | easy |
| `preferred_transports` | array\<string\> | `session_settings::prefer_utp` | approx: `["utp","tcp"]` → prefer µTP; `["tcp"]` → no µTP; order beyond first is ignored |
| `queue_stalled_enabled` | bool | own state | easy |
| `queue_stalled_minutes` | int | own state | easy |
| `rename_partial_files` | bool | `session_settings::incomplete_files_ext` | approx: libtorrent appends its own incomplete suffix |
| `reqq` | int | `session_settings::request_queue_size` | easy |
| `rpc_version` | int | constant | trivial: 19 (HEAD code: 18); getter-only, deprecated |
| `rpc_version_minimum` | int | constant | trivial: 14; getter-only, deprecated |
| `rpc_version_semver` | string | constant | trivial: `"6.1.0"`; getter-only |
| `seed_ratio_limit` | double | own state | medium: default for new torrents; enforce with own sweep |
| `seed_ratio_limited` | bool | own state | easy |
| `seed_queue_enabled` | bool | own state | easy |
| `seed_queue_size` | int | own state | easy |
| `sequential_download` | bool | own state (default) | easy: apply `set_sequential_download()` on add |
| `session_id` | string | own state | easy: random token for `X-Transmission-Session-Id`; getter-only |
| `speed_limit_down` | int (KiB/s) | `session_settings::download_rate_limit` | easy: convert KiB/s ↔ B/s |
| `speed_limit_down_enabled` | bool | own state | easy: flag controls applying the limit |
| `speed_limit_up` | int (KiB/s) | `session_settings::upload_rate_limit` | easy |
| `speed_limit_up_enabled` | bool | own state | easy |
| `start_added_torrents` | bool | own state (default) | easy: default `paused` on add |
| `tcp_enabled` | bool | derived from `preferred_transports` | easy: stored flag, reported effective; deprecated |
| `trash_original_torrent_files` | bool | own state | easy: delete `.torrent` after add |
| `units` | object | constant | trivial: `speed_units`/`size_units`/`memory_units` arrays + `*_bytes` bases (1000 vs 1024); getter-only |
| `utp_enabled` | bool | derived from `preferred_transports` | easy: deprecated |
| `version` | string | constant | trivial: `"transmission-lt 0.2.1"`; getter-only |
| `script_torrent_added_enabled` | bool | own state | medium: run script on add alert |
| `script_torrent_added_filename` | string | own state | medium: path to execute |
| `script_torrent_done_enabled` | bool | own state | medium: run script on finish alert |
| `script_torrent_done_filename` | string | own state | medium |
| `script_torrent_done_seeding_enabled` | bool | own state | medium: run script when seeding completes |
| `script_torrent_done_seeding_filename` | string | own state | medium |

Extras beyond the upstream 62 (all returned by `session_get_json`
when no `fields` filter is given): `settings.json`-only keys
`preallocation`, `proxy-url` (null when unset), `rpc-enabled`,
`rpc-port`, `rpc-url`, `rpc-whitelist`, `rpc-whitelist-enabled`,
`rpc-authentication-required`, `rpc-username`, `rpc-host-whitelist`,
`rpc-host-whitelist-enabled`, `rpc-bind-address`, `message-level`,
`umask` — straight `Settings` copies, all accepted by `session-set` —
and the session-stats values
`active-torrent-count` (non-paused handles), `download-speed`,
`upload-speed` (bytes/s from `session_status`, read-only).

## 4. `session-set` fields (52 upstream)

All fields with a setter in `session_accessors()`. Unknown keys and
getter-only keys are silently ignored, as upstream. Numbers are ints
except `seed_ratio_limit` (double); speeds are KiB/s.
`transmission-lt` additionally accepts 32 `settings.json`-only keys
(84 distinct destinations in total): the `rpc-*`, `proxy-url`,
`preallocation`, `message-level`, `umask`, `announce-ip*`,
`bind-address-ipv*`, `ip-endpoints-ipv*`, `peer-congestion-algorithm`,
`peer-port-random-low/high`, `peer-socket-diffserv`,
`scrape-paused-torrents-enabled`, `sleep-per-seconds-during-verify`,
`torrent-added-verify-mode`, `torrent-complete-verify-enabled`,
`upload-slots-per-torrent`, and `tcp-enabled` (stored, reported
effective). `cache-size-mb` is a spelling alias of `cache-size-mib`.

| Field | Type | Effect |
|---|---|---|
| `alt_speed_down` | int | Alt download limit (KiB/s) |
| `alt_speed_enabled` | bool | Use alt speeds now |
| `alt_speed_time_begin` | int | Alt schedule start (min past midnight) |
| `alt_speed_time_day` | string | Alt schedule days |
| `alt_speed_time_enabled` | bool | Use alt schedule |
| `alt_speed_time_end` | int | Alt schedule end (min past midnight) |
| `alt_speed_up` | int | Alt upload limit (KiB/s) |
| `anti_brute_force_enabled` | bool | RPC brute-force protection on/off |
| `anti_brute_force_threshold` | int | Failed logins before pause |
| `blocklist_enabled` | bool | Apply blocklist |
| `blocklist_url` | string | Blocklist source URL |
| `cache_size_mib` | int | Deprecated, stored only |
| `default_trackers` | string | Tiered tracker list appended on add |
| `dht_enabled` | bool | DHT on/off |
| `download_dir` | string | Default download dir (must be absolute) |
| `download_queue_enabled` | bool | Limit concurrent downloads |
| `download_queue_size` | int | Max concurrent downloads |
| `encryption` | string | `required` / `preferred` / `allowed` |
| `idle_seeding_limit` | int | Stop seeding after N idle minutes |
| `idle_seeding_limit_enabled` | bool | Honour idle seeding limit |
| `incomplete_dir` | string | Incomplete downloads dir (must be absolute) |
| `incomplete_dir_enabled` | bool | Use incomplete dir |
| `lpd_enabled` | bool | Local Peer Discovery on/off |
| `peer_limit_global` | int | Global max peers |
| `peer_limit_per_torrent` | int | Default per-torrent max peers |
| `peer_port` | int | Listening peer port (applied live via `session::apply_settings()`) |
| `peer_port_random_on_start` | bool | Randomise peer port at startup |
| `pex_enabled` | bool | Peer Exchange on/off |
| `port_forwarding_enabled` | bool | UPnP / NAT-PMP on/off |
| `preferred_transports` | array\<string\> | `utp` and/or `tcp`, in preference order |
| `queue_stalled_enabled` | bool | Count idle torrents as stalled in queues |
| `queue_stalled_minutes` | int | Idle minutes before "stalled" |
| `rename_partial_files` | bool | Append partial suffix to incomplete files |
| `reqq` | int | Outstanding block requests per peer |
| `seed_ratio_limit` | double | Default seed ratio |
| `seed_ratio_limited` | bool | Honour default seed ratio |
| `seed_queue_enabled` | bool | Limit concurrent seeders |
| `seed_queue_size` | int | Max concurrent seeders |
| `sequential_download` | bool | Default sequential download for new torrents |
| `speed_limit_down` | int | Global download limit (KiB/s) |
| `speed_limit_down_enabled` | bool | Enable download limit |
| `speed_limit_up` | int | Global upload limit (KiB/s) |
| `speed_limit_up_enabled` | bool | Enable upload limit |
| `start_added_torrents` | bool | Start new torrents immediately |
| `trash_original_torrent_files` | bool | Delete `.torrent` file after add |
| `utp_enabled` | bool | Deprecated, derived from `preferred_transports` |
| `script_torrent_added_enabled` | bool | Run added-script |
| `script_torrent_added_filename` | string | Added-script path |
| `script_torrent_done_enabled` | bool | Run done-script |
| `script_torrent_done_filename` | string | Done-script path |
| `script_torrent_done_seeding_enabled` | bool | Run seeding-done-script |
| `script_torrent_done_seeding_filename` | string | Seeding-done-script path |

## 5. Other request shapes

`torrent-add` (15 names handled): `filename` (path, magnet, or
`http(s)://` URL, fetched first), `magnet-link`, or `metainfo`
(base64) — one is required. Optional: `download_dir`, `paused`,
`peer_limit`, `bandwidth_priority`, `files_wanted` /
`files_unwanted` (index arrays), `priority_high` / `priority_low` /
`priority_normal` (index arrays), `labels`, `sequential_download`,
`sequential_download_from_piece`. Only upstream optional not handled:
`cookies`.

`torrent-set` (25 upstream keys + `ids`, plus `location`, `paused`,
`upload-slots`): `bandwidth_priority`, `group`, `labels`,
`files_wanted` / `files_unwanted`, `priority_high` /
`priority_low` / `priority_normal`, `peer_limit`, `download_limit` /
`download_limited`, `upload_limit` / `upload_limited`,
`honors_session_limits`, `seed_ratio_limit` / `seed_ratio_mode`,
`seed_idle_limit` / `seed_idle_mode`, `queue_position`,
`tracker_list` (tiered, blank line between tiers) or deprecated
`tracker_add` / `tracker_remove` / `tracker_replace`,
`sequential_download` / `sequential_download_from_piece`.
Empty index arrays mean "all files". The GUI also sends legacy
per-file maps `priority` / `wanted` (§ GUI coverage); both are
accepted, as is the legacy `tracker-replace` + `tracker-replace-new`
pair form.

`group_get` returns `group`: array of `{name,
speed_limit_down, speed_limit_down_enabled, speed_limit_up,
speed_limit_up_enabled, honors_session_limits}`. `group_set` takes
the same keys except it is a mutator keyed by `name`.

## 6. Hardest fields

1. **`queue_position`** (plus `status` 3/5): no libtorrent queue.
   Own download and seed queues, promotion on start, `start_now`
   bypass, demotion on stop, stalled-torrent handling, and
   persistence across restarts.
2. **`tracker_stats`** (29 fields): `handle::trackers()`
   (`announce_entry`, 2.0.16 has no `get_tracker_info()`) plus the
   alert-log `TrackerTimes` must be mapped onto announce/scrape state
   enums, last/next times, and `-1`-unknown counts; scrape vs
   announce timing differs per tracker.
3. **`peers` / `peers_from`**: `peer_info` lacks Transmission's
   `flag_str` (synthesise), `supports_holepunch`, and source
   accounting for `from_cache` / `from_ltep` / `from_holepunch`.
4. **`seed_ratio_limit` / `seed_idle_limit` enforcement** (with
   `seed_ratio_mode` / `seed_idle_mode` 0/1/2): libtorrent has no
   per-torrent ratio or idle limit. Own sweep over
   `all_time_upload / all_time_download` and last-activity times,
   deciding session vs global vs per-torrent precedence.
5. **`metadata_percent_complete`**: magnets only. libtorrent reports
   metadata as present/absent, so the fraction is binary (`0.0` /
   `1.0`) unless estimated from partial-metadata alerts.

Not hard, despite looking so: `upload_ratio` is just
`all_time_upload / all_time_download` (cumulative — use `all_time_*`,
not current-session totals); `labels` and `peer_limit` are own-state
plus `set_max_connections()`; `availability` is
`piece_availability()` with `-1` overlaid for owned pieces.

## Implementation notes

- Persist own state (ids, queue order, labels, per-torrent limits,
  ratios, idle modes, dates, cumulative seconds, downloaded/uploaded
  guards) in the resume file alongside libtorrent resume data;
  `id` may restart from 1, hashes stay stable.
- `status` is derived, never stored: paused + state + queue.
- `format:"table"` returns a header row of field names, then one
  array per torrent; silently drop unknown fields, as upstream.
- Keep the legacy dialect: it is what the GUI sends, and the server
  already accepts both. Decide per-field, not per-method, when a
  value is only available in one dialect (`seeders`/`leechers` are
  top-level extras from connected-peer counts, §2).
