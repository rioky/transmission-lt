#include "torrent_store.hpp"

#include <cctype>
#include <chrono>
#include <fstream>
#include <limits>
#include <memory>
#include <utility>

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/announce_entry.hpp>
#include <libtorrent/config.hpp>
#include <libtorrent/download_priority.hpp>
#include <libtorrent/error_code.hpp>
#include <libtorrent/file_storage.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/storage_defs.hpp>
#include <libtorrent/torrent_flags.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/torrent_status.hpp>

#include "settings_map.hpp"

namespace lt = ::libtorrent;

namespace
{

std::int64_t now_epoch_seconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

int clamp_to_int(std::int64_t value)
{
    return static_cast<int>(std::clamp<std::int64_t>(
        value, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
}

int clamp_to_int(std::uint32_t value)
{
    return clamp_to_int(static_cast<std::int64_t>(value));
}

// Default save path (see the decision documented in torrent_store.hpp):
// an explicit save_path wins; otherwise incomplete_dir when
// incomplete_dir_enabled and non-empty, else download_dir.
std::filesystem::path resolve_save_path(
    Settings const& settings, std::optional<std::filesystem::path> const& save_path)
{
    if (save_path.has_value())
    {
        return *save_path;
    }
    if (settings.incomplete_dir_enabled && !settings.incomplete_dir.empty())
    {
        return settings.incomplete_dir;
    }
    return settings.download_dir;
}

// Fills the fields every add shares: save_path, preallocation mode,
// per-torrent peer/upload caps, and the paused / sequential_download
// flags. The existing params.flags are adjusted rather than replaced
// so flags set by parse_magnet_uri() (e.g. i2p_torrent) survive.
//
// auto_managed is cleared: start/pause are driven explicitly by
// TorrentStore (see the header), so libtorrent's queue must not
// resurrect a paused torrent. duplicate_is_error is cleared so a
// race with an existing torrent returns the existing handle instead
// of failing the add.
void apply_common_params(lt::add_torrent_params& params, Settings const& settings,
                         bool paused, std::filesystem::path const& save_path)
{
    params.save_path = save_path.string();
    params.storage_mode = should_allocate_all_files(settings)
        ? lt::storage_mode_allocate
        : lt::storage_mode_sparse;
    params.max_connections = clamp_to_int(settings.peer_limit_per_torrent);
    params.max_uploads = clamp_to_int(settings.upload_slots_per_torrent);

    params.flags &= ~lt::torrent_flags::paused;
    if (paused)
    {
        params.flags |= lt::torrent_flags::paused;
    }
    params.flags &= ~lt::torrent_flags::auto_managed;
    params.flags &= ~lt::torrent_flags::duplicate_is_error;
    params.flags &= ~lt::torrent_flags::sequential_download;
    if (settings.sequential_download)
    {
        params.flags |= lt::torrent_flags::sequential_download;
    }
}

// KiB/s -> bytes/s for torrent_handle::set_*_limit(). A disabled or
// missing limit is -1, libtorrent's "unlimited" convention (0 would
// be a zero rate, i.e. effectively stopped). Negative KiB/s values
// are treated as unlimited too.
int kibs_to_bps(std::optional<int> kibs, bool enabled)
{
    if (!enabled || !kibs.has_value() || *kibs < 0)
    {
        return -1;
    }
    return clamp_to_int(static_cast<std::int64_t>(*kibs) * 1024);
}

std::string trim_copy(std::string value)
{
    auto const is_space = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!value.empty() && is_space(static_cast<unsigned char>(value.front())))
    {
        value.erase(value.begin());
    }
    while (!value.empty() && is_space(static_cast<unsigned char>(value.back())))
    {
        value.pop_back();
    }
    return value;
}

// Tiered tracker text -> announce_entries: blank lines separate
// tiers, non-blank lines in order belong to the current tier.
std::vector<lt::announce_entry> parse_tracker_list(std::string const& tiered)
{
    std::vector<lt::announce_entry> out;
    int tier = 0;
    std::size_t pos = 0;
    while (pos <= tiered.size())
    {
        std::size_t const eol = tiered.find('\n', pos);
        std::string line = trim_copy(tiered.substr(
            pos, eol == std::string::npos ? std::string::npos : eol - pos));
        if (line.empty())
        {
            ++tier;
        }
        else
        {
            lt::announce_entry entry(line);
            entry.tier = static_cast<std::uint8_t>(tier);
            out.push_back(std::move(entry));
        }
        if (eol == std::string::npos)
        {
            break;
        }
        pos = eol + 1;
    }
    return out;
}

bool tracker_urls_equal(std::string const& a, std::string const& b)
{
    // Compare case-insensitively for the scheme/host part only by a
    // full lower-case compare: tracker URLs differ only in case
    // insensitively in practice, and exact paths are preserved.
    std::string la = a;
    std::string lb = b;
    for (auto& c : la) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (auto& c : lb) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return la == lb;
}

lt::download_priority_t transmission_to_libtorrent_priority(int priority)
{
    if (priority < 0) return lt::low_priority; // -1 low
    if (priority > 0) return lt::top_priority; // 1 high
    return lt::default_priority; // 0 normal
}

} // namespace

TorrentStore::TorrentStore(Engine& engine, Settings const& settings)
    : engine_(engine)
    , settings_(settings)
    , start_time_(std::chrono::steady_clock::now())
{
}

void TorrentStore::set_settings(Settings const& settings)
{
    std::lock_guard<std::mutex> lock(mutex_);
    settings_ = settings;
}

std::optional<int> TorrentStore::existing_id_for_hash(libtorrent::sha1_hash const& hash) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto const& entry : metas_)
    {
        if (entry.second.has_info_hash && entry.second.info_hash == hash)
        {
            return entry.first;
        }
    }
    return std::nullopt;
}

AddOutcome TorrentStore::add_metainfo(std::vector<char> const& metainfo, bool paused,
                                     std::optional<std::filesystem::path> save_path)
{
    if (metainfo.empty() || metainfo.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    {
        return AddOutcome{};
    }

    // Parse first, before touching the session or reserving an id:
    // bad bytes must not consume an id or create a half-added meta.
    // The error_code overload never throws on malformed input.
    lt::error_code ec;
    lt::torrent_info ti(metainfo.data(), static_cast<int>(metainfo.size()), ec);
    if (ec || !ti.is_valid())
    {
        return AddOutcome{};
    }

    // info_hash() is info_hashes().get_best(): the v1 hash, or the
    // truncated (first 20 bytes of) v2 hash for v2-only torrents.
    // find_torrent(sha1_hash) works for both: the session indexes
    // torrents by that same sha1_hash.
    bool const has_info_hash = ti.info_hashes().has_v1() || ti.info_hashes().has_v2();
    lt::sha1_hash const info_hash = ti.info_hash();
    std::string const name = ti.name();

    Settings settings;
    std::filesystem::path resolved_save_path;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        settings = settings_;
        resolved_save_path = resolve_save_path(settings, save_path);
    }

    if (has_info_hash && engine_.session().find_torrent(info_hash).is_valid())
    {
        return AddOutcome{existing_id_for_hash(info_hash), true}; // duplicate
    }

    int id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        id = next_id_++;
    }

    lt::add_torrent_params params;
    params.ti = std::make_shared<lt::torrent_info>(ti); // torrent_info has no move ctor
    params.info_hashes = ti.info_hashes();
    apply_common_params(params, settings, paused, resolved_save_path);

    lt::error_code add_ec;
    auto const added = engine_.session().add_torrent(std::move(params), add_ec);
    if (add_ec || !added.is_valid())
    {
        return AddOutcome{};
    }

    TorrentMeta meta;
    meta.id = id;
    meta.info_hash = info_hash;
    meta.has_info_hash = has_info_hash;
    meta.name = name;
    meta.download_dir = resolved_save_path;
    meta.added_date = now_epoch_seconds();
    meta.queue_position = 0;
    bool const seed_queue = handle_is_seeding(added);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A concurrent add of the same torrent may have won the race
        // between the find_torrent() check above and add_torrent().
        if (has_info_hash)
        {
            for (auto const& entry : metas_)
            {
                if (entry.second.has_info_hash && entry.second.info_hash == info_hash)
                {
                    return AddOutcome{entry.first, true}; // already registered
                }
            }
        }
        metas_.emplace(id, std::move(meta));
        ++files_added_;
        if (!paused)
        {
            enqueue_locked(id, seed_queue);
        }
    }
    return AddOutcome{id, false};
}

AddOutcome TorrentStore::add_magnet(std::string const& magnet_uri, bool paused,
                                     std::optional<std::filesystem::path> save_path)
{
    // parse_magnet_uri() handles xt=urn:btih: in both hex (40 chars,
    // via aux::from_hex) and base32 (32 chars), plus urn:btmh: v2
    // hashes, and extracts dn= into params.name and tr= trackers.
    // It fills info_hashes, so no separate xt parsing is needed.
    lt::error_code ec;
    lt::add_torrent_params params = lt::parse_magnet_uri(magnet_uri, ec);
    if (ec && !params.info_hashes.has_v1() && !params.info_hashes.has_v2())
    {
        return AddOutcome{}; // e.g. missing or unparseable xt
    }

    bool const has_info_hash = params.info_hashes.has_v1() || params.info_hashes.has_v2();
    if (!has_info_hash)
    {
        return AddOutcome{};
    }
    lt::sha1_hash const info_hash = params.info_hashes.get_best();
    std::string const name = params.name; // dn=, empty if absent

    Settings settings;
    std::filesystem::path resolved_save_path;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        settings = settings_;
        resolved_save_path = resolve_save_path(settings, save_path);
    }

    if (engine_.session().find_torrent(info_hash).is_valid())
    {
        return AddOutcome{existing_id_for_hash(info_hash), true}; // duplicate
    }

    int id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        id = next_id_++;
    }

    apply_common_params(params, settings, paused, resolved_save_path);
#if TORRENT_ABI_VERSION == 1
    // ABI 1 still has the deprecated url field; the session re-parses
    // it into params (and clears it). Harmless when info_hashes are
    // already set, and keeps the magnet intact for resume data.
    params.url = magnet_uri; // the one expected deprecation warning
#endif

    lt::error_code add_ec;
    auto const added = engine_.session().add_torrent(std::move(params), add_ec);
    if (add_ec || !added.is_valid())
    {
        return AddOutcome{};
    }

    TorrentMeta meta;
    meta.id = id;
    meta.info_hash = info_hash;
    meta.has_info_hash = has_info_hash;
    meta.name = name;
    meta.download_dir = resolved_save_path;
    meta.added_date = now_epoch_seconds();
    meta.queue_position = 0;
    bool const seed_queue = handle_is_seeding(added);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto const& entry : metas_)
        {
            if (entry.second.has_info_hash && entry.second.info_hash == info_hash)
            {
                return AddOutcome{entry.first, true}; // concurrent add won the race
            }
        }
        metas_.emplace(id, std::move(meta));
        ++files_added_;
        if (!paused)
        {
            enqueue_locked(id, seed_queue);
        }
    }
    return AddOutcome{id, false};
}

AddOutcome TorrentStore::add_file(std::filesystem::path const& torrent_file, bool paused,
                                  std::optional<std::filesystem::path> save_path)
{
    std::error_code ec;
    auto const size = std::filesystem::file_size(torrent_file, ec);
    if (ec || size == 0
        || size > static_cast<std::uintmax_t>(std::numeric_limits<int>::max()))
    {
        return AddOutcome{};
    }

    std::ifstream in(torrent_file, std::ios::binary);
    if (!in)
    {
        return AddOutcome{};
    }
    std::vector<char> metainfo(static_cast<std::size_t>(size));
    in.read(metainfo.data(), static_cast<std::streamsize>(size));
    if (in.gcount() != static_cast<std::streamsize>(size))
    {
        return AddOutcome{};
    }
    return add_metainfo(metainfo, paused, save_path);
}

std::vector<TorrentMeta> TorrentStore::metas() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    refresh_queue_state_locked();
    std::vector<TorrentMeta> result;
    result.reserve(metas_.size());
    for (auto const& entry : metas_)
    {
        result.push_back(entry.second); // std::map iterates in id order
    }
    return result;
}

void TorrentStore::refresh_queue_state_locked() const
{
    for (auto& entry : metas_)
    {
        entry.second.queue_position = 0;
        entry.second.queued = false;
        for (std::size_t i = 0; i < download_queue_.size(); ++i)
        {
            if (download_queue_[i] == entry.first)
            {
                entry.second.queue_position = static_cast<int>(i);
                entry.second.queued = settings_.download_queue_enabled
                    && settings_.download_queue_size > 0
                    && i >= settings_.download_queue_size;
                break;
            }
        }
        if (!entry.second.queued)
        {
            for (std::size_t i = 0; i < seed_queue_.size(); ++i)
            {
                if (seed_queue_[i] == entry.first)
                {
                    entry.second.queue_position = static_cast<int>(i);
                    entry.second.queued = settings_.seed_queue_enabled
                        && settings_.seed_queue_size > 0
                        && i >= settings_.seed_queue_size;
                    break;
                }
            }
        }
    }
}

void TorrentStore::enqueue_locked(int id, bool seed_queue)
{
    dequeue_locked(id);
    (seed_queue ? seed_queue_ : download_queue_).push_back(id);
}

void TorrentStore::dequeue_locked(int id)
{
    auto erase_from = [id](std::vector<int>& queue) {
        queue.erase(std::remove(queue.begin(), queue.end(), id), queue.end());
    };
    erase_from(download_queue_);
    erase_from(seed_queue_);
}

void TorrentStore::move_to_front_locked(int id, bool seed_queue)
{
    dequeue_locked(id);
    (seed_queue ? seed_queue_ : download_queue_).insert(
        (seed_queue ? seed_queue_ : download_queue_).begin(), id);
}

void TorrentStore::move_to_end_locked(int id, bool seed_queue)
{
    enqueue_locked(id, seed_queue);
}

bool TorrentStore::handle_is_seeding(libtorrent::torrent_handle const& found)
{
    try
    {
        auto const status = found.status();
        return status.is_seeding || status.is_finished
            || status.state == lt::torrent_status::seeding
            || status.state == lt::torrent_status::finished;
    }
    catch (...)
    {
        return false;
    }
}

std::optional<TorrentMeta> TorrentStore::meta(int id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    refresh_queue_state_locked();
    auto const it = metas_.find(id);
    if (it == metas_.end())
    {
        return std::nullopt;
    }
    return it->second;
}

std::optional<lt::torrent_handle> TorrentStore::handle(int id) const
{
    TorrentMeta meta;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto const it = metas_.find(id);
        if (it == metas_.end() || !it->second.has_info_hash)
        {
            return std::nullopt;
        }
        meta = it->second;
    }
    // find_torrent() outside the lock.
    auto const found = engine_.session().find_torrent(meta.info_hash);
    if (!found.is_valid())
    {
        return std::nullopt;
    }
    return found;
}

std::vector<lt::torrent_handle> TorrentStore::all_handles() const
{
    std::vector<lt::torrent_handle> result;
    for (auto const& meta : metas()) // copies, id order
    {
        if (!meta.has_info_hash)
        {
            continue;
        }
        auto const found = engine_.session().find_torrent(meta.info_hash);
        if (found.is_valid())
        {
            result.push_back(found);
        }
    }
    return result;
}

void TorrentStore::start(std::vector<int> const& ids)
{
    for (int const id : ids)
    {
        if (auto const found = handle(id))
        {
            bool const seed_queue = handle_is_seeding(*found);
            found->resume();
            std::lock_guard<std::mutex> lock(mutex_);
            if (metas_.find(id) != metas_.end())
            {
                // Append only when not already queued: re-starting a
                // torrent keeps its existing place.
                bool const already = std::find(download_queue_.begin(), download_queue_.end(), id)
                        != download_queue_.end()
                    || std::find(seed_queue_.begin(), seed_queue_.end(), id) != seed_queue_.end();
                if (!already)
                {
                    enqueue_locked(id, seed_queue);
                }
            }
        }
    }
}

void TorrentStore::pause(std::vector<int> const& ids)
{
    for (int const id : ids)
    {
        if (auto const found = handle(id))
        {
            found->pause();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        dequeue_locked(id);
    }
}

void TorrentStore::remove(std::vector<int> const& ids, bool delete_files)
{
    for (int const id : ids)
    {
        if (auto const found = handle(id))
        {
            engine_.session().remove_torrent(*found,
                delete_files ? lt::session::delete_files : lt::remove_flags_t{});
        }
        // Erase even when the handle was not found (stale meta), so
        // remove() always cleans up the registry entry.
        std::lock_guard<std::mutex> lock(mutex_);
        metas_.erase(id);
        dequeue_locked(id);
    }
}

void TorrentStore::verify(std::vector<int> const& ids)
{
    for (int const id : ids)
    {
        if (auto const found = handle(id))
        {
            found->force_recheck();
        }
    }
}

void TorrentStore::set_download_dir(int id, std::filesystem::path const& path)
{
    if (path.empty())
    {
        return;
    }
    auto const found = handle(id);
    if (!found)
    {
        return;
    }
    // There is no set_download_path() in libtorrent 2.0: move_storage()
    // moves/copies the files (always_replace_files, the default) and
    // applies the new save path asynchronously -- the meta is updated
    // immediately, so it may briefly precede storage_moved_alert.
    found->move_storage(path.string());
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.download_dir = path;
    }
}

void TorrentStore::set_peer_limit(int id, int limit)
{
    if (auto const found = handle(id))
    {
        found->set_max_connections(limit); // -1 = unlimited
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.peer_limit = limit;
        it->second.has_peer_limit = true;
    }
}

void TorrentStore::set_upload_slots(int id, int slots)
{
    if (auto const found = handle(id))
    {
        found->set_max_uploads(slots); // -1 = unlimited
    }
}

void TorrentStore::set_download_limit(int id, int kibs, bool enabled)
{
    if (auto const found = handle(id))
    {
        found->set_download_limit(kibs_to_bps(kibs, enabled));
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.download_limit = kibs < 0 ? -1 : kibs;
        it->second.download_limited = enabled && kibs >= 0;
        it->second.has_download_limit = true;
    }
}

void TorrentStore::set_download_limited(int id, bool enabled)
{
    int stored = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto const it = metas_.find(id); it != metas_.end() && it->second.has_download_limit)
        {
            stored = it->second.download_limit;
        }
    }
    if (auto const found = handle(id))
    {
        found->set_download_limit(kibs_to_bps(stored, enabled));
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.download_limited = enabled && stored >= 0;
        if (stored >= 0)
        {
            it->second.has_download_limit = true;
        }
    }
}

void TorrentStore::set_upload_limit(int id, int kibs, bool enabled)
{
    if (auto const found = handle(id))
    {
        found->set_upload_limit(kibs_to_bps(kibs, enabled));
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.upload_limit = kibs < 0 ? -1 : kibs;
        it->second.upload_limited = enabled && kibs >= 0;
        it->second.has_upload_limit = true;
    }
}

void TorrentStore::set_upload_limited(int id, bool enabled)
{
    int stored = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto const it = metas_.find(id); it != metas_.end() && it->second.has_upload_limit)
        {
            stored = it->second.upload_limit;
        }
    }
    if (auto const found = handle(id))
    {
        found->set_upload_limit(kibs_to_bps(stored, enabled));
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.upload_limited = enabled && stored >= 0;
        if (stored >= 0)
        {
            it->second.has_upload_limit = true;
        }
    }
}

void TorrentStore::set_labels(int id, std::vector<std::string> const& labels)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.labels = labels; // labels are meta only; libtorrent has none
    }
}

void TorrentStore::set_paused(int id, bool paused)
{
    if (paused)
    {
        pause({id});
    }
    else
    {
        start({id});
    }
}

// --- M3 own-state setters ------------------------------------------------

void TorrentStore::set_bandwidth_priority(int id, int priority)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.bandwidth_priority = std::clamp(priority, -1, 1);
    }
}

void TorrentStore::set_honors_session_limits(int id, bool honors)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.honors_session_limits = honors;
    }
}

void TorrentStore::set_seed_ratio(int id, double limit, int mode)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.seed_ratio_limit = limit;
        it->second.seed_ratio_mode = std::clamp(mode, 0, 2);
    }
}

void TorrentStore::set_seed_idle(int id, int limit_minutes, int mode)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.seed_idle_limit = limit_minutes;
        it->second.seed_idle_mode = std::clamp(mode, 0, 2);
    }
}

void TorrentStore::set_group(int id, std::string const& group)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.group = group;
    }
}

void TorrentStore::set_sequential_download(int id, bool enabled)
{
    if (auto const found = handle(id))
    {
        // 2.0.16: no set_sequential_download() on the handle except
        // the deprecated one; toggle the flag instead.
        if (enabled)
        {
            found->set_flags(lt::torrent_flags::sequential_download);
        }
        else
        {
            found->unset_flags(lt::torrent_flags::sequential_download);
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.sequential_download = enabled;
    }
}

// Apply a priority change to `indices` (empty = all files) on top of
// the handle's current priorities. No metadata yet -> no-op.
void TorrentStore::set_file_priority(int id, std::vector<int> const& indices, int priority)
{
    auto const found = handle(id);
    if (!found)
    {
        return;
    }
    try
    {
        auto current = found->get_file_priorities();
        if (current.empty())
        {
            return;
        }
        lt::download_priority_t const target = transmission_to_libtorrent_priority(priority);
        if (indices.empty())
        {
            std::fill(current.begin(), current.end(), target);
        }
        else
        {
            for (int index : indices)
            {
                if (index >= 0 && static_cast<std::size_t>(index) < current.size())
                {
                    current[static_cast<std::size_t>(index)] = target;
                }
            }
        }
        found->prioritize_files(current);
        // Sync barrier: prioritize_files() is async; a query forces
        // the main thread to process it before we return.
        (void)found->get_file_priorities();
    }
    catch (...)
    {
    }
}

void TorrentStore::set_files_wanted(int id, std::vector<int> const& indices, bool wanted)
{
    // Wanted = normal priority, unwanted = dont_download. Reuse the
    // priority path by mapping directly instead of via set_file_priority
    // (whose -1/0/1 scale has no "unwanted" distinct from low).
    auto const found = handle(id);
    if (!found)
    {
        return;
    }
    try
    {
        auto current = found->get_file_priorities();
        if (current.empty())
        {
            return;
        }
        lt::download_priority_t const target = wanted ? lt::default_priority : lt::dont_download;
        if (indices.empty())
        {
            std::fill(current.begin(), current.end(), target);
        }
        else
        {
            for (int index : indices)
            {
                if (index >= 0 && static_cast<std::size_t>(index) < current.size())
                {
                    current[static_cast<std::size_t>(index)] = target;
                }
            }
        }
        found->prioritize_files(current);
        (void)found->get_file_priorities(); // sync barrier, as above
    }
    catch (...)
    {
    }
}

void TorrentStore::set_tracker_list(int id, std::string const& tiered)
{
    auto const found = handle(id);
    if (!found)
    {
        return;
    }
    try
    {
        // 2.0.16: replace_trackers() is the whole-list setter
        // (set_trackers / set_current_trackers arrived later).
        found->replace_trackers(parse_tracker_list(tiered));
        (void)found->trackers(); // sync barrier for the async replace
    }
    catch (...)
    {
    }
}

void TorrentStore::tracker_add(int id, std::string const& url)
{
    auto const found = handle(id);
    if (!found || url.empty())
    {
        return;
    }
    try
    {
        lt::announce_entry entry(url);
        found->add_tracker(entry);
        (void)found->trackers();
    }
    catch (...)
    {
    }
}

void TorrentStore::tracker_remove(int id, std::string const& url)
{
    auto const found = handle(id);
    if (!found || url.empty())
    {
        return;
    }
    try
    {
        auto current = found->trackers();
        std::vector<lt::announce_entry> kept;
        kept.reserve(current.size());
        for (auto& entry : current)
        {
            if (!tracker_urls_equal(entry.url, url))
            {
                kept.push_back(std::move(entry));
            }
        }
        if (kept.size() != current.size())
        {
            found->replace_trackers(std::move(kept));
            (void)found->trackers();
        }
    }
    catch (...)
    {
    }
}

void TorrentStore::tracker_replace(int id, std::string const& old_url, std::string const& new_url)
{
    auto const found = handle(id);
    if (!found || old_url.empty() || new_url.empty())
    {
        return;
    }
    try
    {
        auto current = found->trackers();
        bool replaced = false;
        for (auto& entry : current)
        {
            if (!replaced && tracker_urls_equal(entry.url, old_url))
            {
                entry.url = new_url;
                replaced = true;
            }
        }
        if (replaced)
        {
            found->replace_trackers(std::move(current));
            (void)found->trackers();
        }
    }
    catch (...)
    {
    }
}

// --- M3 queues ------------------------------------------------------------

void TorrentStore::start_now(std::vector<int> const& ids)
{
    for (int const id : ids)
    {
        if (auto const found = handle(id))
        {
            bool const seed_queue = handle_is_seeding(*found);
            found->resume();
            std::lock_guard<std::mutex> lock(mutex_);
            if (metas_.find(id) != metas_.end())
            {
                move_to_front_locked(id, seed_queue);
            }
        }
    }
}

int TorrentStore::queue_position(int id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (std::size_t i = 0; i < download_queue_.size(); ++i)
    {
        if (download_queue_[i] == id) return static_cast<int>(i);
    }
    for (std::size_t i = 0; i < seed_queue_.size(); ++i)
    {
        if (seed_queue_[i] == id) return static_cast<int>(i);
    }
    return 0;
}

bool TorrentStore::queue_is_queued(int id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (std::size_t i = 0; i < download_queue_.size(); ++i)
    {
        if (download_queue_[i] == id)
        {
            return settings_.download_queue_enabled && settings_.download_queue_size > 0
                && i >= settings_.download_queue_size;
        }
    }
    for (std::size_t i = 0; i < seed_queue_.size(); ++i)
    {
        if (seed_queue_[i] == id)
        {
            return settings_.seed_queue_enabled && settings_.seed_queue_size > 0
                && i >= settings_.seed_queue_size;
        }
    }
    return false;
}

namespace
{
// Finds id in either queue; returns the queue vector and index, or
// nullptr. Caller holds the store lock (queues are members).
std::vector<int>* find_queue(std::vector<int>& download, std::vector<int>& seed, int id,
                             std::size_t& index)
{
    for (std::size_t i = 0; i < download.size(); ++i)
    {
        if (download[i] == id) { index = i; return &download; }
    }
    for (std::size_t i = 0; i < seed.size(); ++i)
    {
        if (seed[i] == id) { index = i; return &seed; }
    }
    return nullptr;
}
} // namespace

void TorrentStore::queue_move_top(std::vector<int> const& ids)
{
    // Process in reverse so a multi-id top keeps the input order.
    for (auto it = ids.rbegin(); it != ids.rend(); ++it)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (metas_.find(*it) == metas_.end()) continue;
        std::size_t index = 0;
        auto* queue = find_queue(download_queue_, seed_queue_, *it, index);
        if (!queue)
        {
            download_queue_.push_back(*it);
            queue = &download_queue_;
            index = download_queue_.size() - 1;
        }
        if (index == 0) continue;
        auto const value = queue->at(index);
        queue->erase(queue->begin() + static_cast<std::ptrdiff_t>(index));
        queue->insert(queue->begin(), value);
    }
}

void TorrentStore::queue_move_up(std::vector<int> const& ids)
{
    for (int id : ids)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (metas_.find(id) == metas_.end()) continue;
        std::size_t index = 0;
        auto* queue = find_queue(download_queue_, seed_queue_, id, index);
        if (!queue)
        {
            download_queue_.push_back(id);
            continue;
        }
        if (index == 0) continue;
        std::swap((*queue)[index], (*queue)[index - 1]);
    }
}

void TorrentStore::queue_move_down(std::vector<int> const& ids)
{
    for (int id : ids)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (metas_.find(id) == metas_.end()) continue;
        std::size_t index = 0;
        auto* queue = find_queue(download_queue_, seed_queue_, id, index);
        if (!queue)
        {
            download_queue_.push_back(id);
            continue;
        }
        if (index + 1 >= queue->size()) continue;
        std::swap((*queue)[index], (*queue)[index + 1]);
    }
}

void TorrentStore::queue_move_bottom(std::vector<int> const& ids)
{
    for (int id : ids)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (metas_.find(id) == metas_.end()) continue;
        std::size_t index = 0;
        auto* queue = find_queue(download_queue_, seed_queue_, id, index);
        if (!queue)
        {
            download_queue_.push_back(id);
            continue;
        }
        if (index + 1 >= queue->size()) continue;
        auto const value = queue->at(index);
        queue->erase(queue->begin() + static_cast<std::ptrdiff_t>(index));
        queue->push_back(value);
    }
}

void TorrentStore::reannounce(std::vector<int> const& ids)
{
    for (int const id : ids)
    {
        if (auto const found = handle(id))
        {
            found->force_reannounce();
        }
    }
}

bool TorrentStore::rename_path(int id, std::string const& path, std::string const& name)
{
    auto const found = handle(id);
    if (!found || path.empty() || name.empty())
    {
        return false;
    }
    try
    {
        auto const info = found->torrent_file();
        if (!info)
        {
            return false;
        }
        auto const& files = info->files();
        // 1. Exact relative-path match (file_path with no save_path).
        // 2. Fallback: a unique basename match, for clients that pass
        //    only the file name.
        int match = -1;
        for (int i = 0; i < files.num_files(); ++i)
        {
            if (files.file_path(lt::file_index_t(i), "") == path)
            {
                match = i;
                break;
            }
        }
        if (match < 0)
        {
            int candidate = -1;
            int count = 0;
            for (int i = 0; i < files.num_files(); ++i)
            {
                if (files.file_name(lt::file_index_t(i)) == path)
                {
                    candidate = i;
                    ++count;
                }
            }
            if (count == 1)
            {
                match = candidate;
            }
        }
        if (match < 0)
        {
            return false;
        }
        found->rename_file(lt::file_index_t(match), name);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

std::int64_t TorrentStore::files_added() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return files_added_;
}

std::int64_t TorrentStore::seconds_active() const
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - start_time_).count();
}
