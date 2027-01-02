#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <libtorrent/address.hpp>
#include <libtorrent/alert_types.hpp>
#include <libtorrent/bdecode.hpp>
#include <libtorrent/sha1_hash.hpp>
#include <libtorrent/torrent_handle.hpp>

#include "engine.hpp"
#include "settings.hpp"

namespace libtorrent
{
struct alert;
} // namespace libtorrent

// TorrentMeta is the registry-side view of one torrent: everything a
// caller needs without querying libtorrent. It is a snapshot copy;
// live state (progress, status, peers, ...) comes from the
// torrent_handle returned by TorrentStore::handle() / all_handles().
struct TorrentMeta
{
    int id = 0;
    libtorrent::sha1_hash info_hash{};
    bool has_info_hash = false; // false only for a magnet whose xt could not be parsed
    std::string name; // from torrent_info / magnet dn=, else empty until metadata
    std::filesystem::path download_dir;
    std::vector<std::string> labels;
    std::int64_t added_date = 0; // epoch seconds
    int queue_position = 0; // index in the torrent's current queue, 0 if not queued
    bool queued = false; // in a queue and past its active slot (position >= queue size, queue enabled)
    // Own state (M3): libtorrent has no equivalent for most of these.
    int bandwidth_priority = 0; // -1 low, 0 normal, 1 high; applied as 0/128/255 via set_priority (ABI 1)
    bool honors_session_limits = true;
    double seed_ratio_limit = -1.0; // -1 = unset (mode 0/1 falls back to the session default)
    int seed_ratio_mode = 0; // 0 session, 1 global, 2 per-torrent, 3 unlimited
    int seed_idle_limit = -1; // minutes, -1 = unset
    int seed_idle_mode = 0; // 0 session, 1 global, 2 per-torrent, 3 unlimited
    std::string group;
    bool sequential_download = false;
    int download_limit = -1; // KiB/s, -1 = unlimited
    bool download_limited = false;
    bool has_download_limit = false;
    int upload_limit = -1; // KiB/s, -1 = unlimited
    bool upload_limited = false;
    bool has_upload_limit = false;
    int peer_limit = 0; // as reported by the handle when unset
    bool has_peer_limit = false;
    // M8 state.
    std::int64_t corrupt_ever = 0; // hash_failed_alert count, persisted in torrents.json
    std::int64_t edit_date = 0; // last torrent-set / add time (epoch)
    std::int64_t start_date = 0; // last start time (epoch), 0 if never
    std::string source; // "magnet" / "metainfo" / "file", "" on restore
    std::filesystem::path torrent_file; // saved .torrent in resume_dir
    int sequential_download_from_piece = -1; // -1 = unset
};

// True when `addr` is a listen-socket address that cannot have a
// direct internet route: loopback, link-local, or IPv4 in
// 172.16.0.0/12 (bridge / docker range). Only sockets with an
// internet route produce a real tracker outcome; the others are
// per-interface noise (e.g. a "Network unreachable" connect error
// from a docker0 socket while a public socket got a reply). The
// unspecified address (0.0.0.0 / ::) is not local-only: it is kept
// real, as it should not occur as a concrete local_endpoint.
bool is_local_only_address(libtorrent::address const& addr);

// TorrentStore is a registry of torrents on top of Engine: it assigns
// stable ids, remembers per-torrent metadata (name, download dir,
// labels, added date) that libtorrent does not track, and funnels all
// add/start/pause/remove/... operations through the Engine's session.
//
// Ids are assigned monotonically from 1 and never reused. metas()
// returns copies sorted by id (std::map order).
//
// Save-path default: an explicit save_path always wins; otherwise
// settings.incomplete_dir when incomplete_dir_enabled (and non-empty),
// else settings.download_dir. Torrents added to incomplete_dir stay
// there for now -- moving them to download_dir on completion is a
// later milestone, so meta.download_dir reflects where files actually
// live.
//
// Thread safety: mutex_ guards metas_, settings_ and next_id_.
// Session/handle calls are made outside the lock where practical:
// handle(id) copies the meta under lock, then calls find_torrent()
// unlocked; setters look the handle up first, then update the meta
// under lock. A meta may therefore be briefly ahead of / behind the
// session (e.g. set_download_dir updates the meta as soon as
// move_storage() is issued, though libtorrent applies the move
// asynchronously).
//
// Pause/resume is deliberately simple: start()/pause()/set_paused()
// only call torrent_handle::resume()/pause() (no auto_managed
// juggling -- torrents are added without auto_managed so the queue
// cannot resurrect a paused torrent). New torrents are also added
// without auto_managed for the same reason.
//
// Queues (M3) are own order, not libtorrent's: start() appends to the
// end of the download queue (seed queue when the torrent is complete),
// pause() removes from both, start_now() moves to the front of the
// relevant queue, and queue_move_* reorder within whichever queue a
// torrent is in. A torrent is "queued" (status 3/5) when it sits in a
// queue past the active slot, i.e. position >= queue size while the
// corresponding queue is enabled; otherwise it is active. The M4
// sweep demotes stalled queued torrents to the end of their queue;
// refresh_queue_activation() pauses/resumes handles to match the
// slots, so promotion is real.
//
// set_settings() re-applies session-wide defaults to existing
// torrents too: peer/upload caps, sequential download, PEX, and
// default_trackers (Engine::apply_settings() handles the session
// settings_pack itself).
// Last announce/scrape activity per (torrent id, tracker URL),
// recorded from libtorrent alerts (announce_infohash has no
// last_* fields in 2.0.16). Epoch seconds, 0 = never seen.
struct TrackerTimes
{
    std::int64_t announce_last = 0;
    std::int64_t announce_start = 0;
    std::int64_t scrape_last = 0;
    std::int64_t scrape_start = 0;
    bool announce_succeeded = false;
    // Last announce outcome from the alerts ("Success" on
    // tracker_reply_alert, else the tracker_error_alert text);
    // "" = no outcome yet. announce_infohash's live message is
    // per-socket and may be a skipped-socket error after a success.
    std::string announce_result;
    // Error from a socket in the current announce round that has
    // not been superseded by a reply yet; flushed into
    // announce_last / announce_succeeded / announce_result when the
    // next announce round starts, cleared by a tracker_reply_alert.
    std::string announce_pending_result;
    std::int64_t announce_pending_time = 0;
    bool scrape_succeeded = false;
    bool announce_timed_out = false;
    bool scrape_timed_out = false;
    std::int64_t announce_peer_count = -1;
    std::int64_t scrape_peer_count = -1;
};

// Pure announce aggregation for TrackerTimes (see on_store_alert):
// a new round flushes a pending error, a reply supersedes it, and
// an error only pends until then. `now` is epoch seconds.
void apply_announce_start(TrackerTimes& t, std::int64_t now);
void apply_announce_reply(TrackerTimes& t, std::int64_t now, std::int64_t peers);
void apply_announce_error(TrackerTimes& t, std::int64_t now, std::string const& result);

// Lifetime base for session-stats: the totals folded in from all
// previous sessions (loaded from stats.json in the resume dir).
// cumulative_stats = current session totals + this base.
struct StatsBase
{
    std::int64_t uploaded_bytes = 0;
    std::int64_t downloaded_bytes = 0;
    std::int64_t files_added = 0;
    std::int64_t seconds_active = 0;
    std::int64_t session_count = 0;
};

// A bandwidth group (group-get / group-set). Limits are KiB/s;
// -1 = unset (no limit applied for that direction).
struct BandwidthGroup
{
    std::string name;
    int speed_limit_down = -1;
    bool speed_limit_down_enabled = false;
    int speed_limit_up = -1;
    bool speed_limit_up_enabled = false;
    bool honors_session_limits = true;
};

// Result of an add: `id` is the new (or, when duplicate, the
// existing) torrent's id; `duplicate` marks the latter. `id` is
// nullopt only when nothing was added and nothing matched.
struct AddOutcome
{
    std::optional<int> id;
    bool duplicate = false;
};

class TorrentStore
{
public:
    // resume_dir (typically <config_dir>/resume) holds libtorrent
    // *.resume files plus this store's own torrents.json sidecar.
    // Empty disables persistence (restore/save are no-ops).
    TorrentStore(Engine& engine, Settings const& settings,
                 std::filesystem::path resume_dir = {});
    ~TorrentStore();
    // Stop the sweep thread (idempotent). Call before Engine::stop():
    // the sweep touches session handles, so it must not run while
    // engine.stop() pauses / resets the session.
    void stop_sweep();
    TorrentStore(TorrentStore const&) = delete;
    TorrentStore& operator=(TorrentStore const&) = delete;
    void set_settings(Settings const& settings);
    // Copy of the stored settings. Lets a caller pick up a value
    // set_settings()/the constructor discovered (announce_ip) that
    // was not in the Settings it passed in.
    Settings settings() const;
    AddOutcome add_metainfo(std::vector<char> const& metainfo, bool paused,
                            std::optional<std::filesystem::path> save_path);
    AddOutcome add_magnet(std::string const& magnet_uri, bool paused,
                           std::optional<std::filesystem::path> save_path);
    AddOutcome add_file(std::filesystem::path const& torrent_file, bool paused,
                        std::optional<std::filesystem::path> save_path);
    std::vector<TorrentMeta> metas() const;              // copies, sorted by id
    std::optional<TorrentMeta> meta(int id) const;
    std::optional<libtorrent::torrent_handle> handle(int id) const;
    std::vector<libtorrent::torrent_handle> all_handles() const;
    void start(std::vector<int> const& ids);
    void pause(std::vector<int> const& ids);
    void remove(std::vector<int> const& ids, bool delete_files);
    // Hash strings (uppercase hex) of torrents removed since the last
    // call, most recent first; drains the list. Feeds torrent-get with
    // ids="recently-active" ("removed"); "all" does not drain it.
    std::vector<std::string> take_removed();
    void verify(std::vector<int> const& ids);
    void set_download_dir(int id, std::filesystem::path const& path);
    void set_peer_limit(int id, int limit);
    void set_upload_slots(int id, int slots);
    void set_rate_limits(int id, std::optional<int> download_kibs, bool download_enabled,
                         std::optional<int> upload_kibs, bool upload_enabled);
    void set_labels(int id, std::vector<std::string> const& labels);
    void set_paused(int id, bool paused);
    // M3: own state setters (see TorrentMeta).
    void set_bandwidth_priority(int id, int priority);
    void set_honors_session_limits(int id, bool honors);
    void set_seed_ratio(int id, double limit, int mode);
    void set_seed_idle(int id, int limit_minutes, int mode);
    void set_group(int id, std::string const& group);
    void set_sequential_download(int id, bool enabled);
    // Sequential download starting at `piece` (-1 = unset). Stored and
    // reported; when sequential download is enabled and `piece` >= 0,
    // piece deadlines are set from `piece` onward (1000 ms apart) so
    // the starting piece is prioritized first. When sequential is off
    // or `piece` is -1, piece deadlines are cleared.
    void set_sequential_download_from_piece(int id, int piece);
    // Moves a torrent to `position` (clamped) within its own queue.
    void queue_move_to(int id, int position);
    // Bandwidth groups (group-get / group-set). `groups()` returns
    // all groups, or only those named (single name, or the array).
    // group_set() upserts and applies the limits to member torrents
    // (those honouring session limits); persisted in groups.json.
    std::vector<BandwidthGroup> groups(std::vector<std::string> const& names) const;
    void group_set(BandwidthGroup const& group);
    void refresh_alt_speed();
    void set_download_limit(int id, int kibs, bool enabled);
    void set_download_limited(int id, bool enabled);
    void set_upload_limit(int id, int kibs, bool enabled);
    void set_upload_limited(int id, bool enabled);
    // File priorities. `indices` empty means all files. Priorities use
    // Transmission values: -1 low, 0 normal, 1 high.
    void set_file_priority(int id, std::vector<int> const& indices, int priority);
    void set_files_wanted(int id, std::vector<int> const& indices, bool wanted);
    // Trackers. tracker_list is tiered text (blank line between tiers);
    // tracker_add/remove/replace operate on a single URL.
    void set_tracker_list(int id, std::string const& tiered);
    void tracker_add(int id, std::string const& url);
    void tracker_remove(int id, std::string const& url);
    void tracker_replace(int id, std::string const& old_url, std::string const& new_url);
    // Queues (own download/seed order; see the header comment).
    void start_now(std::vector<int> const& ids);
    void queue_move_top(std::vector<int> const& ids);
    void queue_move_up(std::vector<int> const& ids);
    void queue_move_down(std::vector<int> const& ids);
    void queue_move_bottom(std::vector<int> const& ids);
    int queue_position(int id) const;
    bool queue_is_queued(int id) const;
    void reannounce(std::vector<int> const& ids);
    // Exactly one id. Finds the file by `path` (relative file_path,
    // falling back to a unique basename match) and renames it to
    // `name`. Returns false when no handle/metadata or no such file.
    bool rename_path(int id, std::string const& path, std::string const& name);
    std::int64_t files_added() const;
    std::int64_t seconds_active() const;
    // M4: one pass over all torrents -- pauses seeding torrents whose
    // effective seed ratio / idle time hit their limit, and demotes
    // stalled queued torrents to the end of their queue. `now` is
    // injectable for tests; the sweep thread calls it every 15 s.
    void enforce_limits(
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    // Asks libtorrent for every handle's resume data, waits (bounded)
    // for the alerts, and writes the torrents.json sidecar. No-op
    // without a resume_dir.
    void save_resume_all();
    // Re-adds torrents from *.resume + torrents.json sidecar, restoring
    // own state and paused/queue state. No-op without a resume_dir.
    // Call after engine.start(). Also reads legacy Transmission
    // resume files (destination/files/progress format) next to
    // torrents/*.torrent, so a fresh lt config adopts an existing
    // ~/.config/transmission-daemon without an import pass.
    void restore_resume();
    // One legacy Transmission-format .resume (progress bitfields,
    // dnd/priority, limits, ratio/idle, paused, destination).
    // Returns false when unusable (no .torrent, bad metainfo).
    bool restore_transmission_resume(libtorrent::bdecode_node const& root,
                                     std::filesystem::path const& resume_path,
                                     bool probe_now);
    // Second restore pass: the .part probe deferred from
    // restore_transmission_resume(probe_now=false), applied to the
    // already-added handles so the list loads first.
    void run_pending_probes();
    // .part probe (stat incomplete files only); mutates
    // params.renamed_files. Returns true when it ran.
    bool apply_part_probe(libtorrent::torrent_info const& ti,
                          libtorrent::add_torrent_params& params,
                          std::string const& destination);
    // Blocklist: parse a Transmission blocklist text file, apply it
    // via session::set_ip_filter(), return the range count (0 on
    // error). update_blocklist() loads settings.blocklist_url
    // (file:// / plain path, or http:// / https:// GET with TLS
    // peer verification) and caches it as blocklist in the resume dir.
    std::size_t load_blocklist_file(std::filesystem::path const& path);
    bool update_blocklist(Settings const& settings);
    std::size_t blocklist_size() const;
    std::int64_t blocklist_updated() const;
    // GET an http:// or https:// URL and return the response body
    // (nullopt on any failure: DNS, connect, TLS, non-2xx). `ca_file`,
    // when given, is an extra PEM of trusted CA certs (used by tests
    // with a self-signed local server).
    std::optional<std::string> fetch_url(std::string const& url,
                                         std::string const& ca_file = {});
    // Persisted session-stats base (see StatsBase). save_stats()
    // writes base + current session totals to stats.json in the
    // resume dir; the in-memory base stays the load-time one, so
    // repeated saves in one session do not double-count.
    StatsBase stats_base() const;
    void save_stats();
    // Snapshot of per-tracker announce/scrape times (see TrackerTimes).
    std::map<std::pair<int, std::string>, TrackerTimes> tracker_times() const;
    // Seconds since the last observed download/upload activity for
    // `id` (the sweep's last_activity_ baseline); nullopt when the
    // sweep has not seen activity for it yet.
    std::optional<std::int64_t> idle_seconds_since_activity(int id) const;
    // Scrape torrents at most once per 1800 s: running torrents
    // unconditionally, paused ones only when
    // scrape-paused-torrents-enabled is set. libtorrent auto-scrapes
    // only auto_managed torrents, and this store clears that flag, so
    // the 15 s sweep drives it explicitly. `now` is steady_clock so
    // tests can drive the interval; the sweep passes the real clock.
    void scrape_all_torrents(std::chrono::steady_clock::time_point now);
    // Resumes queued torrents inside the active slots (first
    // download-queue-size / seed-queue-size, or all when the queue
    // is disabled) and pauses the rest. Called after every queue
    // mutation so promotion is real, not just a reported position.
    void refresh_queue_activation();
    // One torrent's share of start(): resume + enqueue, without the
    // queue-wide refresh. Restore uses it per torrent and refreshes
    // once at the end; start() loops it and refreshes once too.
    void start_one(int id);
private:
    void sweep_loop();
    void on_store_alert(libtorrent::alert const* alert);
    // announce-ip discovery: when announce_ip_enabled and announce_ip
    // is empty, fetch the public IP from ip_endpoints_ipv4 (falling
    // back to ip_endpoints_ipv6) and adopt the first response that
    // looks like an IP literal. The fetch runs outside mutex_ (network
    // I/O); on a hit the stored copy is re-locked, updated and
    // re-applied via engine_.apply_settings(). A failed/invalid fetch
    // leaves announce_ip empty. Called from the constructor and from
    // set_settings(), so turning the flag on (or clearing announce-ip)
    // via session-set re-fetches instead of waiting for a restart.
    void discover_announce_ip();
    // rename-partial-files (settings.rename_partial_files, default
    // true): libtorrent 2.0.16 has no incomplete_files_ext, so
    // TorrentStore emulates Transmission's ".part" suffix itself.
    // mark_partial_files() appends ".part" to every incomplete file
    // (called on pause); clear_partial_files() strips ".part" from
    // files at 100% progress (called on start/resume);
    // clear_partial_file() strips it from one file that just
    // completed (file_completed_alert). All no-ops when the setting
    // is off; rename failures are ignored (rename_file is async).
    bool rename_partial_files_enabled() const;
    void mark_partial_files(libtorrent::torrent_handle const& handle);
    void clear_partial_files(libtorrent::torrent_handle const& handle);
    void clear_partial_file(libtorrent::torrent_handle const& handle,
                            libtorrent::file_index_t index);
    // Writes one resume file in the upstream Transmission format.
    void write_transmission_resume(libtorrent::save_resume_data_alert const& rd);
    void write_torrents_json(std::vector<TorrentMeta> const& snapshot);
    void load_stats();
    // Stamps meta.edit_date with the current epoch (caller may or
    // may not hold mutex_ -- this one takes it).
    void record_edit(int id);
    void load_groups();
    void save_groups();
    // Applies the effective limits to one torrent's handle:
    // enabled individual limit, then enabled group limit, else
    // unlimited (session limits apply on top). Called from every
    // limit / group mutation so the handle never goes stale.
    void apply_effective_limits(int id);
    // True when the alt-speed schedule covers the current local
    // time/day (see refresh_alt_speed).
    bool alt_schedule_active(Settings const& settings, std::time_t now) const;
    // Runs a script_torrent_* script with TR_TORRENT_* env vars.
    void run_script(std::filesystem::path const& script, int id);
    std::filesystem::path resume_dir_;
    std::thread sweep_thread_;
    std::atomic<bool> sweep_running_{false};
    // Last observed activity (download/upload rate > 0) per id.
    std::map<int, std::chrono::steady_clock::time_point> last_activity_;
    // Last scrape_all_torrents() request per id (steady_clock).
    std::map<int, std::chrono::steady_clock::time_point> last_scrape_request_;
    std::size_t blocklist_count_ = 0;
    std::int64_t blocklist_updated_ = 0;
    std::atomic<int> pending_resumes_{0};
    // Ids whose post-completion recheck (torrent_complete_verify_enabled)
    // is pending: inserted before force_recheck() on
    // torrent_finished_alert, erased when the recheck finishes and the
    // alert fires again, so the second finish does not recheck again.
    // Guarded by mutex_.
    std::unordered_set<int> complete_recheck_pending_;
    // Ids verify() unpaused so their check can run (libtorrent
    // only hashes unpaused torrents); re-paused on
    // torrent_checked_alert. Guarded by mutex_.
    std::unordered_set<int> verify_repause_;
    std::map<std::pair<int, std::string>, TrackerTimes> tracker_times_;
    // Legacy torrents whose .part probe was deferred to
    // run_pending_probes() (hash, destination, resume file).
    struct PendingProbe
    {
        libtorrent::sha1_hash hash;
        std::string destination;
        std::filesystem::path resume_path;
    };
    std::vector<PendingProbe> pending_probes_;
    // Ids added paused because their .part probe is deferred;
    // started by restore_resume() after run_pending_probes().
    // Guarded by mutex_.
    std::set<int> deferred_starts_;
    // Ids currently paused by the check cap (not by the user or
    // the queues): only these may the cap resume. Guarded by
    // mutex_.
    std::unordered_set<int> cap_paused_;
    // Queue helpers; caller holds mutex_ unless noted.
    void enqueue_locked(int id, bool seed_queue);
    void dequeue_locked(int id);
    void move_to_front_locked(int id, bool seed_queue);
    void move_to_end_locked(int id, bool seed_queue);
    // Id of the registered torrent with this info hash, if any.
    std::optional<int> existing_id_for_hash(libtorrent::sha1_hash const& hash) const;
    // Whether the handle's torrent is complete/seeding (seed queue
    // vs download queue decision for start/start_now).
    static bool handle_is_seeding(libtorrent::torrent_handle const& found);
    void refresh_queue_state_locked() const;
    Engine& engine_;
    Settings settings_;
    mutable std::mutex mutex_;
    int next_id_ = 1;
    mutable std::map<int, TorrentMeta> metas_;
    // Hash strings of removed torrents, most recent first, capped at 32.
    std::vector<std::string> removed_;
    std::vector<int> download_queue_; // ids in order, front first
    std::vector<int> seed_queue_;
    // Writes download_queue_ / seed_queue_ to queue.json next to the
    // resume dir (upstream layout), so order survives a restart.
    void save_queue();
    std::int64_t files_added_ = 0;
    StatsBase stats_base_{};
    std::map<std::string, BandwidthGroup> groups_;
    bool alt_active_ = false; // last alt-speed state applied to the session
    std::chrono::steady_clock::time_point start_time_{};
};
