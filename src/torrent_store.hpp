#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <libtorrent/sha1_hash.hpp>
#include <libtorrent/torrent_handle.hpp>

#include "engine.hpp"
#include "settings.hpp"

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
    int queue_position = 0; // 0 = not queued (queue policy is a later milestone)
};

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
// set_settings() only affects torrents added afterwards; it does not
// re-apply session-wide settings (Engine::apply_settings() does
// that) nor retroactively change existing per-torrent limits.
class TorrentStore
{
public:
    TorrentStore(Engine& engine, Settings const& settings);
    void set_settings(Settings const& settings);
    std::optional<int> add_metainfo(std::vector<char> const& metainfo, bool paused,
                                    std::optional<std::filesystem::path> save_path);
    std::optional<int> add_magnet(std::string const& magnet_uri, bool paused,
                                  std::optional<std::filesystem::path> save_path);
    std::optional<int> add_file(std::filesystem::path const& torrent_file, bool paused,
                                std::optional<std::filesystem::path> save_path);
    std::vector<TorrentMeta> metas() const;              // copies, sorted by id
    std::optional<TorrentMeta> meta(int id) const;
    std::optional<libtorrent::torrent_handle> handle(int id) const;
    std::vector<libtorrent::torrent_handle> all_handles() const;
    void start(std::vector<int> const& ids);
    void pause(std::vector<int> const& ids);
    void remove(std::vector<int> const& ids, bool delete_files);
    void verify(std::vector<int> const& ids);
    void set_download_dir(int id, std::filesystem::path const& path);
    void set_peer_limit(int id, int limit);
    void set_upload_slots(int id, int slots);
    void set_rate_limits(int id, std::optional<int> download_kibs, bool download_enabled,
                         std::optional<int> upload_kibs, bool upload_enabled);
    void set_labels(int id, std::vector<std::string> const& labels);
    void set_paused(int id, bool paused);
private:
    Engine& engine_;
    Settings settings_;
    mutable std::mutex mutex_;
    int next_id_ = 1;
    std::map<int, TorrentMeta> metas_;
};
