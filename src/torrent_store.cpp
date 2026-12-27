#include "torrent_store.hpp"

#include <chrono>
#include <fstream>
#include <limits>
#include <memory>
#include <utility>

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/config.hpp>
#include <libtorrent/error_code.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/storage_defs.hpp>
#include <libtorrent/torrent_flags.hpp>
#include <libtorrent/torrent_info.hpp>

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

} // namespace

TorrentStore::TorrentStore(Engine& engine, Settings const& settings)
    : engine_(engine)
    , settings_(settings)
{
}

void TorrentStore::set_settings(Settings const& settings)
{
    std::lock_guard<std::mutex> lock(mutex_);
    settings_ = settings;
}

std::optional<int> TorrentStore::add_metainfo(std::vector<char> const& metainfo, bool paused,
                                              std::optional<std::filesystem::path> save_path)
{
    if (metainfo.empty() || metainfo.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    {
        return std::nullopt;
    }

    // Parse first, before touching the session or reserving an id:
    // bad bytes must not consume an id or create a half-added meta.
    // The error_code overload never throws on malformed input.
    lt::error_code ec;
    lt::torrent_info ti(metainfo.data(), static_cast<int>(metainfo.size()), ec);
    if (ec || !ti.is_valid())
    {
        return std::nullopt;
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
        return std::nullopt; // duplicate: already in the session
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
        return std::nullopt;
    }

    TorrentMeta meta;
    meta.id = id;
    meta.info_hash = info_hash;
    meta.has_info_hash = has_info_hash;
    meta.name = name;
    meta.download_dir = resolved_save_path;
    meta.added_date = now_epoch_seconds();
    meta.queue_position = 0;

    std::lock_guard<std::mutex> lock(mutex_);
    // A concurrent add of the same torrent may have won the race
    // between the find_torrent() check above and add_torrent().
    if (has_info_hash)
    {
        for (auto const& entry : metas_)
        {
            if (entry.second.has_info_hash && entry.second.info_hash == info_hash)
            {
                return std::nullopt; // already registered
            }
        }
    }
    metas_.emplace(id, std::move(meta));
    return id;
}

std::optional<int> TorrentStore::add_magnet(std::string const& magnet_uri, bool paused,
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
        return std::nullopt; // e.g. missing or unparseable xt
    }

    bool const has_info_hash = params.info_hashes.has_v1() || params.info_hashes.has_v2();
    if (!has_info_hash)
    {
        return std::nullopt;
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
        return std::nullopt; // duplicate: already in the session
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
        return std::nullopt;
    }

    TorrentMeta meta;
    meta.id = id;
    meta.info_hash = info_hash;
    meta.has_info_hash = has_info_hash;
    meta.name = name;
    meta.download_dir = resolved_save_path;
    meta.added_date = now_epoch_seconds();
    meta.queue_position = 0;

    std::lock_guard<std::mutex> lock(mutex_);
    for (auto const& entry : metas_)
    {
        if (entry.second.has_info_hash && entry.second.info_hash == info_hash)
        {
            return std::nullopt; // concurrent add won the race
        }
    }
    metas_.emplace(id, std::move(meta));
    return id;
}

std::optional<int> TorrentStore::add_file(std::filesystem::path const& torrent_file, bool paused,
                                         std::optional<std::filesystem::path> save_path)
{
    std::error_code ec;
    auto const size = std::filesystem::file_size(torrent_file, ec);
    if (ec || size == 0
        || size > static_cast<std::uintmax_t>(std::numeric_limits<int>::max()))
    {
        return std::nullopt;
    }

    std::ifstream in(torrent_file, std::ios::binary);
    if (!in)
    {
        return std::nullopt;
    }
    std::vector<char> metainfo(static_cast<std::size_t>(size));
    in.read(metainfo.data(), static_cast<std::streamsize>(size));
    if (in.gcount() != static_cast<std::streamsize>(size))
    {
        return std::nullopt;
    }
    return add_metainfo(metainfo, paused, save_path);
}

std::vector<TorrentMeta> TorrentStore::metas() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<TorrentMeta> result;
    result.reserve(metas_.size());
    for (auto const& entry : metas_)
    {
        result.push_back(entry.second); // std::map iterates in id order
    }
    return result;
}

std::optional<TorrentMeta> TorrentStore::meta(int id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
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
            found->resume();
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
}

void TorrentStore::set_upload_slots(int id, int slots)
{
    if (auto const found = handle(id))
    {
        found->set_max_uploads(slots); // -1 = unlimited
    }
}

void TorrentStore::set_rate_limits(int id, std::optional<int> download_kibs, bool download_enabled,
                                   std::optional<int> upload_kibs, bool upload_enabled)
{
    if (auto const found = handle(id))
    {
        found->set_download_limit(kibs_to_bps(download_kibs, download_enabled));
        found->set_upload_limit(kibs_to_bps(upload_kibs, upload_enabled));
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
    if (auto const found = handle(id))
    {
        if (paused)
        {
            found->pause();
        }
        else
        {
            found->resume();
        }
    }
}
