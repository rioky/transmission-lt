#pragma once

#include <ctime>
#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <libtorrent/announce_entry.hpp>
#include <libtorrent/download_priority.hpp>
#include <libtorrent/session_status.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/torrent_info.hpp>

#include "settings.hpp"
#include "torrent_store.hpp"

// torrent-get / session-get field mapping (docs/rpc-parity.md §2-3).
//
// torrent_get_json() builds one torrent object from a live
// libtorrent::torrent_handle (status() / limits / peer info) plus the
// server-side state in TorrentMeta. session_get_json() maps Settings
// plus a libtorrent::session_status snapshot onto the session-get
// fields (its signature has no `fields` list, so it always returns
// every implemented field). torrent_get_json() takes a `fields` list;
// an empty list returns every implemented field, unknown names are
// ignored. When `fields` is non-empty, each requested name is emitted
// verbatim (so callers may use the snake_case, hyphenated or
// camelCase spelling of a field); when it is empty, each field is
// emitted under all three spellings plus the extra aliases listed
// below.
//
// Requires the default libtorrent ABI (TORRENT_ABI_VERSION == 1, i.e.
// TORRENT_NO_DEPRECATE not defined): torrent_status::flags /
// session_status only exist there in 2.0.16.
//
// Units: per-torrent and session speeds in torrent-get / session-get
// are KiB/s where Transmission uses KiB/s (limits) and bytes/s where
// it uses bytes/s (rates); session download_speed / upload_speed are
// bytes/s from session_status. `fields` handling and the per-field
// exact / approximate / omitted notes are in the .cpp and below.
//
// TorrentMeta is defined in torrent_store.hpp (included above):
//   int id;                                  // own sequential id
//   libtorrent::sha1_hash info_hash;         // get_best(): v1, or
//                                             // truncated v2
//   bool has_info_hash;                      // info_hash is valid
//   std::string name;                        // fallback name when
//                                             // status() has none
//   std::filesystem::path download_dir;      // fallback download
//                                             // dir (empty = use
//                                             // status.save_path)
//   std::vector<std::string> labels;
//   std::int64_t added_date;                 // unix seconds,
//                                             // 0 = unknown (then
//                                             // status.added_time)
//   int queue_position;                       // index in the store's
//                                             // download/seed queue,
//                                             // 0 = not queued
//   bool queued;                              // past the active slot
//   bandwidth_priority, honors_session_limits, seed_ratio_*,
//   seed_idle_*, group, sequential_download, download/upload limits
//   (+ enabled, + has_*), peer_limit (+ has_peer_limit), corrupt_ever
// Meta state wins over handle/status for limits, peer_limit and the
// own-state fields; the rest comes from the handle / status.

// One torrent object for torrent-get. `handle` is queried via
// status() (default flags: includes name, save_path, torrent_file,
// pieces and last_seen_complete); the handle getters for limits /
// peer info / piece availability are only called when the matching
// field is requested (or `fields` is empty). An invalid handle or a
// throwing status() falls back to `meta` and zero values.
//
// The trailing parameters feed `eta_idle` and `is_stalled` and keep
// the existing callers working when omitted: `settings` supplies the
// session idle limit for modes 0 (session, only when
// idle_seeding_limit_enabled) and 1 (global, enable ignored); with
// nullptr only the per-torrent mode 2 limit (meta.seed_idle_limit)
// resolves, so modes 0/1 report -1. `settings` also gates
// `is_stalled` on queue_stalled_minutes when queue_stalled_enabled
// (no settings / disabled keeps the rates-only rule). `last_activity`
// is the last observed download/upload activity in epoch seconds
// (TorrentStore's last_activity_ sweep); 0 means unknown, in which
// case meta.start_date is the eta_idle baseline and -1 is reported
// when that is unknown too, and `is_stalled` reports false under the
// queue_stalled gate.
//
// Implemented (primary snake_case names; hyphenated / camelCase
// spellings are accepted as aliases):
//   id, name, info_hash (alias hash_string), download_dir,
//   total_size, percent_done, percent_complete, status, error,
//   error_string, rate_download, rate_upload, uploaded_ever,
//   downloaded_ever, upload_ratio, total_uploaded, total_downloaded,
//   seeders, leechers, peers_connected, peer_limit,
//   max_connected_peers, queue_position, labels, added_date (alias
//   time_added), activity_date, last_announce_time,
//   next_announce_time, left_until_done, eta, availability,
//   upload_limit, upload_limited (alias upload_limit_enabled),
//   download_limit, download_limited (alias download_limit_enabled),
//   metadata_percent_complete, is_finished, is_stalled, is_private,
//   piece_count, piece_size, have_valid, comment, creator,
//   date_created, corrupt_ever, bandwidth_priority, group,
//   seed_ratio_limit/mode, seed_idle_limit/mode, announce_response,
//   recheck_progress, size_when_done, desired_available,
//   peers_sending_to_us, peers_getting_from_us, seconds_downloading,
//   seconds_seeding, done_date, honors_session_limits,
//   sequential_download, sequential_download_from_piece, peers,
//   trackers, tracker_stats, tracker_list, files, file_stats,
//   file_count, priorities, wanted, bytes_completed, peers_from,
//   webseeds, webseeds_ex, webseeds_sending_to_us, magnet_link,
//   manual_announce_time, edit_date, start_date, source, torrent_file,
//   pieces, have_unchecked, eta_idle, primary_mime_type. All 81
//   upstream fields (see docs/rpc-parity.md).
// Nested objects are built from handle.trackers() (2.0.16 has no
// get_tracker_info()), get_peer_info(), file_progress() and
// get_file_priorities(); see rpc_fields.cpp notes.
// `status` mapping: 0 stopped, 1 check wait, 2 checking,
// 3 download wait, 4 downloading, 5 seed wait, 6 seeding (derived
// from state + paused / auto_managed flags + is_seeding).
nlohmann::json torrent_get_json(
    libtorrent::torrent_handle const& handle, TorrentMeta const& meta,
    std::vector<std::string> const& fields,
    std::map<std::pair<int, std::string>, TrackerTimes> const* tracker_times = nullptr,
    Settings const* settings = nullptr, std::time_t last_activity = 0);

// One session object for session-get, from Settings plus a
// session_status snapshot (for download_speed / upload_speed) and
// the caller's torrent count. Implemented (primary hyphenated
// names; snake_case / camelCase accepted as aliases):
//   version, rpc-version (19), rpc-version-minimum (14, aliases
//   minimum-rpc-version / min-rpc-version), rpc-version-semver
//   ("6.1.0"), download-dir, peer-port, dht-enabled, utp-enabled
//   (effective: flag && preferred_transports), tcp-enabled
//   (effective, same), encryption, speed-limit-down/up (+enabled),
//   seed-ratio-limit/limited, peer-limit-global/per-torrent,
//   cache-size-mib (alias cache-size-mb), queue sizes / enabled,
//   preallocation, preferred-transports, proxy-url (null when
//   unset), rpc-enabled, rpc-port, rpc-url, rpc-whitelist (+enabled),
//   rpc-authentication-required, rpc-username, rpc-host-whitelist
//   (+enabled), rpc-bind-address, anti-brute-force-enabled /
//   threshold, alt-speed-* (7), download-queue-enabled,
//   seed-queue-enabled, incomplete-dir (+enabled), lpd-enabled,
//   pex-enabled, port-forwarding-enabled, blocklist-enabled /
//   blocklist-size (count passed in) / blocklist-url,
//   message-level, umask, idle-seeding-limit (+enabled),
//   rename-partial-files, reqq, sequential-download,
//   start-added-torrents, trash-original-torrent-files,
//   default-trackers, script-*-enabled / filename (6),
//   download-speed, upload-speed (bytes/s from session_status),
//   active-torrent-count (aliases torrent-count / torrent_count;
//   the count passed in -- no active/paused split in the signature).
// `fields` filters the output (empty = all implemented fields, under
// every spelling, via emit()). `torrent_count` is the active
// (non-paused) torrent count. `session_id` / `config_dir` feed the
// getter-only fields of the same names. download-dir-free-space is
// statvfs'd from settings.download_dir; units is a constant object.
nlohmann::json session_get_json(
    Settings const& settings, libtorrent::session_status const& status,
    std::vector<std::string> const& fields, std::size_t torrent_count,
    std::size_t blocklist_size = 0, std::string const& session_id = {},
    std::filesystem::path const& config_dir = {});
