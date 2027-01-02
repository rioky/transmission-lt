#include "torrent_store.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <thread>
#include <ctime>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <unordered_set>
#include <utility>

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/address.hpp>
#include <libtorrent/alert_types.hpp>
#include <libtorrent/announce_entry.hpp>
#include <libtorrent/aux_/ip_helpers.hpp>
#include <libtorrent/config.hpp>
#include <libtorrent/download_priority.hpp>
#include <libtorrent/error_code.hpp>
#include <libtorrent/file_storage.hpp>
#include <libtorrent/ip_filter.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_status.hpp>
#include <libtorrent/storage_defs.hpp>
#include <libtorrent/torrent_flags.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/torrent_status.hpp>
#include <libtorrent/write_resume_data.hpp>

#include <openssl/err.h>
#include <openssl/ssl.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netdb.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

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
// flags. Bandwidth priority has no add_torrent_params field (unlike
// peer/upload caps), so callers apply it on the handle returned by
// add_torrent() instead. The existing params.flags are adjusted
// rather than replaced so flags set by parse_magnet_uri() (e.g.
// i2p_torrent) survive.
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
    // libtorrent 2.0.16 has no session-level pex on/off; the flag is
    // per torrent. Engine only installs the ut_pex plugin when enabled,
    // so a newly added torrent must also carry disable_pex.
    params.flags &= ~lt::torrent_flags::disable_pex;
    if (!settings.pex_enabled)
    {
        params.flags |= lt::torrent_flags::disable_pex;
    }
}

// Transmission's -1/0/1 bandwidth_priority on libtorrent's 0..255
// scale (neutral is the midpoint, not libtorrent's 0 default).
int bandwidth_priority_value(int priority)
{
    if (priority < 0)
    {
        return 0; // low: lowest
    }
    if (priority > 0)
    {
        return 255; // high: highest
    }
    return 128; // normal: neutral
}

void apply_bandwidth_priority(lt::torrent_handle const& handle, int priority)
{
#if defined(TORRENT_ABI_VERSION) && (TORRENT_ABI_VERSION == 1)
    // ABI 1 names the 0..255 setter set_priority() (the deprecated
    // bandwidth-priority setter); there is no set_bandwidth_priority().
    try
    {
        handle.set_priority(bandwidth_priority_value(priority));
    }
    catch (...)
    {
    }
#endif
}

// Piece deadlines from `from_piece` onward, 1000 ms apart so the
// starting piece is prioritized first. Sequential off, or -1 (unset),
// clears all deadlines. With no torrent_file() (magnet metadata not
// yet in) the piece count is unknown, so the deadlines are left as
// they are instead of guessing a bound.
void apply_sequential_download_deadlines(lt::torrent_handle const& handle,
                                         bool sequential, int from_piece)
{
    try
    {
        if (!sequential || from_piece < 0)
        {
            handle.clear_piece_deadlines();
            return;
        }
        auto const info = handle.torrent_file();
        if (!info)
        {
            return; // unknown piece count: skip
        }
        int const num_pieces = info->num_pieces();
        if (num_pieces <= 0)
        {
            return;
        }
        if (from_piece >= num_pieces)
        {
            handle.clear_piece_deadlines();
            return;
        }
        handle.clear_piece_deadlines(); // drop any stale deadlines first
        for (int piece = from_piece; piece < num_pieces; ++piece)
        {
            std::int64_t const deadline =
                static_cast<std::int64_t>(piece - from_piece) * 1000;
            handle.set_piece_deadline(
                lt::piece_index_t(static_cast<std::int32_t>(piece)),
                static_cast<int>(std::min<std::int64_t>(
                    deadline, std::numeric_limits<int>::max())),
                {});
        }
    }
    catch (...)
    {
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

// True when `value` (already trimmed) looks like an IP literal: only
// digits and dots for IPv4, or hex digits / colons / dots / '%' for
// IPv6 (a ':' marks the v6 case). Used to sanity-check the body of
// an ip-endpoints-* response before trusting it as announce_ip.
bool looks_like_ip_literal(std::string const& value)
{
    if (value.empty())
    {
        return false;
    }
    if (value.find(':') != std::string::npos)
    {
        bool has_hex_digit = false;
        for (char ch : value)
        {
            unsigned char const c = static_cast<unsigned char>(ch);
            if (std::isxdigit(c) != 0)
            {
                has_hex_digit = true;
            }
            else if (c == ':' || c == '.' || c == '%')
            {
                // separator / embedded IPv4 / zone id
            }
            else
            {
                return false;
            }
        }
        return has_hex_digit;
    }
    bool has_digit = false;
    bool has_dot = false;
    for (char ch : value)
    {
        unsigned char const c = static_cast<unsigned char>(ch);
        if (std::isdigit(c) != 0)
        {
            has_digit = true;
        }
        else if (c == '.')
        {
            has_dot = true;
        }
        else
        {
            return false;
        }
    }
    return has_digit && has_dot;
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

// MSB-first bit test, the order Transmission (and libtorrent) use
// for resume bitfields.
bool bitfield_get(std::string_view data, std::size_t index)
{
    return index / 8 < data.size()
        && (static_cast<unsigned char>(data[index / 8]) & (1u << (7 - (index % 8)))) != 0;
}

void set_have_bit(lt::add_torrent_params& params, std::int64_t piece)
{
    params.have_pieces.set_bit(lt::piece_index_t(static_cast<std::int32_t>(piece)));
}

// Translates a Transmission `progress` dict into have_pieces /
// unfinished_pieces. `blocks` is the fine-grained (16 KiB) truth;
// `pieces` is only a fallback when blocks is "none"/missing.
void apply_transmission_progress(lt::add_torrent_params& params, lt::torrent_info const& ti,
                                 lt::bdecode_node const& progress)
{
    int const num_pieces = ti.num_pieces();
    if (num_pieces <= 0)
    {
        return;
    }
    std::string const pieces = progress.dict_find_string("pieces")
        ? progress.dict_find_string("pieces").string_value().to_string()
        : std::string{};
    std::string const blocks = progress.dict_find_string("blocks")
        ? progress.dict_find_string("blocks").string_value().to_string()
        : std::string{};
    if (blocks == "all" || pieces == "all")
    {
        params.have_pieces.resize(num_pieces);
        for (int piece = 0; piece < num_pieces; ++piece)
        {
            set_have_bit(params, piece);
        }
        return;
    }
    if (!blocks.empty() && blocks != "none")
    {
        constexpr std::int64_t kBlockSize = 16384;
        std::int64_t const piece_length = ti.piece_length();
        std::int64_t const total_size = ti.total_size();
        params.have_pieces.resize(num_pieces);
        for (int piece = 0; piece < num_pieces; ++piece)
        {
            std::int64_t const piece_start = static_cast<std::int64_t>(piece) * piece_length;
            std::int64_t const piece_end = std::min(total_size, piece_start + piece_length);
            std::int64_t const first_block = piece_start / kBlockSize;
            std::int64_t const num_blocks =
                (piece_end - piece_start + kBlockSize - 1) / kBlockSize;
            bool all = num_blocks > 0;
            bool any = false;
            for (std::int64_t b = 0; b < num_blocks; ++b)
            {
                if (bitfield_get(blocks, static_cast<std::size_t>(first_block + b)))
                {
                    any = true;
                }
                else
                {
                    all = false;
                }
            }
            if (all)
            {
                set_have_bit(params, piece);
            }
            else if (any)
            {
                std::string mask((static_cast<std::size_t>(num_blocks) + 7) / 8, '\0');
                for (std::int64_t b = 0; b < num_blocks; ++b)
                {
                    if (bitfield_get(blocks, static_cast<std::size_t>(first_block + b)))
                    {
                        mask[static_cast<std::size_t>(b) / 8] = static_cast<char>(
                            mask[static_cast<std::size_t>(b) / 8]
                            | (1u << (7 - (static_cast<std::size_t>(b) % 8))));
                    }
                }
                params.unfinished_pieces[lt::piece_index_t(static_cast<std::int32_t>(piece))]
                    .assign(mask.data(), static_cast<int>(num_blocks));
            }
        }
        return;
    }
    if (!pieces.empty() && pieces != "none")
    {
        params.have_pieces.resize(num_pieces);
        for (int piece = 0; piece < num_pieces; ++piece)
        {
            if (bitfield_get(pieces, static_cast<std::size_t>(piece)))
            {
                set_have_bit(params, piece);
            }
        }
    }
}

// True when every piece of the file is in have_pieces (complete
// files are plain-named by construction, so probing them is
// wasted disk time).
bool file_complete_in(lt::torrent_info const& ti,
                      lt::add_torrent_params const& params,
                      lt::file_index_t index)
{
    if (params.have_pieces.size() < static_cast<std::size_t>(ti.num_pieces()))
    {
        return false;
    }
    auto const range = ti.files().file_piece_range(index);
    for (auto piece = range._begin; piece < range._end; ++piece)
    {
        if (!params.have_pieces[lt::piece_index_t(static_cast<std::int32_t>(piece))])
        {
            return false;
        }
    }
    return true;
}

// Cheap (CPU-only) gate for the .part probe: some incomplete file.
// Completed torrents need no probe at all (complete files are
// plain-named by construction); never-started ones are filtered
// by probe_exempt() from the resume counters.
bool part_probe_needed(lt::torrent_info const& ti,
                       lt::add_torrent_params const& params)
{
    for (int i = 0; i < ti.num_files(); ++i)
    {
        if (!file_complete_in(ti, params, lt::file_index_t(i)))
        {
            return true;
        }
    }
    return false;
}

// Resume counters say the torrent never started downloading (no
// bytes, no pieces, no unfinished blocks) or finished (done-date
// / all bytes): nothing on disk can be a stray .part, so the
// probe is pointless. Partial downloads are the exception, and
// forced rechecks (verify()) bypass the probe entirely.
bool probe_exempt(lt::bdecode_node const& root, lt::torrent_info const& ti,
                  lt::add_torrent_params const& params)
{
    if (root.dict_find_int_value("done-date", 0) != 0
        || root.dict_find_int_value("downloaded", 0) >= ti.total_size())
    {
        return true;
    }
    return params.have_pieces.empty() && params.unfinished_pieces.empty()
        && root.dict_find_int_value("downloaded", 0) == 0;
}

// Identity of the physical disk a save path lives on, for the
// per-disk check cap. POSIX: st_dev of the deepest existing
// ancestor (bind mounts share a device, distinct partitions do
// not). Windows: the volume serial of the drive root, falling
// back to the drive letter. Unknown paths fall back to the path
// root, so unstattable torrents still share one bucket.
std::string disk_key_for(std::filesystem::path const& path)
{
    if (path.empty())
    {
        return "unknown";
    }
#if defined(_WIN32)
    auto const root = path.root_path();
    if (!root.empty())
    {
        DWORD serial = 0;
        DWORD max_component = 0;
        std::uint64_t free_bytes = 0;
        if (GetVolumeInformationW(root.wstring().c_str(), nullptr, 0, &serial,
                                  &max_component, nullptr, nullptr, 0)
            && serial != 0)
        {
            return "vol:" + std::to_string(serial);
        }
        return "drive:" + root.string();
    }
    return "unknown";
#else
    std::filesystem::path probe = path;
    while (!probe.empty())
    {
        struct stat st {};
        if (::stat(probe.c_str(), &st) == 0)
        {
            return "dev:" + std::to_string(static_cast<unsigned long long>(st.st_dev));
        }
        if (!probe.has_parent_path() || probe.parent_path() == probe)
        {
            break;
        }
        probe = probe.parent_path();
    }
    return "path:" + path.root_path().string();
#endif
}

// rename-partial-files: whether a file path already carries the
// ".part" suffix (exact, case-sensitive, as Transmission writes it).
bool ends_with_part(std::string const& path)
{
    return path.size() >= 5 && path.compare(path.size() - 5, 5, ".part") == 0;
}

} // namespace

bool is_local_only_address(libtorrent::address const& addr)
{
    if (addr.is_unspecified())
    {
        return false;
    }
    if (addr.is_loopback())
    {
        return true;
    }
    // Covers IPv4 169.254/16 and IPv6 fe80::/10 (plus link-local
    // multicast), as in session_impl's interface selection.
    if (lt::aux::is_link_local(addr))
    {
        return true;
    }
    if (addr.is_v4())
    {
        // 172.16.0.0/12: private range used by bridges / docker0.
        return (addr.to_v4().to_uint() & 0xfff00000u) == 0xac100000u;
    }
    return false;
}

void apply_announce_start(TrackerTimes& t, std::int64_t now)
{
    // A new round starting means the previous round's sockets have
    // all finished: flush a pending error that no reply superseded,
    // so it becomes the round's outcome (keeping its own time as
    // announce_last); the new round only moves announce_start.
    // With no pending error, the start is also the last activity.
    if (!t.announce_pending_result.empty())
    {
        t.announce_last = t.announce_pending_time;
        t.announce_succeeded = false;
        t.announce_result = t.announce_pending_result;
        t.announce_pending_result.clear();
        t.announce_pending_time = 0;
        t.announce_start = now;
    }
    else
    {
        t.announce_start = now;
        t.announce_last = now;
    }
}

void apply_announce_reply(TrackerTimes& t, std::int64_t now, std::int64_t peers)
{
    t.announce_last = now;
    t.announce_succeeded = true;
    t.announce_result = "Success";
    t.announce_peer_count = peers;
    t.announce_pending_result.clear();
    t.announce_pending_time = 0;
}

void apply_announce_error(TrackerTimes& t, std::int64_t now, std::string const& result)
{
    // Only pend the error: a reply from another socket in this round
    // may still supersede it, and the next announce round flushes it
    // if no reply arrived. The current outcome is left untouched.
    if (!result.empty())
    {
        t.announce_pending_result = result;
        t.announce_pending_time = now;
    }
}

// Parses settings.default_trackers (tiered text, blank line between
// tiers) into plain URLs, dropping blanks and non-URLs. Defined here,
// above set_settings(), which re-applies default_trackers.
std::vector<std::string> default_tracker_urls(Settings const& settings)
{
    std::vector<std::string> urls;
    if (settings.default_trackers.empty())
    {
        return urls;
    }
    std::istringstream in(settings.default_trackers);
    std::string line;
    while (std::getline(in, line))
    {
        std::string const url = trim_copy(line);
        if (!url.empty() && url.find("://") != std::string::npos)
        {
            urls.push_back(url);
        }
    }
    return urls;
}

TorrentStore::TorrentStore(Engine& engine, Settings const& settings,
                           std::filesystem::path resume_dir)
    : engine_(engine)
    , settings_(settings)
    , start_time_(std::chrono::steady_clock::now())
    , resume_dir_(std::move(resume_dir))
{
    // announce-ip discovery before engine.start() in main, so
    // apply_settings() (session_ exists from Engine's constructor)
    // pushes it into settings_map's announce_ip before any torrent
    // announces. A failed/invalid fetch just leaves announce_ip empty.
    // set_settings() re-runs this when session-set enables it.
    discover_announce_ip();
    // Resume files and tracker times land via the Engine alert
    // handler; the sweep thread enforces ratio/idle/stalled limits.
    if (!resume_dir_.empty())
    {
        std::error_code ec;
        std::filesystem::create_directories(resume_dir_, ec);
    }
    load_stats();
    load_groups();
    // The initial pack (make_settings_pack via Engine) already
    // applied the effective limits, so record the schedule-aware
    // state it used -- not just the manual toggle -- or the first
    // refresh_alt_speed() would see a spurious state change and
    // flip a scheduled alt window back to the normal limits.
    alt_active_ = settings_.alt_speed_time_enabled
        ? alt_schedule_active(settings_, std::time(nullptr))
        : settings_.alt_speed_enabled;
    engine_.set_alert_handler([this](libtorrent::alert const* alert) {
        on_store_alert(alert);
    });
    sweep_running_.store(true);
    sweep_thread_ = std::thread(&TorrentStore::sweep_loop, this);
}

void TorrentStore::stop_sweep()
{
    sweep_running_.store(false);
    if (sweep_thread_.joinable() && sweep_thread_.get_id() != std::this_thread::get_id())
    {
        sweep_thread_.join();
    }
}

TorrentStore::~TorrentStore()
{
    stop_sweep();
}

void TorrentStore::sweep_loop()
{
    int sweeps = 0;
    while (sweep_running_.load())
    {
        // Short sleeps so destruction is prompt; enforce once per 15 s.
        for (int i = 0; i < 15 && sweep_running_.load(); ++i)
        {
            std::this_thread::sleep_for(std::chrono::seconds{1});
        }
        if (sweep_running_.load())
        {
            try
            {
                enforce_limits();
                refresh_alt_speed();
                // Upstream's save timer: resume (and stats) every
                // 360 s, so a crash loses at most six minutes of
                // progress instead of everything since startup.
                if (++sweeps % 24 == 0)
                {
                    save_resume_all();
                }
            }
            catch (...)
            {
                // A sweep must never kill the thread.
            }
        }
    }
}

void TorrentStore::discover_announce_ip()
{
    // Snapshot under the lock, fetch outside it: fetch_url() can block
    // on DNS/connect/TLS, and holding mutex_ that long would stall
    // every other store operation. Only when enabled and still empty
    // -- a manually set announce-ip is never overwritten, and a
    // session-set repeating an already-discovered value does not
    // hit the network again.
    Settings snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot = settings_;
    }
    if (!snapshot.announce_ip_enabled || !trim_copy(snapshot.announce_ip).empty())
    {
        return;
    }
    std::vector<std::vector<std::string> const*> const endpoint_lists = {
        &snapshot.ip_endpoints_ipv4, &snapshot.ip_endpoints_ipv6};
    for (auto const* endpoints : endpoint_lists)
    {
        for (std::string const& url : *endpoints)
        {
            if (url.empty())
            {
                continue;
            }
            auto const body = fetch_url(url);
            if (!body.has_value())
            {
                continue;
            }
            std::string const candidate = trim_copy(*body);
            if (!looks_like_ip_literal(candidate))
            {
                continue;
            }
            Settings updated;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                // A concurrent set_settings() may have disabled the
                // flag or set a manual announce-ip while the fetch
                // was in flight; do not clobber either.
                if (!settings_.announce_ip_enabled
                    || !trim_copy(settings_.announce_ip).empty())
                {
                    return;
                }
                settings_.announce_ip = candidate;
                updated = settings_;
            }
            engine_.apply_settings(updated);
            return;
        }
    }
    // All endpoints failed or returned non-IP text: leave announce_ip
    // empty (as the constructor did before this was extracted).
}

Settings TorrentStore::settings() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return settings_;
}

void TorrentStore::set_settings(Settings const& settings)
{
    std::vector<int> ids;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        settings_ = settings;
        ids.reserve(metas_.size());
        for (auto const& [id, meta] : metas_)
        {
            (void)meta;
            ids.push_back(id);
        }
    }
    // Re-fetch announce-ip when the update turned discovery on or
    // cleared announce-ip (discover_announce_ip() no-ops otherwise,
    // e.g. a manual value or an already-discovered one). Outside the
    // lock, and it re-applies the updated settings itself on a hit;
    // the caller's engine_.apply_settings() afterwards then uses
    // the synced copy (rpc_server reads it back via settings()).
    discover_announce_ip();
    // Re-apply the session-level per-torrent defaults to existing
    // torrents (they were applied only at add before): peer/upload
    // caps (peer-limit only where the torrent has no own override),
    // sequential download, and the PEX toggle via the per-torrent
    // disable_pex flag (libtorrent 2.0.16 has no session-level
    // add/remove plugin).
    for (int id : ids)
    {
        auto const found = handle(id);
        if (!found)
        {
            continue;
        }
        bool has_peer_limit = false;
        int stored_from_piece = -1;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto const it = metas_.find(id);
            if (it == metas_.end())
            {
                continue;
            }
            has_peer_limit = it->second.has_peer_limit;
            it->second.sequential_download = settings.sequential_download;
            stored_from_piece = it->second.sequential_download_from_piece;
        }
        if (!has_peer_limit)
        {
            found->set_max_connections(clamp_to_int(settings.peer_limit_per_torrent));
        }
        found->set_max_uploads(clamp_to_int(settings.upload_slots_per_torrent));
        if (settings.sequential_download)
        {
            found->set_flags(lt::torrent_flags::sequential_download);
        }
        else
        {
            found->unset_flags(lt::torrent_flags::sequential_download);
        }
        apply_sequential_download_deadlines(*found, settings.sequential_download, stored_from_piece);
        if (settings.pex_enabled)
        {
            found->unset_flags(lt::torrent_flags::disable_pex);
        }
        else
        {
            found->set_flags(lt::torrent_flags::disable_pex);
        }
        // Append default_trackers to existing torrents missing them
        // (they were applied only at add before). Tier 0: add-time
        // appends land in the first tier too.
        for (auto const& url : default_tracker_urls(settings))
        {
            bool present = false;
            for (auto const& entry : found->trackers())
            {
                if (entry.url == url)
                {
                    present = true;
                    break;
                }
            }
            if (!present)
            {
                found->add_tracker(lt::announce_entry(url));
            }
        }
    }
    refresh_queue_activation(); // queue size/enabled may have changed
    refresh_alt_speed(); // alt schedule / limits may have changed
}

void TorrentStore::record_edit(int id)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.edit_date = now_epoch_seconds();
    }
}

void TorrentStore::run_script(std::filesystem::path const& script, int id)
{
    if (script.empty())
    {
        return;
    }
    std::string name;
    std::string hash_hex;
    std::filesystem::path dir;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto const it = metas_.find(id);
        if (it == metas_.end())
        {
            return;
        }
        name = it->second.name;
        dir = it->second.download_dir;
        if (it->second.has_info_hash)
        {
            static constexpr char digits[] = "0123456789ABCDEF";
            std::string const binary = it->second.info_hash.to_string();
            for (unsigned char byte : binary)
            {
                hash_hex.push_back(digits[byte >> 4]);
                hash_hex.push_back(digits[byte & 0x0f]);
            }
        }
    }
    auto const set_env = [](char const* key, std::string const& value) {
#if defined(_WIN32)
        _putenv_s(key, value.c_str());
#else
        ::setenv(key, value.c_str(), 1);
#endif
    };
    set_env("TR_TORRENT_ID", std::to_string(id));
    set_env("TR_TORRENT_NAME", name);
    set_env("TR_TORRENT_HASH", hash_hex);
    set_env("TR_TORRENT_DIR", dir.string());
    (void)std::system(script.string().c_str());
}

void TorrentStore::set_sequential_download_from_piece(int id, int piece)
{
    record_edit(id);
    if (piece < -1)
    {
        piece = -1;
    }
    bool sequential = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto const it = metas_.find(id); it != metas_.end())
        {
            sequential = it->second.sequential_download;
            it->second.sequential_download_from_piece = piece;
        }
    }
    if (auto const found = handle(id))
    {
        apply_sequential_download_deadlines(*found, sequential, piece);
    }
}

// Effective limits for one torrent, internal modes:
// 0 = session (only when the session-wide enable is on),
// 1 = global (session value, enable ignored), 2 = per-torrent,
// 3 = unlimited. Returns -1 when unlimited. (The RPC boundary
// translates upstream's 0=global / 1=single / 2=unlimited.)
double effective_ratio_limit(TorrentMeta const& meta, Settings const& settings)
{
    switch (meta.seed_ratio_mode)
    {
        case 1:
            return settings.seed_ratio_limit >= 0 ? settings.seed_ratio_limit : -1.0;
        case 2:
            return meta.seed_ratio_limit;
        case 3:
            return -1.0;
        default: // 0 session
            return settings.ratio_limit_enabled && settings.seed_ratio_limit >= 0
                ? settings.seed_ratio_limit : -1.0;
    }
}

double effective_idle_limit_minutes(TorrentMeta const& meta, Settings const& settings)
{
    switch (meta.seed_idle_mode)
    {
        case 1:
            return settings.idle_seeding_limit;
        case 2:
            return meta.seed_idle_limit;
        case 3:
            return -1.0;
        default: // 0 session
            return settings.idle_seeding_limit_enabled
                ? static_cast<double>(settings.idle_seeding_limit) : -1.0;
    }
}

// libtorrent scrapes paused torrents only while they are
// auto_managed, and this store clears that flag so the own queue
// stays authoritative. So scrape explicitly: at most one request
// per 1800 s (the interval rpc_fields reports as next_scrape_time).
// Running torrents scrape unconditionally; paused ones only when
// scrape-paused-torrents-enabled is set.
void TorrentStore::scrape_all_torrents(std::chrono::steady_clock::time_point now)
{
    Settings settings;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        settings = settings_;
    }
    for (auto const& meta : this->metas())
    {
        auto const found = handle(meta.id);
        if (!found)
        {
            continue;
        }
        lt::torrent_status const status = found->status();
        bool const paused = (status.flags & lt::torrent_flags::paused) != 0;
        if (found->trackers().empty() || (paused && !settings.scrape_paused_torrents_enabled))
        {
            continue;
        }
        bool due = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto const it = last_scrape_request_.find(meta.id);
            due = it == last_scrape_request_.end()
                || now - it->second >= std::chrono::seconds{1800};
            if (due)
            {
                last_scrape_request_[meta.id] = now;
            }
        }
        if (due)
        {
            // Scrape every tracker explicitly: -1 maps to
            // m_last_working_tracker, which may be unset or point at
            // a non-UDP tracker that cannot scrape.
            for (std::size_t i = 0; i < found->trackers().size(); ++i)
            {
                found->scrape_tracker(static_cast<int>(i));
            }
        }
    }
}

void TorrentStore::enforce_limits(std::chrono::steady_clock::time_point now)
{
    scrape_all_torrents(now);
    Settings settings;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        settings = settings_;
    }
    std::vector<TorrentMeta> snapshot = this->metas(); // refreshes queued flags
    // Torrents that finished downloading move to the seed queue.
    {
        std::vector<int> download;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            download = download_queue_;
        }
        for (int const id : download)
        {
            if (auto const found = handle(id); found && handle_is_seeding(*found))
            {
                std::lock_guard<std::mutex> lock(mutex_);
                dequeue_locked(id);
                enqueue_locked(id, true);
            }
        }
        refresh_queue_activation();
    }
    for (auto const& meta : snapshot)
    {
        auto const found = handle(meta.id);
        if (!found)
        {
            continue;
        }
        lt::torrent_status status = found->status();
        {
            // Seed the baseline on the first sweep: without it a
            // torrent that never transfers has no idle age, so
            // idle-based checks (is_stalled, eta_idle) stay unknown
            // instead of counting from the first sweep.
            std::lock_guard<std::mutex> lock(mutex_);
            if (status.download_rate > 0 || status.upload_rate > 0)
            {
                last_activity_[meta.id] = now;
            }
            else
            {
                last_activity_.try_emplace(meta.id, now);
            }
        }
        bool const paused = bool(status.flags & lt::torrent_flags::paused);
        if (paused)
        {
            continue;
        }
        if (status.is_seeding)
        {
            double const ratio_limit = effective_ratio_limit(meta, settings);
            if (ratio_limit >= 0.0)
            {
                double const ratio = status.all_time_download > 0
                    ? static_cast<double>(status.all_time_upload)
                          / static_cast<double>(status.all_time_download)
                    : (status.all_time_upload > 0 ? 1e9 : 0.0);
                if (ratio >= ratio_limit)
                {
                    pause({meta.id});
                    continue;
                }
            }
            double const idle_minutes = effective_idle_limit_minutes(meta, settings);
            if (idle_minutes >= 0.0)
            {
                std::chrono::steady_clock::time_point last;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    auto it = last_activity_.find(meta.id);
                    if (it != last_activity_.end())
                    {
                        last = it->second;
                    }
                    else
                    {
                        // Seed the baseline, like the stalled branch
                        // below: without storing it, every sweep would
                        // see last == now and the idle limit never hit.
                        last_activity_[meta.id] = now;
                        last = now;
                    }
                }
                if (std::chrono::duration_cast<std::chrono::seconds>(now - last).count()
                    >= static_cast<std::int64_t>(idle_minutes * 60.0))
                {
                    pause({meta.id});
                }
            }
        }
        else if (settings.queue_stalled_enabled && meta.queued)
        {
            // Queued and no activity for queue_stalled_minutes: send
            // to the back so fresh torrents get a turn. Tracked via
            // last_activity_ (first sweep seeds it, so a torrent is
            // only demoted after a full stall interval).
            std::chrono::steady_clock::time_point last;
            bool known = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto it = last_activity_.find(meta.id);
                if (it != last_activity_.end())
                {
                    last = it->second;
                    known = true;
                }
                else
                {
                    last_activity_[meta.id] = now;
                }
            }
            if (known
                && std::chrono::duration_cast<std::chrono::seconds>(now - last).count()
                       >= static_cast<std::int64_t>(settings.queue_stalled_minutes) * 60)
            {
                queue_move_bottom({meta.id});
            }
        }
    }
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

// Appends settings.default_trackers (tiered text) to params.trackers,
// skipping URLs already present. libtorrent merges params.trackers
// with the torrent_info trackers (tiers from tracker_tiers when set;
// here all appended URLs land in the first tier).
void append_default_trackers(lt::add_torrent_params& params, Settings const& settings)
{
    for (auto const& url : default_tracker_urls(settings))
    {
        if (std::find(params.trackers.begin(), params.trackers.end(), url)
            == params.trackers.end())
        {
            params.trackers.push_back(url);
        }
    }
}

std::string info_hash_hex(lt::sha1_hash const& hash)
{
    // Lower-case hex: the upstream convention for .torrent / .resume
    // file names in the shared config dir.
    static constexpr char digits[] = "0123456789abcdef";
    std::string const binary = hash.to_string();
    std::string out;
    out.reserve(binary.size() * 2);
    for (unsigned char byte : binary)
    {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 0x0f]);
    }
    return out;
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

    // Register the meta BEFORE add_torrent(): torrent_added_alert
    // can be dispatched by the alert thread before add_torrent()
    // returns, and id_for_handle() resolves alerts through metas_.
    int id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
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
        id = next_id_++;
        TorrentMeta meta;
        meta.id = id;
        meta.info_hash = info_hash;
        meta.has_info_hash = has_info_hash;
        meta.name = name;
        meta.download_dir = resolved_save_path;
        meta.added_date = now_epoch_seconds();
        meta.edit_date = meta.added_date;
        meta.source = "metainfo";
        meta.queue_position = 0;
        metas_.emplace(id, std::move(meta));
    }

    lt::add_torrent_params params;
    params.ti = std::make_shared<lt::torrent_info>(ti); // torrent_info has no move ctor
    params.info_hashes = ti.info_hashes();
    apply_common_params(params, settings, paused, resolved_save_path);
    append_default_trackers(params, settings);

    lt::error_code add_ec;
    auto const added = engine_.session().add_torrent(std::move(params), add_ec);
    if (add_ec || !added.is_valid())
    {
        std::lock_guard<std::mutex> lock(mutex_);
        metas_.erase(id);
        return AddOutcome{};
    }
    bool const seed_queue = handle_is_seeding(added);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!resume_dir_.empty() && has_info_hash)
        {
            // Keep a copy of the .torrent next to the resume files;
            // `torrent_file` reports it. Also mirror it into
            // <config>/torrents/ so the upstream daemon finds it
            // when the two share a config dir.
            auto const torrent_file_path =
                resume_dir_ / (info_hash_hex(info_hash) + ".torrent");
            std::ofstream out(torrent_file_path, std::ios::binary | std::ios::trunc);
            if (out)
            {
                out.write(metainfo.data(), static_cast<std::streamsize>(metainfo.size()));
            }
            std::filesystem::path const shared = resume_dir_.parent_path()
                / "torrents" / (info_hash_hex(info_hash) + ".torrent");
            if (shared != torrent_file_path)
            {
                std::error_code sec;
                std::filesystem::create_directories(shared.parent_path(), sec);
                std::ofstream shared_out(shared, std::ios::binary | std::ios::trunc);
                if (shared_out)
                {
                    shared_out.write(metainfo.data(),
                                     static_cast<std::streamsize>(metainfo.size()));
                }
            }
            if (auto const it = metas_.find(id); it != metas_.end())
            {
                it->second.torrent_file = torrent_file_path;
            }
        }
        ++files_added_;
        if (!paused)
        {
            enqueue_locked(id, seed_queue);
        }
    }
    if (!paused)
    {
        // Apply queue limits immediately, like start() does: an add
        // past the active slot must pause right away, not wait for
        // the next start/pause/remove/sweep.
        refresh_queue_activation();
    }
    // Fresh add only (a duplicate race returned above, so an existing
    // torrent's priority/deadlines are not clobbered): no
    // add_torrent_params field carries these, so apply the defaults
    // on the returned handle. Per-torrent options passed by the
    // caller afterwards go through the setters and overwrite these.
    apply_bandwidth_priority(added, 0); // default: normal -> 128
    apply_sequential_download_deadlines(added, settings.sequential_download, -1);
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

    // Register the meta BEFORE add_torrent() (see add_metainfo()):
    // torrent_added_alert may be dispatched before it returns.
    int id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto const& entry : metas_)
        {
            if (entry.second.has_info_hash && entry.second.info_hash == info_hash)
            {
                return AddOutcome{entry.first, true}; // concurrent add won the race
            }
        }
        id = next_id_++;
        TorrentMeta meta;
        meta.id = id;
        meta.info_hash = info_hash;
        meta.has_info_hash = has_info_hash;
        meta.name = name;
        meta.download_dir = resolved_save_path;
        meta.added_date = now_epoch_seconds();
        meta.edit_date = meta.added_date;
        meta.source = "magnet";
        meta.queue_position = 0;
        metas_.emplace(id, std::move(meta));
    }

    apply_common_params(params, settings, paused, resolved_save_path);
    append_default_trackers(params, settings);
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
        std::lock_guard<std::mutex> lock(mutex_);
        metas_.erase(id);
        return AddOutcome{};
    }
    bool const seed_queue = handle_is_seeding(added);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++files_added_;
        if (!paused)
        {
            enqueue_locked(id, seed_queue);
        }
    }
    if (!paused)
    {
        // Apply queue limits immediately, like start() does (see
        // add_metainfo()).
        refresh_queue_activation();
    }
    // As in add_metainfo(): fresh add only, apply the defaults on
    // the returned handle. A magnet has no torrent_file() yet, so
    // the sequential helper just clears deadlines (a no-op) until
    // metadata arrives; the setters then apply a real start piece.
    // apply_common_params() already set the sequential flag from
    // settings when enabled.
    apply_bandwidth_priority(added, 0); // default: normal -> 128
    apply_sequential_download_deadlines(added, settings.sequential_download, -1);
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
    auto outcome = add_metainfo(metainfo, paused, save_path);
    if (outcome.id.has_value())
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto const it = metas_.find(*outcome.id); it != metas_.end())
        {
            it->second.source = "file";
        }
    }
    Settings settings;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        settings = settings_;
    }
    if (outcome.id.has_value() && settings.trash_original_torrent_files)
    {
        std::error_code ec;
        std::filesystem::remove(torrent_file, ec);
    }
    return outcome;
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

void TorrentStore::refresh_queue_activation()
{
    std::vector<int> download, seed;
    Settings settings;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        settings = settings_;
        download = download_queue_;
        seed = seed_queue_;
    }
    auto apply = [this, &settings](std::vector<int> const& queue, bool download_queue) {
        std::size_t const limit = (download_queue ? settings.download_queue_enabled
                                                  : settings.seed_queue_enabled)
                                      && (download_queue ? settings.download_queue_size
                                                         : settings.seed_queue_size) > 0
            ? (download_queue ? settings.download_queue_size : settings.seed_queue_size)
            : std::numeric_limits<std::size_t>::max();
        for (std::size_t i = 0; i < queue.size(); ++i)
        {
            if (auto const found = handle(queue[i]))
            {
                bool const paused = bool(found->status().flags
                                         & lt::torrent_flags::paused);
                if (i < limit)
                {
                    // Skip torrents already running: resuming and
                    // re-statting every file of every queued
                    // torrent on each refresh made restore crawl
                    // (clear_partial_files runs per file). The
                    // check-exit handler clears .part on its own.
                    if (!paused)
                    {
                        continue;
                    }
                    found->resume();
                    clear_partial_files(*found);
                }
                else if (paused)
                {
                    // Already paused beyond the limit: the .part
                    // marking was done when it was paused.
                    continue;
                }
                else
                {
                    // Pause beyond the limit even mid-check (a paused
                    // torrent stops hashing and resumes when its slot
                    // frees) -- except verify() torrents, whose check
                    // must run to completion before the re-pause.
                    bool const verifying = [&] {
                        std::lock_guard<std::mutex> lock(mutex_);
                        return verify_repause_.contains(queue[i]);
                    }();
                    if (!verifying)
                    {
                        found->pause();
                        mark_partial_files(*found);
                    }
                }
            }
        }
    };
    apply(download, true);
    apply(seed, false);
    // Check-queue depth: cap how many torrents hash at once -- one
    // per physical disk by default (hashing is disk-bound), plus a
    // global cap when set -- so a restore (or a batch of verifies)
    // does not start hundreds of checks on the same disk threads.
    // Excess checkers pause until a slot frees; the next refresh
    // resumes them. Verify torrents are exempt (their check must
    // finish before the re-pause) but still occupy their disk and
    // the global slot.
    if (settings.max_checking_torrents > 0 || settings.max_checking_torrents_per_disk > 0)
    {
        struct Checker
        {
            int id;
            lt::torrent_handle handle;
            std::string disk;
        };
        std::vector<Checker> pausable;
        std::size_t active = 0;
        std::map<std::string, std::size_t> active_by_disk;
        std::set<int> scanned;
        // A torrent past its queue limit is paused by apply() above;
        // the cap must not resurrect it over the queue limit.
        auto const beyond_queue_limit = [&](int id) {
            auto const at = [&](std::vector<int> const& queue,
                                std::uint32_t size, bool enabled) {
                if (!enabled || size == 0)
                {
                    return false;
                }
                auto const it = std::find(queue.begin(), queue.end(), id);
                return it != queue.end()
                    && static_cast<std::size_t>(it - queue.begin()) >= size;
            };
            return at(download, settings.download_queue_size,
                      settings.download_queue_enabled)
                || at(seed, settings.seed_queue_size, settings.seed_queue_enabled);
        };
        for (auto const& meta : metas())
        {
            if (!meta.has_info_hash)
            {
                continue;
            }
            auto const found = engine_.session().find_torrent(meta.info_hash);
            if (!found.is_valid())
            {
                continue;
            }
            auto const st = found.status();
            if (st.state != lt::torrent_status::checking_files
                && st.state != lt::torrent_status::checking_resume_data)
            {
                continue;
            }
            auto const disk = disk_key_for(meta.download_dir.empty()
                                               ? std::filesystem::path(found.save_path())
                                               : meta.download_dir);
            scanned.insert(meta.id);
            bool const verifying = [&] {
                std::lock_guard<std::mutex> lock(mutex_);
                return verify_repause_.contains(meta.id);
            }();
            if (verifying)
            {
                ++active;
                ++active_by_disk[disk];
            }
            else
            {
                pausable.push_back({meta.id, found, disk});
            }
        }
        // Drop cap_paused_ entries for torrents no longer checking.
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = cap_paused_.begin(); it != cap_paused_.end();)
            {
                it = scanned.contains(*it) ? ++it : cap_paused_.erase(it);
            }
        }
        // Keep checkers in id order (metas() order), first-come per
        // disk and under the global cap; pause the rest. A kept
        // checker paused by the cap itself must be resumed
        // explicitly -- a paused checker otherwise never restarts
        // on its own. Torrents paused by the user or the queue
        // limits stay paused: only cap_paused_ ids are resumed.
        std::vector<bool> keep(pausable.size(), false);
        std::map<std::string, std::size_t> kept_by_disk;
        std::size_t kept_global = 0;
        for (std::size_t i = 0; i < pausable.size(); ++i)
        {
            if (settings.max_checking_torrents > 0
                && active + kept_global >= settings.max_checking_torrents)
            {
                continue;
            }
            if (settings.max_checking_torrents_per_disk > 0
                && active_by_disk[pausable[i].disk] + kept_by_disk[pausable[i].disk]
                       >= settings.max_checking_torrents_per_disk)
            {
                continue;
            }
            keep[i] = true;
            ++kept_by_disk[pausable[i].disk];
            ++kept_global;
        }
        // A handle can go stale between the scan and here if the
        // torrent was removed in another thread.
        for (std::size_t i = 0; i < pausable.size(); ++i)
        {
            if (!pausable[i].handle.is_valid())
            {
                continue;
            }
            bool const paused = bool(pausable[i].handle.status().flags
                                     & lt::torrent_flags::paused);
            if (keep[i])
            {
                bool const was_cap_paused = [&] {
                    std::lock_guard<std::mutex> lock(mutex_);
                    return cap_paused_.contains(pausable[i].id);
                }();
                if (paused && was_cap_paused && !beyond_queue_limit(pausable[i].id))
                {
                    pausable[i].handle.resume();
                    clear_partial_files(pausable[i].handle);
                    std::lock_guard<std::mutex> lock(mutex_);
                    cap_paused_.erase(pausable[i].id);
                }
            }
            else if (!paused)
            {
                pausable[i].handle.pause();
                mark_partial_files(pausable[i].handle);
                std::lock_guard<std::mutex> lock(mutex_);
                cap_paused_.insert(pausable[i].id);
            }
        }
    }
    save_queue();
}

void TorrentStore::save_queue()
{
    if (resume_dir_.empty())
    {
        return;
    }
    nlohmann::json doc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        doc["download"] = download_queue_;
        doc["seed"] = seed_queue_;
    }
    std::error_code ec;
    std::filesystem::create_directories(resume_dir_.parent_path(), ec);
    std::ofstream out(resume_dir_.parent_path() / "queue.json", std::ios::trunc);
    if (out)
    {
        out << doc.dump(2) << '\n';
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

bool TorrentStore::rename_partial_files_enabled() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return settings_.rename_partial_files;
}

void TorrentStore::mark_partial_files(libtorrent::torrent_handle const& handle)
{
    if (!rename_partial_files_enabled())
    {
        return;
    }
    try
    {
        // While files are being checked, file_progress() reports 0
        // for everything: renaming on that would mark complete
        // files .part too. The check-completion handler strips
        // .part from the ones that turn out complete instead.
        auto const state = handle.status().state;
        if (state == lt::torrent_status::checking_files
            || state == lt::torrent_status::checking_resume_data)
        {
            return;
        }
        auto const info = handle.torrent_file();
        if (!info)
        {
            return; // magnet without metadata yet: no file list
        }
        auto const& files = info->files();
        std::vector<std::int64_t> progress;
        handle.file_progress(progress);
        for (int i = 0; i < files.num_files(); ++i)
        {
            auto const index = lt::file_index_t(i);
            if (files.pad_file_at(index)
                || static_cast<std::size_t>(i) >= progress.size())
            {
                continue;
            }
            // < 100% only: complete files (and zero-size files, for
            // which progress == size == 0) keep their plain name.
            std::int64_t const size = files.file_size(index);
            if (size <= 0 || progress[static_cast<std::size_t>(i)] >= size)
            {
                continue;
            }
            std::string const path = files.file_path(index, "");
            if (path.empty() || ends_with_part(path))
            {
                continue;
            }
            try
            {
                handle.rename_file(index, path + ".part");
            }
            catch (...)
            {
            }
        }
    }
    catch (...)
    {
    }
}

void TorrentStore::clear_partial_files(libtorrent::torrent_handle const& handle)
{
    if (!rename_partial_files_enabled())
    {
        return;
    }
    try
    {
        auto const info = handle.torrent_file();
        if (!info)
        {
            return; // magnet without metadata yet: no file list
        }
        auto const& files = info->files();
        lt::torrent_status const st = handle.status();
        if (st.state == lt::torrent_status::checking_files
            || st.state == lt::torrent_status::checking_resume_data)
        {
            // file_progress() is not authoritative yet; the
            // state_changed handler retries once the check exits.
            // (Also keeps the 15 s sweep from re-statting every
            // file of a still-checking torrent.)
            return;
        }
        std::vector<std::int64_t> progress;
        handle.file_progress(progress);
        // A seeding/finished torrent has every file by definition;
        // file_progress() may still be empty (picker dropped once
        // seeding), so do not let a short/empty vector skip them.
        bool const all_complete = st.is_seeding || st.is_finished;
        int part_seen = 0;
        int renames_issued = 0;
        int orphans_removed = 0;
        for (int i = 0; i < files.num_files(); ++i)
        {
            auto const index = lt::file_index_t(i);
            if (files.pad_file_at(index))
            {
                continue;
            }
            std::string const path = files.file_path(index, "");
            if (path.empty())
            {
                continue;
            }
            // Only files at 100% lose ".part": an incomplete file
            // resumed after a pause keeps its partial name until the
            // file completes (file_completed_alert strips it then).
            bool complete = all_complete;
            if (!complete)
            {
                if (static_cast<std::size_t>(i) >= progress.size())
                {
                    continue;
                }
                std::int64_t const size = files.file_size(index);
                complete = size > 0 && progress[static_cast<std::size_t>(i)] >= size;
            }
            if (ends_with_part(path))
            {
                ++part_seen;
                if (!complete)
                {
                    continue;
                }
                try
                {
                    handle.rename_file(index, path.substr(0, path.size() - 5));
                    ++renames_issued;
                }
                catch (...)
                {
                }
            }
            else if (complete && !st.save_path.empty())
            {
                // Orphan from an earlier pause: the file was
                // renamed .part, then restored under its plain
                // name and re-downloaded, leaving both copies on
                // disk. The plain file is the live one; drop the
                // stale .part twin (same size, older mtime).
                std::error_code rec;
                std::filesystem::path const plain(
                    std::filesystem::path(st.save_path) / path);
                if (std::filesystem::is_regular_file(plain, rec))
                {
                    std::filesystem::path const twin(plain.string() + ".part");
                    if (std::filesystem::remove(twin, rec) && !rec)
                    {
                        ++orphans_removed;
                    }
                }
            }
        }
        if (part_seen > 0 || orphans_removed > 0)
        {
            std::cerr << "clear_partial_files: " << handle.name()
                      << " part_seen=" << part_seen
                      << " renames_issued=" << renames_issued
                      << " orphans_removed=" << orphans_removed
                      << " is_seeding=" << st.is_seeding
                      << " is_finished=" << st.is_finished
                      << " state=" << static_cast<int>(st.state) << '\n';
        }
    }
    catch (...)
    {
    }
}

void TorrentStore::clear_partial_file(libtorrent::torrent_handle const& handle,
                                     libtorrent::file_index_t index)
{
    if (!rename_partial_files_enabled())
    {
        return;
    }
    try
    {
        auto const info = handle.torrent_file();
        if (!info)
        {
            return;
        }
        auto const& files = info->files();
        if (index < lt::file_index_t(0) || index >= lt::file_index_t(files.num_files())
            || files.pad_file_at(index))
        {
            return;
        }
        // The alert itself means the file is complete, so no
        // progress check is needed here.
        std::string const path = files.file_path(index, "");
        if (path.empty() || !ends_with_part(path))
        {
            return;
        }
        try
        {
            handle.rename_file(index, path.substr(0, path.size() - 5));
        }
        catch (...)
        {
        }
    }
    catch (...)
    {
    }
}

void TorrentStore::start_one(int id)
{
    if (auto const found = handle(id))
    {
        bool const seed_queue = handle_is_seeding(*found);
        found->resume();
        clear_partial_files(*found);
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto const it = metas_.find(id); it != metas_.end())
        {
            it->second.start_date = now_epoch_seconds();
            // A manual start supersedes cap/verify pauses.
            cap_paused_.erase(id);
            verify_repause_.erase(id);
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

void TorrentStore::start(std::vector<int> const& ids)
{
    for (int const id : ids)
    {
        start_one(id);
    }
    refresh_queue_activation();
}

void TorrentStore::pause(std::vector<int> const& ids)
{
    for (int const id : ids)
    {
        if (auto const found = handle(id))
        {
            found->pause();
            mark_partial_files(*found);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        cap_paused_.erase(id); // user pause: the cap must not resume it
        verify_repause_.erase(id); // user pause wins over a verify re-pause
        dequeue_locked(id);
    }
    refresh_queue_activation(); // promote the next torrent into the slot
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
        std::string hash_hex_lower;
        std::filesystem::path torrent_file;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (auto const it = metas_.find(id); it != metas_.end() && it->second.has_info_hash)
            {
                // Record the hash for "recently-active", most recent first.
                static constexpr char digits[] = "0123456789ABCDEF";
                std::string hash_hex;
                std::string const binary = it->second.info_hash.to_string();
                hash_hex.reserve(binary.size() * 2);
                for (unsigned char byte : binary)
                {
                    hash_hex.push_back(digits[byte >> 4]);
                    hash_hex.push_back(digits[byte & 0x0f]);
                }
                removed_.insert(removed_.begin(), std::move(hash_hex));
                if (removed_.size() > 32)
                {
                    removed_.resize(32);
                }
                hash_hex_lower = info_hash_hex(it->second.info_hash);
                torrent_file = it->second.torrent_file;
            }
            metas_.erase(id);
            dequeue_locked(id);
            verify_repause_.erase(id);
        }
        // Drop the resume / metainfo copies too, or restore on the
        // next start resurrects the removed torrent. Best effort:
        // a stale or missing file is fine.
        if (!resume_dir_.empty() && !hash_hex_lower.empty())
        {
            std::error_code ec;
            std::filesystem::remove(resume_dir_ / (hash_hex_lower + ".resume"), ec);
            std::filesystem::remove(resume_dir_ / (hash_hex_lower + ".torrent"), ec);
            std::filesystem::remove(resume_dir_.parent_path() / "torrents"
                                    / (hash_hex_lower + ".torrent"), ec);
        }
        if (!torrent_file.empty())
        {
            std::error_code ec;
            std::filesystem::remove(torrent_file, ec);
        }
    }
    refresh_queue_activation();
}

std::vector<std::string> TorrentStore::take_removed()
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> removed;
    removed.swap(removed_);
    return removed;
}

void TorrentStore::verify(std::vector<int> const& ids)
{
    for (int const id : ids)
    {
        if (auto const found = handle(id))
        {
            // libtorrent hashes only unpaused torrents
            // (should_check_files() requires !m_paused), so a
            // paused torrent's force_recheck() would sit in
            // checking_files forever. Unpause, recheck, and
            // re-pause when the check finishes.
            auto const st = found->status();
            bool const was_paused = bool(st.flags & lt::torrent_flags::paused);
            if (was_paused && st.has_metadata)
            {
                // Magnets without metadata: force_recheck() is a
                // no-op, so leave the pause alone.
                found->resume();
                std::lock_guard<std::mutex> lock(mutex_);
                verify_repause_.insert(id);
            }
            found->force_recheck();
        }
    }
}

void TorrentStore::set_download_dir(int id, std::filesystem::path const& path)
{
    record_edit(id);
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
    record_edit(id);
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
    record_edit(id);
    if (auto const found = handle(id))
    {
        found->set_max_uploads(slots); // -1 = unlimited
    }
}

void TorrentStore::set_download_limit(int id, int kibs, bool enabled)
{
    record_edit(id);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto const it = metas_.find(id); it != metas_.end())
        {
            it->second.download_limit = kibs < 0 ? -1 : kibs;
            it->second.download_limited = enabled && kibs >= 0;
            it->second.has_download_limit = true;
        }
    }
    apply_effective_limits(id);
}

void TorrentStore::set_download_limited(int id, bool enabled)
{
    record_edit(id);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto const it = metas_.find(id); it != metas_.end())
        {
            int const stored = it->second.has_download_limit ? it->second.download_limit : -1;
            it->second.download_limited = enabled && stored >= 0;
            if (stored >= 0)
            {
                it->second.has_download_limit = true;
            }
        }
    }
    apply_effective_limits(id);
}

void TorrentStore::set_upload_limit(int id, int kibs, bool enabled)
{
    record_edit(id);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto const it = metas_.find(id); it != metas_.end())
        {
            it->second.upload_limit = kibs < 0 ? -1 : kibs;
            it->second.upload_limited = enabled && kibs >= 0;
            it->second.has_upload_limit = true;
        }
    }
    apply_effective_limits(id);
}

void TorrentStore::set_upload_limited(int id, bool enabled)
{
    record_edit(id);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto const it = metas_.find(id); it != metas_.end())
        {
            int const stored = it->second.has_upload_limit ? it->second.upload_limit : -1;
            it->second.upload_limited = enabled && stored >= 0;
            if (stored >= 0)
            {
                it->second.has_upload_limit = true;
            }
        }
    }
    apply_effective_limits(id);
}

void TorrentStore::set_labels(int id, std::vector<std::string> const& labels)
{
    record_edit(id);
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
    record_edit(id);
    priority = std::clamp(priority, -1, 1);
    if (auto const found = handle(id))
    {
        apply_bandwidth_priority(*found, priority);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.bandwidth_priority = priority;
    }
}

void TorrentStore::set_honors_session_limits(int id, bool honors)
{
    record_edit(id);
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.honors_session_limits = honors;
    }
}

void TorrentStore::set_seed_ratio(int id, double limit, int mode)
{
    record_edit(id);
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.seed_ratio_limit = limit;
        it->second.seed_ratio_mode = std::clamp(mode, 0, 3);
    }
}

void TorrentStore::set_seed_idle(int id, int limit_minutes, int mode)
{
    record_edit(id);
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto const it = metas_.find(id); it != metas_.end())
    {
        it->second.seed_idle_limit = limit_minutes;
        it->second.seed_idle_mode = std::clamp(mode, 0, 3);
    }
}

void TorrentStore::set_group(int id, std::string const& group)
{
    record_edit(id);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto const it = metas_.find(id); it != metas_.end())
        {
            it->second.group = group;
        }
    }
    apply_effective_limits(id);
}

void TorrentStore::set_sequential_download(int id, bool enabled)
{
    record_edit(id);
    auto const found = handle(id);
    if (found)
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
    int stored_from_piece = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto const it = metas_.find(id); it != metas_.end())
        {
            it->second.sequential_download = enabled;
            stored_from_piece = it->second.sequential_download_from_piece;
        }
    }
    // Re-apply (or clear) deadlines for a previously stored
    // starting piece, so toggling sequential after
    // set_sequential_download_from_piece() takes effect too.
    if (found)
    {
        apply_sequential_download_deadlines(*found, enabled, stored_from_piece);
    }
}

// Push `current` (already edited in place) to libtorrent and wait
// until get_file_priorities() reflects it. prioritize_files() only
// updates m_file_priority when the disk job comes back, so a single
// get_file_priorities() right after it can still return the old
// vector -- and a following set_* call would then build on stale
// state. Poll up to ~1 s; give up quietly (the change still lands).
void wait_file_priorities_applied(lt::torrent_handle const& found,
                                  std::vector<lt::download_priority_t> const& current)
{
    found.prioritize_files(current);
    for (int attempt = 0; attempt < 200; ++attempt)
    {
        auto const applied = found.get_file_priorities();
        if (applied == current)
        {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// Apply a priority change to `indices` (empty = all files) on top of
// the handle's current priorities. No metadata yet -> no-op.
void TorrentStore::set_file_priority(int id, std::vector<int> const& indices, int priority)
{
    record_edit(id);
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
        wait_file_priorities_applied(*found, current);
    }
    catch (...)
    {
    }
}

void TorrentStore::set_files_wanted(int id, std::vector<int> const& indices, bool wanted)
{
    record_edit(id);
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
        wait_file_priorities_applied(*found, current);
    }
    catch (...)
    {
    }
}

void TorrentStore::set_tracker_list(int id, std::string const& tiered)
{
    record_edit(id);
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
    record_edit(id);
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
    record_edit(id);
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
    record_edit(id);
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
            clear_partial_files(*found);
            std::lock_guard<std::mutex> lock(mutex_);
            if (auto const it = metas_.find(id); it != metas_.end())
            {
                it->second.start_date = now_epoch_seconds();
                cap_paused_.erase(id);
                verify_repause_.erase(id);
                move_to_front_locked(id, seed_queue);
            }
        }
    }
    refresh_queue_activation();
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

// Finds id in one queue only; returns the queue vector and index,
// or nullptr. Caller holds the store lock (queues are members).
std::vector<int>* find_in_queue(std::vector<int>& queue, int id, std::size_t& index)
{
    for (std::size_t i = 0; i < queue.size(); ++i)
    {
        if (queue[i] == id) { index = i; return &queue; }
    }
    return nullptr;
}
} // namespace

void TorrentStore::queue_move_to(int id, int position)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::size_t index = 0;
        auto* queue = find_queue(download_queue_, seed_queue_, id, index);
        if (!queue || queue->empty())
        {
            return;
        }
        // Position is the final index in the queue, as reported.
        std::size_t const target = static_cast<std::size_t>(
            std::clamp<std::int64_t>(position, 0,
                                     static_cast<std::int64_t>(queue->size() - 1)));
        std::erase(*queue, id);
        queue->insert(queue->begin() + static_cast<std::ptrdiff_t>(target), id);
    }
    refresh_queue_activation();
}

void TorrentStore::queue_move_top(std::vector<int> const& ids)
{
    // Process in reverse so a multi-id top keeps the input order.
    for (auto it = ids.rbegin(); it != ids.rend(); ++it)
    {
        int const id = *it;
        // Pick the queue by seeding state; only torrents already in
        // a queue are moved (no entry invented for paused / unqueued
        // torrents, like queue_move_to). The other queue is a
        // fallback for a torrent not yet transferred by enforce_limits.
        auto const found = handle(id);
        bool const seed_queue = found && handle_is_seeding(*found);
        std::lock_guard<std::mutex> lock(mutex_);
        if (metas_.find(id) == metas_.end()) continue;
        std::size_t index = 0;
        auto* queue = find_in_queue(seed_queue ? seed_queue_ : download_queue_, id, index);
        if (!queue)
        {
            queue = find_in_queue(seed_queue ? download_queue_ : seed_queue_, id, index);
        }
        if (!queue || index == 0) continue;
        auto const value = queue->at(index);
        queue->erase(queue->begin() + static_cast<std::ptrdiff_t>(index));
        queue->insert(queue->begin(), value);
    }
    refresh_queue_activation();
}

void TorrentStore::queue_move_up(std::vector<int> const& ids)
{
    for (int id : ids)
    {
        auto const found = handle(id);
        bool const seed_queue = found && handle_is_seeding(*found);
        std::lock_guard<std::mutex> lock(mutex_);
        if (metas_.find(id) == metas_.end()) continue;
        std::size_t index = 0;
        auto* queue = find_in_queue(seed_queue ? seed_queue_ : download_queue_, id, index);
        if (!queue)
        {
            queue = find_in_queue(seed_queue ? download_queue_ : seed_queue_, id, index);
        }
        if (!queue || index == 0) continue;
        std::swap((*queue)[index], (*queue)[index - 1]);
    }
    refresh_queue_activation();
}

void TorrentStore::queue_move_down(std::vector<int> const& ids)
{
    for (int id : ids)
    {
        auto const found = handle(id);
        bool const seed_queue = found && handle_is_seeding(*found);
        std::lock_guard<std::mutex> lock(mutex_);
        if (metas_.find(id) == metas_.end()) continue;
        std::size_t index = 0;
        auto* queue = find_in_queue(seed_queue ? seed_queue_ : download_queue_, id, index);
        if (!queue)
        {
            queue = find_in_queue(seed_queue ? download_queue_ : seed_queue_, id, index);
        }
        if (!queue || index + 1 >= queue->size()) continue;
        std::swap((*queue)[index], (*queue)[index + 1]);
    }
    refresh_queue_activation();
}

void TorrentStore::queue_move_bottom(std::vector<int> const& ids)
{
    for (int id : ids)
    {
        auto const found = handle(id);
        bool const seed_queue = found && handle_is_seeding(*found);
        std::lock_guard<std::mutex> lock(mutex_);
        if (metas_.find(id) == metas_.end()) continue;
        std::size_t index = 0;
        auto* queue = find_in_queue(seed_queue ? seed_queue_ : download_queue_, id, index);
        if (!queue)
        {
            queue = find_in_queue(seed_queue ? download_queue_ : seed_queue_, id, index);
        }
        if (!queue || index + 1 >= queue->size()) continue;
        auto const value = queue->at(index);
        queue->erase(queue->begin() + static_cast<std::ptrdiff_t>(index));
        queue->push_back(value);
    }
    refresh_queue_activation();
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

StatsBase TorrentStore::stats_base() const
{
    return stats_base_;
}

void TorrentStore::load_stats()
{
    if (resume_dir_.empty())
    {
        return;
    }
    std::ifstream in(resume_dir_ / "stats.json");
    if (!in)
    {
        return;
    }
    try
    {
        nlohmann::json const doc = nlohmann::json::parse(in);
        if (!doc.is_object())
        {
            return;
        }
        stats_base_.uploaded_bytes = doc.value("uploaded_bytes", std::int64_t{0});
        stats_base_.downloaded_bytes = doc.value("downloaded_bytes", std::int64_t{0});
        stats_base_.files_added = doc.value("files_added", std::int64_t{0});
        stats_base_.seconds_active = doc.value("seconds_active", std::int64_t{0});
        stats_base_.session_count = doc.value("session_count", std::int64_t{0});
    }
    catch (...)
    {
        // Corrupt or partial file: start from a zero base.
    }
}

bool write_file_atomic(std::filesystem::path const& path, std::string const& content);

void TorrentStore::save_stats()
{
    if (resume_dir_.empty())
    {
        return;
    }
    auto const status = engine_.session().status();
    nlohmann::json doc;
    doc["uploaded_bytes"] = stats_base_.uploaded_bytes
        + static_cast<std::int64_t>(status.total_upload);
    doc["downloaded_bytes"] = stats_base_.downloaded_bytes
        + static_cast<std::int64_t>(status.total_download);
    doc["files_added"] = stats_base_.files_added + files_added();
    doc["seconds_active"] = stats_base_.seconds_active + seconds_active();
    doc["session_count"] = stats_base_.session_count + 1;
    std::error_code ec;
    std::filesystem::create_directories(resume_dir_, ec);
    write_file_atomic(resume_dir_ / "stats.json", doc.dump(2) + '\n');
}

// --- bandwidth groups (M9) --------------------------------------------------

std::vector<BandwidthGroup> TorrentStore::groups(std::vector<std::string> const& names) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<BandwidthGroup> out;
    for (auto const& [name, group] : groups_)
    {
        if (names.empty() || std::find(names.begin(), names.end(), name) != names.end())
        {
            out.push_back(group);
        }
    }
    return out;
}

void TorrentStore::load_groups()
{
    if (resume_dir_.empty())
    {
        return;
    }
    std::ifstream in(resume_dir_ / "groups.json");
    if (!in)
    {
        return;
    }
    try
    {
        nlohmann::json const doc = nlohmann::json::parse(in);
        if (!doc.is_array())
        {
            return;
        }
        for (auto const& entry : doc)
        {
            BandwidthGroup group;
            group.name = entry.value("name", std::string{});
            if (group.name.empty())
            {
                continue;
            }
            group.speed_limit_down = entry.value("speed_limit_down", -1);
            group.speed_limit_down_enabled = entry.value("speed_limit_down_enabled", false);
            group.speed_limit_up = entry.value("speed_limit_up", -1);
            group.speed_limit_up_enabled = entry.value("speed_limit_up_enabled", false);
            group.honors_session_limits = entry.value("honors_session_limits", true);
            groups_[group.name] = group;
        }
    }
    catch (...)
    {
        // Corrupt file: start with no groups.
    }
}

void TorrentStore::save_groups()
{
    if (resume_dir_.empty())
    {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    nlohmann::json arr = nlohmann::json::array();
    for (auto const& [name, group] : groups_)
    {
        nlohmann::json entry;
        entry["name"] = name;
        entry["speed_limit_down"] = group.speed_limit_down;
        entry["speed_limit_down_enabled"] = group.speed_limit_down_enabled;
        entry["speed_limit_up"] = group.speed_limit_up;
        entry["speed_limit_up_enabled"] = group.speed_limit_up_enabled;
        entry["honors_session_limits"] = group.honors_session_limits;
        arr.push_back(std::move(entry));
    }
    std::error_code ec;
    std::filesystem::create_directories(resume_dir_, ec);
    std::ofstream out(resume_dir_ / "groups.json", std::ios::trunc);
    if (out)
    {
        out << arr.dump(2) << '\n';
    }
}

// Effective per-torrent limits, applied to the handle: an enabled
// individual limit wins, then the group's enabled limit, else
// unlimited (session limits still apply on top via the session
// throttler). honors_session_limits is not approximated: libtorrent
// always intersects the per-torrent throttle with the session one.
void TorrentStore::apply_effective_limits(int id)
{
    int download_kib = -1;
    int upload_kib = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto const it = metas_.find(id);
        if (it != metas_.end())
        {
            if (it->second.has_download_limit && it->second.download_limited
                && it->second.download_limit >= 0)
            {
                download_kib = it->second.download_limit;
            }
            if (it->second.has_upload_limit && it->second.upload_limited
                && it->second.upload_limit >= 0)
            {
                upload_kib = it->second.upload_limit;
            }
            if (download_kib < 0 || upload_kib < 0)
            {
                auto const found = it->second.group.empty()
                    ? groups_.end()
                    : groups_.find(it->second.group);
                if (found != groups_.end())
                {
                    if (download_kib < 0 && found->second.speed_limit_down_enabled
                        && found->second.speed_limit_down >= 0)
                    {
                        download_kib = found->second.speed_limit_down;
                    }
                    if (upload_kib < 0 && found->second.speed_limit_up_enabled
                        && found->second.speed_limit_up >= 0)
                    {
                        upload_kib = found->second.speed_limit_up;
                    }
                }
            }
        }
    }
    if (auto const found = handle(id))
    {
        found->set_download_limit(download_kib >= 0 ? kibs_to_bps(download_kib, true) : -1);
        found->set_upload_limit(upload_kib >= 0 ? kibs_to_bps(upload_kib, true) : -1);
    }
}

void TorrentStore::group_set(BandwidthGroup const& group)
{
    if (group.name.empty())
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        groups_[group.name] = group;
    }
    save_groups();
    for (auto const& meta : metas())
    {
        if (meta.group == group.name)
        {
            apply_effective_limits(meta.id);
        }
    }
}

// --- alt-speed schedule (M9) ------------------------------------------------

bool TorrentStore::alt_schedule_active(Settings const& settings, std::time_t now) const
{
    if (!settings.alt_speed_time_enabled)
    {
        return false;
    }
    std::tm broken{};
#if defined(_WIN32)
    localtime_s(&broken, &now);
#else
    localtime_r(&now, &broken);
#endif
    std::int64_t const minutes = static_cast<std::int64_t>(broken.tm_hour) * 60 + broken.tm_min;
    bool const in_window = settings.alt_speed_time_begin <= settings.alt_speed_time_end
        ? (minutes >= settings.alt_speed_time_begin && minutes < settings.alt_speed_time_end)
        : (minutes >= settings.alt_speed_time_begin || minutes < settings.alt_speed_time_end);
    if (!in_window)
    {
        return false;
    }
    std::string day = settings.alt_speed_time_day;
    std::transform(day.begin(), day.end(), day.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (day == "all" || day.empty())
    {
        return true;
    }
    if (day == "weekdays")
    {
        return broken.tm_wday >= 1 && broken.tm_wday <= 5;
    }
    if (day == "weekends")
    {
        return broken.tm_wday == 0 || broken.tm_wday == 6;
    }
    // Comma-separated weekday names (full or 3-letter prefixes).
    static constexpr char const* kDays[] = {
        "sunday", "monday", "tuesday", "wednesday", "thursday", "friday", "saturday",
    };
    std::istringstream in(day);
    std::string token;
    while (std::getline(in, token, ','))
    {
        token.erase(token.begin(), std::find_if(token.begin(), token.end(),
                                                [](unsigned char c) { return !std::isspace(c); }));
        token.erase(std::find_if(token.rbegin(), token.rend(),
                                 [](unsigned char c) { return !std::isspace(c); }).base(),
                    token.end());
        if (token.size() < 3)
        {
            continue;
        }
        for (int wday = 0; wday < 7; ++wday)
        {
            std::string_view const full = kDays[wday];
            if (broken.tm_wday == wday && token == std::string(full.substr(0, token.size())))
            {
                return true;
            }
        }
    }
    return false;
}

void TorrentStore::refresh_alt_speed()
{
    Settings settings;
    bool alt_on = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        settings = settings_;
        alt_on = settings.alt_speed_enabled;
        if (settings.alt_speed_time_enabled)
        {
            alt_on = alt_schedule_active(settings, std::time(nullptr));
        }
    }
    // Always (re)apply, even when the on/off state is unchanged: a
    // session-set may have changed the limit values themselves, and
    // Engine::apply_settings() rebuilds the pack, so the effective
    // (schedule-aware) limits must be re-asserted after it. An
    // early return on an unchanged state dropped the alt window
    // whenever session-set ran inside it. alt_active_ is kept as
    // the last applied state for bookkeeping.
    alt_active_ = alt_on;
    auto const limit_bps = [](std::uint32_t kibs, bool enabled) {
        return enabled ? kibs_to_bps(kibs, true) : 0;
    };
    engine_.session().set_download_rate_limit(
        alt_on ? limit_bps(settings.alt_speed_down, true)
               : limit_bps(settings.speed_limit_down, settings.speed_limit_down_enabled));
    engine_.session().set_upload_rate_limit(
        alt_on ? limit_bps(settings.alt_speed_up, true)
               : limit_bps(settings.speed_limit_up, settings.speed_limit_up_enabled));
}

// --- resume persistence (M4) -------------------------------------------------
//
// Two layers: libtorrent *.resume files (piece state, all_time_*,
// flags) written from save_resume_data_alert, and a torrents.json
// sidecar with the store's own state (labels, limits, group, ...)
// matched to resume files by info hash.

namespace
{

// Uppercase hex of a sha1_hash (to_string() returns raw bytes).
std::string hash_hex_upper(libtorrent::sha1_hash const& hash)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string const binary = hash.to_string();
    std::string out;
    out.reserve(binary.size() * 2);
    for (unsigned char byte : binary)
    {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 0x0f]);
    }
    return out;
}

std::string benc_int(std::int64_t value)
{
    return "i" + std::to_string(value) + "e";
}

std::string benc_string(std::string_view value)
{
    return std::to_string(value.size()) + ":" + std::string(value);
}

std::string benc_string_list(std::vector<std::string> const& values)
{
    std::string out = "l";
    for (auto const& value : values)
    {
        out += benc_string(value);
    }
    return out + "e";
}

std::string benc_int_list(std::vector<std::int64_t> const& values)
{
    std::string out = "l";
    for (auto const value : values)
    {
        out += benc_int(value);
    }
    return out + "e";
}

// A bencode dict from (key, already-encoded value) pairs, keys
// sorted for canonical output.
std::string benc_dict(std::vector<std::pair<std::string, std::string>> entries)
{
    std::sort(entries.begin(), entries.end(),
              [](auto const& a, auto const& b) { return a.first < b.first; });
    std::string out = "d";
    for (auto const& [key, value] : entries)
    {
        out += benc_string(key);
        out += value;
    }
    return out + "e";
}

} // namespace

// Write via a sibling tmp file + rename, so a SIGKILL mid-write
// leaves the previous complete file in place.
bool write_file_atomic(std::filesystem::path const& path, std::string const& content)
{
    std::filesystem::path tmp_path = path;
    tmp_path += ".tmp";
    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return false;
        }
        out << content;
        out.flush();
        if (!out)
        {
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp_path, path, ec);
    return !ec;
}

// Writes a .resume in the upstream Transmission format (destination,
// files, progress bitfields, dnd/priority, limits, ratio/idle,
// paused, totals), so the two daemons can share one config dir and
// pick up each other's torrents without re-checking.
void TorrentStore::write_transmission_resume(lt::save_resume_data_alert const& rd)
{
    if (resume_dir_.empty()
        || !(rd.params.info_hashes.has_v1() || rd.params.info_hashes.has_v2()))
    {
        return;
    }
    auto const info = rd.handle.torrent_file();
    if (!info || !info->is_valid())
    {
        // No metadata yet (magnet): the Transmission format needs a
        // file list, so keep the libtorrent resume for these.
        std::vector<char> const buf = lt::write_resume_data_buf(rd.params);
        std::string resume_name = hash_hex_upper(rd.params.info_hashes.get_best());
        std::transform(resume_name.begin(), resume_name.end(), resume_name.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        write_file_atomic(resume_dir_ / (resume_name + ".resume"),
                          std::string(buf.data(), buf.size()));
        return;
    }
    TorrentMeta meta;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto const& entry : metas_)
        {
            if (entry.second.has_info_hash && entry.second.info_hash == info->info_hash())
            {
                meta = entry.second;
                break;
            }
        }
    }
    lt::add_torrent_params const& params = rd.params;
    int const num_files = info->num_files();
    std::vector<std::string> files;
    files.reserve(static_cast<std::size_t>(num_files));
    for (int i = 0; i < num_files; ++i)
    {
        files.push_back(info->files().file_path(lt::file_index_t(i), ""));
    }
    // Renames (e.g. the .part suffix) live in renamed_files, not in
    // the base file list: without them a restore would look for
    // plain names while the disk holds .part ones.
    for (auto const& [index, renamed] : params.renamed_files)
    {
        if (index >= lt::file_index_t(0) && index < lt::file_index_t(num_files)
            && !renamed.empty())
        {
            files[static_cast<std::size_t>(index)] = renamed;
        }
    }
    std::vector<std::int64_t> dnd(static_cast<std::size_t>(num_files), 0);
    std::vector<std::int64_t> priority(static_cast<std::size_t>(num_files), 0);
    for (int i = 0; i < num_files; ++i)
    {
        if (static_cast<std::size_t>(i) < params.file_priorities.size())
        {
            std::uint8_t const raw = static_cast<std::uint8_t>(params.file_priorities[static_cast<std::size_t>(i)]);
            dnd[static_cast<std::size_t>(i)] = raw == 0 ? 1 : 0; // dont_download
            priority[static_cast<std::size_t>(i)] = raw == 7 ? 1 : (raw <= 1 ? -1 : 0);
        }
    }
    std::vector<std::int64_t> mtimes(static_cast<std::size_t>(num_files), 0);
    int const num_pieces = info->num_pieces();
    std::string pieces = "none";
    std::string blocks = "none";
    if (num_pieces > 0 && (!params.have_pieces.empty() || !params.unfinished_pieces.empty()))
    {
        bool all = true;
        bool any = false;
        for (int piece = 0; piece < num_pieces; ++piece)
        {
            bool const have = !params.have_pieces.empty()
                && params.have_pieces.get_bit(lt::piece_index_t(static_cast<std::int32_t>(piece)));
            all = all && have;
            any = any || have;
        }
        if (all)
        {
            pieces = "all";
        }
        else if (any)
        {
            std::string bits((static_cast<std::size_t>(num_pieces) + 7) / 8, '\0');
            for (int piece = 0; piece < num_pieces; ++piece)
            {
                if (params.have_pieces.get_bit(lt::piece_index_t(static_cast<std::int32_t>(piece))))
                {
                    bits[static_cast<std::size_t>(piece) / 8] = static_cast<char>(
                        bits[static_cast<std::size_t>(piece) / 8]
                        | (1u << (7 - (static_cast<std::size_t>(piece) % 8))));
                }
            }
            pieces = bits;
        }
        // Fine-grained 16 KiB `blocks` bitfield: complete pieces set
        // every block, unfinished pieces set their downloaded blocks.
        // This is what lets the other daemon resume mid-piece.
        constexpr std::int64_t kBlockSize = 16384;
        std::int64_t const total_size = info->total_size();
        std::int64_t const piece_length = info->piece_length();
        std::int64_t const total_blocks =
            total_size > 0 ? (total_size + kBlockSize - 1) / kBlockSize : 0;
        if (total_blocks > 0 && piece_length > 0)
        {
            std::string block_bits((static_cast<std::size_t>(total_blocks) + 7) / 8, '\0');
            auto set_block = [&block_bits](std::int64_t block) {
                block_bits[static_cast<std::size_t>(block) / 8] = static_cast<char>(
                    block_bits[static_cast<std::size_t>(block) / 8]
                    | (1u << (7 - (static_cast<std::size_t>(block) % 8))));
            };
            for (int piece = 0; piece < num_pieces; ++piece)
            {
                std::int64_t const piece_start = static_cast<std::int64_t>(piece) * piece_length;
                std::int64_t const piece_end =
                    std::min(total_size, piece_start + piece_length);
                std::int64_t const first_block = piece_start / kBlockSize;
                std::int64_t const num_blocks =
                    (piece_end - piece_start + kBlockSize - 1) / kBlockSize;
                if (!params.have_pieces.empty()
                    && params.have_pieces.get_bit(lt::piece_index_t(static_cast<std::int32_t>(piece))))
                {
                    for (std::int64_t b = 0; b < num_blocks; ++b)
                    {
                        set_block(first_block + b);
                    }
                }
                else if (auto const it = params.unfinished_pieces.find(
                             lt::piece_index_t(static_cast<std::int32_t>(piece)));
                         it != params.unfinished_pieces.end())
                {
                    for (std::int64_t b = 0; b < num_blocks; ++b)
                    {
                        if (it->second.get_bit(static_cast<int>(b)))
                        {
                            set_block(first_block + b);
                        }
                    }
                }
            }
            // "all" only when every used bit is 1: all full bytes
            // 0xff and, in the last byte, all used bits set. Padding
            // bits in the last byte are ignored (they are 0 when the
            // bitfield was built above, so requiring the whole last
            // byte to be 0xff would never match, and checking only
            // the padding bits would match almost any partial torrent).
            bool blocks_all = true;
            bool blocks_any = false;
            std::size_t const remainder = static_cast<std::size_t>(total_blocks % 8);
            for (std::size_t i = 0; i < block_bits.size(); ++i)
            {
                unsigned char const byte = static_cast<unsigned char>(block_bits[i]);
                blocks_any = blocks_any || byte != 0;
                if (i + 1 < block_bits.size() || remainder == 0)
                {
                    blocks_all = blocks_all && byte == 0xff;
                }
                else
                {
                    unsigned char const used_mask =
                        static_cast<unsigned char>(0xffu << (8 - remainder));
                    blocks_all = blocks_all && (byte & used_mask) == used_mask;
                }
            }
            blocks = blocks_all ? "all" : (blocks_any ? block_bits : "none");
        }
    }
    std::string const destination = !params.save_path.empty()
        ? params.save_path
        : (meta.download_dir.empty() ? std::string{} : meta.download_dir.string());
    auto const speed_dict = [](bool enabled, std::int64_t bps) {
        return benc_dict({
            {"speed-Bps", benc_int(bps)},
            {"use-global-speed-limit", benc_int(enabled ? 0 : 1)},
            {"use-speed-limit", benc_int(enabled ? 1 : 0)},
        });
    };
    std::vector<std::pair<std::string, std::string>> entries;
    entries.emplace_back("activity-date", benc_int(0));
    entries.emplace_back("added-date", benc_int(meta.added_date != 0 ? meta.added_date
        : static_cast<std::int64_t>(params.added_time)));
    entries.emplace_back("bandwidth-priority", benc_int(meta.bandwidth_priority));
    entries.emplace_back("corrupt", benc_int(0));
    entries.emplace_back("destination", benc_string(destination));
    entries.emplace_back("done-date", benc_int(static_cast<std::int64_t>(params.completed_time)));
    entries.emplace_back("downloaded", benc_int(params.total_downloaded));
    entries.emplace_back("downloading-time-seconds", benc_int(params.active_time));
    entries.emplace_back("files", benc_string_list(files));
    entries.emplace_back("group", benc_string(meta.group));
    // Internal modes 0 session / 1 global / 2 per-torrent / 3
    // unlimited map to upstream resume modes 0 global / 1 single /
    // 2 unlimited (same mapping rpc_fields uses for the wire).
    auto const upstream_mode = [](int internal) -> std::int64_t {
        return internal == 2 ? 1 : (internal == 3 ? 2 : 0);
    };
    entries.emplace_back("idle-limit", benc_dict({
        {"idle-limit", benc_int(meta.seed_idle_limit)},
        {"idle-mode", benc_int(upstream_mode(meta.seed_idle_mode))},
    }));
    entries.emplace_back("labels", benc_string_list(meta.labels));
    int const max_peers = meta.has_peer_limit ? (meta.peer_limit < 0 ? 65535 : meta.peer_limit) : 65535;
    entries.emplace_back("max-peers", benc_int(max_peers));
    entries.emplace_back("name", benc_string(!meta.name.empty() ? meta.name : info->name()));
    // User intent, not current activity (upstream start_when_stable):
    // queued torrents save unpaused so restore re-starts them and
    // the queue activation re-pauses beyond the limit; verify()
    // torrents save paused, as they were unpaused only to hash.
    bool const resume_paused = [&] {
        std::lock_guard<std::mutex> lock(mutex_);
        bool const in_queue = std::find(download_queue_.begin(), download_queue_.end(), meta.id)
                                  != download_queue_.end()
            || std::find(seed_queue_.begin(), seed_queue_.end(), meta.id) != seed_queue_.end();
        return verify_repause_.contains(meta.id)
            || (bool(params.flags & lt::torrent_flags::paused) && !in_queue);
    }();
    entries.emplace_back("paused", benc_int(resume_paused ? 1 : 0));
    entries.emplace_back("priority", benc_int_list(priority));
    entries.emplace_back("progress", benc_dict({
        {"blocks", benc_string(blocks)},
        {"mtimes", benc_int_list(mtimes)},
        {"pieces", benc_string(pieces)},
    }));
    char ratio_text[32];
    std::snprintf(ratio_text, sizeof(ratio_text), "%.6f", meta.seed_ratio_limit);
    entries.emplace_back("ratio-limit", benc_dict({
        {"ratio-limit", benc_string(ratio_text)},
        {"ratio-mode", benc_int(upstream_mode(meta.seed_ratio_mode))},
    }));
    entries.emplace_back("seeding-time-seconds", benc_int(params.seeding_time));
    entries.emplace_back("sequential_download", benc_int(meta.sequential_download ? 1 : 0));
    entries.emplace_back("sequential_download_from_piece",
                         benc_int(meta.sequential_download
                                      ? std::max(0, meta.sequential_download_from_piece) : 0));
    entries.emplace_back("speed-limit-down",
                         speed_dict(meta.has_download_limit && meta.download_limited,
                                    meta.has_download_limit ? meta.download_limit * 1024 : 0));
    entries.emplace_back("speed-limit-up",
                         speed_dict(meta.has_upload_limit && meta.upload_limited,
                                    meta.has_upload_limit ? meta.upload_limit * 1024 : 0));
    entries.emplace_back("dnd", benc_int_list(dnd));
    entries.emplace_back("uploaded", benc_int(params.total_uploaded));
    // Lower-case hex, the upstream file-name convention.
    std::string resume_name = hash_hex_upper(params.info_hashes.get_best());
    std::transform(resume_name.begin(), resume_name.end(), resume_name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    write_file_atomic(resume_dir_ / (resume_name + ".resume"),
                      benc_dict(std::move(entries)));
}

void TorrentStore::on_store_alert(libtorrent::alert const* alert)
{
    if (auto const* rd = lt::alert_cast<lt::save_resume_data_alert>(alert))
    {
        write_transmission_resume(*rd);
        pending_resumes_.fetch_sub(1);
        return;
    }
    if (lt::alert_cast<lt::save_resume_data_failed_alert>(alert) != nullptr)
    {
        pending_resumes_.fetch_sub(1);
        return;
    }
    // Tracker activity: map the alert's handle back to a store id.
    auto id_for_handle = [this](libtorrent::torrent_handle const& h) -> int {
        // torrent_file() is null for a magnet until metadata arrives;
        // the status hash is available from the start.
        lt::sha1_hash hash;
        if (auto const info = h.torrent_file())
        {
            hash = info->info_hash();
        }
        else
        {
            hash = h.status().info_hashes.get_best();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto const& entry : metas_)
        {
            if (entry.second.has_info_hash && entry.second.info_hash == hash)
            {
                return entry.first;
            }
        }
        return 0;
    };
    auto record = [this, id_for_handle](libtorrent::tracker_alert const* ta,
                                        auto const& apply) {
        if (ta == nullptr)
        {
            return;
        }
        int const id = id_for_handle(ta->handle);
        if (id == 0)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        apply(tracker_times_[{id, ta->tracker_url()}]);
    };
    if (auto const* a = lt::alert_cast<lt::tracker_announce_alert>(alert))
    {
        record(a, [](TrackerTimes& t) {
            apply_announce_start(t, now_epoch_seconds());
        });
    }
    else if (auto const* a = lt::alert_cast<lt::tracker_reply_alert>(alert))
    {
        record(a, [peers = a->num_peers](TrackerTimes& t) {
            apply_announce_reply(t, now_epoch_seconds(), peers);
        });
    }
    else if (auto const* a = lt::alert_cast<lt::tracker_error_alert>(alert))
    {
        // announce_skipped is per listen socket (can_route false for
        // a loopback / LAN socket with no route to the tracker), not
        // a tracker outcome: a public socket may have succeeded, so
        // keep the previous announce_last / succeeded / result.
        // Likewise, an error from a local-only socket (loopback,
        // link-local, 172.16.0.0/12 bridge/docker) -- e.g. "Network
        // unreachable" when the connect fails on that interface -- is
        // per-interface noise, not the tracker outcome: only sockets
        // with an internet route produce a real outcome, and a
        // tracker_reply_alert (recorded unconditionally above, since
        // a reply only comes from a socket that connected) may
        // already have set "Success" from another socket.
        // libtorrent announces from every listen socket, so errors
        // are aggregated per round as a pending error instead of
        // overwriting the outcome directly: a reply supersedes the
        // pending error, and the next announce round flushes it if
        // no reply arrived (e.g. a global-IPv6 socket's "Network is
        // unreachable" must not win over an IPv4 socket's reply).
        if (a->error != lt::errors::announce_skipped
            && !is_local_only_address(a->local_endpoint.address()))
        {
            char const* reason = a->failure_reason();
            std::string result = (reason != nullptr && reason[0] != '\0')
                ? std::string(reason) : a->error.message();
            record(a, [result](TrackerTimes& t) {
                apply_announce_error(t, now_epoch_seconds(), result);
            });
        }
    }
    else if (auto const* a = lt::alert_cast<lt::scrape_reply_alert>(alert))
    {
        record(a, [incomp = a->incomplete, comp = a->complete](TrackerTimes& t) {
            t.scrape_last = now_epoch_seconds();
            t.scrape_succeeded = true;
            t.scrape_peer_count = static_cast<std::int64_t>(incomp) + comp;
        });
    }
    else if (auto const* a = lt::alert_cast<lt::scrape_failed_alert>(alert))
    {
        record(a, [](TrackerTimes& t) {
            t.scrape_last = now_epoch_seconds();
            t.scrape_succeeded = false;
        });
    }
    else if (auto const* a = lt::alert_cast<lt::torrent_added_alert>(alert))
    {
        int const id = id_for_handle(a->handle);
        Settings settings;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            settings = settings_;
        }
        if (id != 0 && settings.script_torrent_added_enabled)
        {
            run_script(settings.script_torrent_added_filename, id);
        }
    }
    else if (auto const* a = lt::alert_cast<lt::torrent_finished_alert>(alert))
    {
        int const id = id_for_handle(a->handle);
        if (id == 0)
        {
            return;
        }
        Settings settings;
        std::filesystem::path current_dir;
        bool do_recheck = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            settings = settings_;
            if (auto const it = metas_.find(id); it != metas_.end())
            {
                current_dir = it->second.download_dir;
            }
            // A finish following a post-completion recheck is the
            // recheck itself finishing: consume the pending marker
            // (whether or not the setting is still enabled) and skip
            // the recheck, so it does not loop.
            bool const recheck_pending = complete_recheck_pending_.erase(id) != 0;
            // verify() re-pauses this torrent on torrent_checked_alert
            // (which fires right after this one): a second recheck
            // would start on a paused torrent and never run.
            do_recheck = !recheck_pending && !verify_repause_.contains(id)
                && settings.torrent_complete_verify_enabled;
            if (do_recheck)
            {
                complete_recheck_pending_.insert(id);
            }
        }
        if (settings.script_torrent_done_enabled)
        {
            run_script(settings.script_torrent_done_filename, id);
        }
        // Torrents that landed in incomplete_dir graduate to
        // download_dir once complete.
        if (settings.incomplete_dir_enabled
            && !settings.incomplete_dir.empty()
            && settings.incomplete_dir != settings.download_dir
            && current_dir == settings.incomplete_dir)
        {
            a->handle.move_storage(settings.download_dir.string());
            std::lock_guard<std::mutex> lock(mutex_);
            if (auto const it = metas_.find(id); it != metas_.end())
            {
                it->second.download_dir = settings.download_dir;
            }
        }
        if (do_recheck)
        {
            a->handle.force_recheck();
        }
    }
    else if (auto const* a = lt::alert_cast<lt::hash_failed_alert>(alert))
    {
        // 2.0.16 names this alert hash_failed_alert (one per piece
        // whose hash check failed); count it for corrupt_ever.
        int const id = id_for_handle(a->handle);
        if (id != 0)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (auto const it = metas_.find(id); it != metas_.end())
            {
                ++it->second.corrupt_ever;
            }
        }
    }
    else if (auto const* a = lt::alert_cast<lt::file_completed_alert>(alert))
    {
        // A file just completed: drop its ".part" suffix (if it has
        // one) without waiting for the next start/pause cycle.
        // clear_partial_file() guards on rename_partial_files.
        clear_partial_file(a->handle, a->index);
    }
    else if (auto const* a = lt::alert_cast<lt::torrent_checked_alert>(alert))
    {
        // The file check just finished (resume-data or full): the
        // state_changed_alert for the same transition may be
        // processed before the check has updated progress, so
        // strip .part here too, once file_progress() is final.
        clear_partial_files(a->handle);
        // verify() unpaused this torrent only for the check: put
        // the pause back now that hashing is done.
        int const id = id_for_handle(a->handle);
        bool repause = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            repause = verify_repause_.erase(id) != 0;
        }
        if (repause)
        {
            a->handle.pause();
            mark_partial_files(a->handle);
            // Drop the cap entry too: refresh_queue_activation() below
            // would otherwise resume the still-checking torrent at
            // once (paused + cap_paused_ means "cap had it"), undoing
            // the re-pause and leaving the verify torrent running.
            std::lock_guard<std::mutex> lock(mutex_);
            cap_paused_.erase(id);
        }
        // A check slot just freed: start the next queued check
        // now instead of waiting for the next sweep (15 s). The
        // cap in refresh_queue_activation() resumes the first
        // remaining checker and re-applies the queue limits.
        refresh_queue_activation();
    }
    else if (auto const* a = lt::alert_cast<lt::state_changed_alert>(alert))
    {
        if ((a->prev_state == lt::torrent_status::checking_files
             || a->prev_state == lt::torrent_status::checking_resume_data)
            && a->state != lt::torrent_status::checking_files
            && a->state != lt::torrent_status::checking_resume_data)
        {
            // The file check just finished, so file_progress() is
            // authoritative again: strip .part from files that
            // turned out complete (mark_partial_files may have
            // renamed them while the check was still pending).
            // Paused torrents land in `paused`, not seeding, so
            // any exit from the checking states counts here.
            clear_partial_files(a->handle);
        }
        if (a->state == lt::torrent_status::seeding
            && a->prev_state != lt::torrent_status::seeding)
        {
            // Belt and braces for downloads that finished without a
            // file_completed_alert for every file.
            clear_partial_files(a->handle);
            int const id = id_for_handle(a->handle);
            Settings settings;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                settings = settings_;
            }
            if (id != 0 && settings.script_torrent_done_seeding_enabled)
            {
                run_script(settings.script_torrent_done_seeding_filename, id);
            }
        }
    }
}

std::map<std::pair<int, std::string>, TrackerTimes> TorrentStore::tracker_times() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return tracker_times_;
}

std::optional<std::int64_t> TorrentStore::idle_seconds_since_activity(int id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto const it = last_activity_.find(id);
    if (it == last_activity_.end())
    {
        return std::nullopt;
    }
    return std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - it->second).count());
}

void TorrentStore::write_torrents_json(std::vector<TorrentMeta> const& snapshot)
{
    if (resume_dir_.empty())
    {
        return;
    }
    // Queue membership by id: a queued torrent paused by the queue
    // (not by the user) saves "paused" as 0, mirroring upstream
    // start_when_stable, so restore re-starts it and the queue
    // activation re-pauses it beyond the limit.
    std::map<int, std::string> queue_by_id;
    std::unordered_set<int> verifying_ids;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int id : download_queue_)
        {
            queue_by_id[id] = "download";
        }
        for (int id : seed_queue_)
        {
            queue_by_id[id] = "seed";
        }
        verifying_ids = verify_repause_;
    }
    nlohmann::json arr = nlohmann::json::array();
    for (auto const& m : snapshot)
    {
        if (!m.has_info_hash)
        {
            continue; // cannot match a resume file
        }
        nlohmann::json j;
        j["hash"] = hash_hex_upper(m.info_hash);
        j["name"] = m.name;
        j["download_dir"] = m.download_dir.string();
        j["queue"] = [&] {
            auto const it = queue_by_id.find(m.id);
            return it == queue_by_id.end() ? std::string{} : it->second;
        }();
        j["paused"] = [&] {
            auto const h = handle(m.id);
            bool const handle_paused = h && bool(h->status().flags & lt::torrent_flags::paused);
            // User intent, not current activity: queued torrents
            // save unpaused (restore re-pauses beyond the limit),
            // verify() torrents save paused (they were unpaused
            // only for the check).
            return verifying_ids.contains(m.id) || (handle_paused && !queue_by_id.contains(m.id));
        }();
        j["labels"] = m.labels;
        j["added_date"] = m.added_date;
        j["bandwidth_priority"] = m.bandwidth_priority;
        j["honors_session_limits"] = m.honors_session_limits;
        j["seed_ratio_limit"] = m.seed_ratio_limit;
        j["seed_ratio_mode"] = m.seed_ratio_mode;
        j["seed_idle_limit"] = m.seed_idle_limit;
        j["seed_idle_mode"] = m.seed_idle_mode;
        j["group"] = m.group;
        j["sequential_download"] = m.sequential_download;
        j["download_limit"] = m.download_limit;
        j["download_limited"] = m.download_limited;
        j["has_download_limit"] = m.has_download_limit;
        j["upload_limit"] = m.upload_limit;
        j["upload_limited"] = m.upload_limited;
        j["has_upload_limit"] = m.has_upload_limit;
        j["peer_limit"] = m.peer_limit;
        j["has_peer_limit"] = m.has_peer_limit;
        j["corrupt_ever"] = m.corrupt_ever;
        j["edit_date"] = m.edit_date;
        j["start_date"] = m.start_date;
        j["source"] = m.source;
        j["torrent_file"] = m.torrent_file.string();
        j["sequential_download_from_piece"] = m.sequential_download_from_piece;
        arr.push_back(std::move(j));
    }
    std::error_code ec;
    std::filesystem::create_directories(resume_dir_, ec);
    write_file_atomic(resume_dir_ / "torrents.json", arr.dump(2) + '\n');
}

void TorrentStore::save_resume_all()
{
    if (resume_dir_.empty())
    {
        return;
    }
    auto const handles = all_handles();
    pending_resumes_.store(static_cast<int>(handles.size()));
    for (auto const& h : handles)
    {
        // only_if_modified skips torrents unchanged since the last
        // save (progress / state / counters / config), so the
        // periodic sweep pass is cheap for idle libraries.
        h.save_resume_data(lt::torrent_handle::only_if_modified);
    }
    // Bounded wait for the alerts (Engine alert thread writes files).
    // 30 s, not 5: ~2000 torrents write their resume data in the
    // background, and a shorter cap left some torrents on the
    // previous run's resume after a shutdown.
    for (int i = 0; i < 600 && pending_resumes_.load() > 0; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    if (pending_resumes_.load() > 0)
    {
        std::cerr << "save_resume_all: " << pending_resumes_.load()
                  << " resume writes still pending after 30 s\n";
    }
    write_torrents_json(metas()); // snapshot, no lock held while probing handles
    save_stats();
}

bool TorrentStore::apply_part_probe(lt::torrent_info const& ti,
                                    lt::add_torrent_params& params,
                                    std::string const& destination)
{
    // Older resumes recorded plain names even when the disk holds
    // .part ones (the writer missed renamed_files). Probe: a
    // missing plain file with a .part sibling gets the rename,
    // or the restore reports 0% and re-downloads everything.
    bool const partial_naming = [&] {
        std::lock_guard<std::mutex> lock(mutex_);
        return settings_.rename_partial_files;
    }();
    bool const need_probe = part_probe_needed(ti, params);
    if (!partial_naming || destination.empty() || !need_probe)
    {
        return false;
    }
    // Stat only the incomplete files (complete ones are skipped in
    // the loops below). A recursive walk of the shared tree cost
    // seconds per 10k-file torrent for a handful of incomplete
    // files; stats scale with the incomplete count, not with
    // directory size.
    // Stale .part renames: the resume `files` list may still name
    // files .part while the disk holds the plain versions (renamed
    // back after a check). Looking for .part then finds nothing and
    // the torrent reports 0% forever. Drop the rename when the
    // plain file is there and the .part twin is not.
    for (auto it = params.renamed_files.begin(); it != params.renamed_files.end();)
    {
        auto const renamed = it->second;
        if (!ends_with_part(renamed))
        {
            // User renames (torrent-rename-path) survive restarts:
            // only .part renames are auto-managed.
            ++it;
            continue;
        }
        if (file_complete_in(ti, params, it->first))
        {
            // Complete files are plain-named by construction; the
            // .part twin is gone without touching disk.
            it = params.renamed_files.erase(it);
            continue;
        }
        auto const plain_name = renamed.substr(0, renamed.size() - 5);
        bool plain_exists = false;
        bool part_exists = false;
        {
            std::error_code pec;
            std::filesystem::path const plain =
                std::filesystem::path(destination) / plain_name;
            plain_exists = std::filesystem::is_regular_file(plain, pec);
            std::filesystem::path const part(plain.string() + ".part");
            part_exists = std::filesystem::is_regular_file(part, pec);
        }
        if (plain_exists && !part_exists)
        {
            it = params.renamed_files.erase(it);
        }
        else
        {
            ++it;
        }
    }
    for (int i = 0; i < ti.num_files(); ++i)
    {
        if (params.renamed_files.contains(lt::file_index_t(i))
            || file_complete_in(ti, params, lt::file_index_t(i)))
        {
            continue;
        }
        auto const base_name = ti.files().file_path(lt::file_index_t(i), "");
        if (base_name.empty() || ends_with_part(base_name))
        {
            continue;
        }
        bool plain_exists = false;
        bool part_exists = false;
        {
            std::error_code pec;
            std::filesystem::path const plain =
                std::filesystem::path(destination) / base_name;
            plain_exists = std::filesystem::is_regular_file(plain, pec);
            if (!plain_exists)
            {
                std::filesystem::path const part(plain.string() + ".part");
                part_exists = std::filesystem::is_regular_file(part, pec);
            }
        }
        if (!plain_exists && part_exists)
        {
            params.renamed_files[lt::file_index_t(i)] = base_name + ".part";
        }
    }
    return true;
}

void TorrentStore::run_pending_probes()
{
    auto pending = std::move(pending_probes_);
    pending_probes_.clear();
    for (auto const& job : pending)
    {
        std::ifstream in(job.resume_path, std::ios::binary);
        std::vector<char> buf((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
        if (buf.empty())
        {
            continue;
        }
        lt::error_code bec;
        lt::bdecode_node root = lt::bdecode(buf, bec);
        if (bec || !root)
        {
            continue;
        }
        std::filesystem::path const torrent_file =
            job.resume_path.parent_path().parent_path()
            / "torrents" / (job.resume_path.stem().string() + ".torrent");
        std::error_code tec;
        if (!std::filesystem::is_regular_file(torrent_file, tec))
        {
            continue;
        }
        std::ifstream tin(torrent_file, std::ios::binary);
        std::vector<char> bytes((std::istreambuf_iterator<char>(tin)),
                                std::istreambuf_iterator<char>());
        if (bytes.empty())
        {
            continue;
        }
        lt::error_code ec;
        lt::torrent_info ti(bytes.data(), static_cast<int>(bytes.size()), ec);
        if (ec)
        {
            continue;
        }
        lt::add_torrent_params params;
        if (auto const progress = root.dict_find_dict("progress"))
        {
            apply_transmission_progress(params, ti, progress);
        }
        // Rebuild the initial renamed_files exactly as phase 1 did,
        // so the probe diff can be applied as rename_file calls.
        if (auto const saved_files = root.dict_find_list("files");
            saved_files && saved_files.list_size() == ti.num_files())
        {
            for (int i = 0; i < ti.num_files(); ++i)
            {
                auto const saved = saved_files.list_string_value_at(i);
                if (!saved.empty()
                    && std::string(saved) != ti.files().file_path(lt::file_index_t(i), ""))
                {
                    params.renamed_files[lt::file_index_t(i)] = std::string(saved);
                }
            }
        }
        // Mirror phase 1: complete .part renames were dropped
        // before add_torrent, so the handle never had them.
        for (auto it = params.renamed_files.begin(); it != params.renamed_files.end();)
        {
            if (file_complete_in(ti, params, it->first) && ends_with_part(it->second))
            {
                it = params.renamed_files.erase(it);
            }
            else
            {
                ++it;
            }
        }
        auto const initial_renamed = params.renamed_files;
        if (!apply_part_probe(ti, params, job.destination))
        {
            continue;
        }
        auto const handle = engine_.session().find_torrent(job.hash);
        if (!handle.is_valid())
        {
            continue;
        }
        auto const desired_name = [&](lt::file_index_t index) {
            auto const found = params.renamed_files.find(index);
            return found != params.renamed_files.end()
                ? found->second
                : ti.files().file_path(index, "");
        };
        auto const initial_name = [&](lt::file_index_t index) {
            auto const found = initial_renamed.find(index);
            return found != initial_renamed.end()
                ? found->second
                : ti.files().file_path(index, "");
        };
        std::set<lt::file_index_t> touched;
        for (auto const& [index, _] : initial_renamed)
        {
            touched.insert(index);
        }
        for (auto const& [index, _] : params.renamed_files)
        {
            touched.insert(index);
        }
        for (auto const index : touched)
        {
            if (desired_name(index) != initial_name(index))
            {
                handle.rename_file(index, desired_name(index));
            }
        }
    }
}

bool TorrentStore::restore_transmission_resume(lt::bdecode_node const& root,
                                               std::filesystem::path const& resume_path,
                                               bool probe_now)
{
    auto leg_prev = std::chrono::steady_clock::now();
    std::int64_t leg_load = 0, leg_progress = 0, leg_probe = 0, leg_add = 0;
    std::int64_t leg_setters = 0, leg_start = 0;
    auto const leg_mark = [&](std::int64_t& acc) {
        auto const now = std::chrono::steady_clock::now();
        acc += std::chrono::duration_cast<std::chrono::milliseconds>(now - leg_prev).count();
        leg_prev = now;
    };
    auto const leg_report = [&] {
        std::int64_t const total = leg_load + leg_progress + leg_probe + leg_add
            + leg_setters + leg_start;
        if (total > 2000)
        {
            std::cerr << "legacy slow: " << resume_path.filename().string()
                      << " total=" << total << " load=" << leg_load
                      << " progress=" << leg_progress << " probe=" << leg_probe
                      << " add=" << leg_add << " setters=" << leg_setters
                      << " start=" << leg_start << '\n';
        }
    };
    std::string const destination = root.dict_find_string("destination")
        ? root.dict_find_string("destination").string_value().to_string()
        : std::string{};
    if (destination.empty())
    {
        return false;
    }
    std::filesystem::path const torrent_file = resume_path.parent_path().parent_path()
        / "torrents" / (resume_path.stem().string() + ".torrent");
    if (!std::filesystem::is_regular_file(torrent_file))
    {
        return false;
    }
    std::ifstream in(torrent_file, std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
    if (bytes.empty())
    {
        return false;
    }
    lt::error_code ec;
    lt::torrent_info ti(bytes.data(), static_cast<int>(bytes.size()), ec);
    if (ec)
    {
        return false;
    }
    leg_mark(leg_load);

    lt::add_torrent_params params;
    params.ti = std::make_shared<lt::torrent_info>(ti); // torrent_info has no move ctor
    params.info_hashes = ti.info_hashes();
    params.save_path = destination;
    bool const paused = root.dict_find_int_value("paused", 1) != 0;
    if (paused)
    {
        params.flags |= lt::torrent_flags::paused;
    }
    else
    {
        params.flags &= ~lt::torrent_flags::paused;
    }
    params.flags &= ~lt::torrent_flags::auto_managed;
    params.flags &= ~lt::torrent_flags::duplicate_is_error;
    if (auto const progress = root.dict_find_dict("progress"))
    {
        apply_transmission_progress(params, ti, progress);
        bool const full_verify = [&] {
            std::lock_guard<std::mutex> lock(mutex_);
            return settings_.torrent_added_verify_mode == "full";
        }();
        if (full_verify)
        {
            // Ignore resume progress: libtorrent rechecks all files on add.
            params.have_pieces.clear();
            params.unfinished_pieces.clear();
        }
        else if (params.have_pieces.empty() && params.unfinished_pieces.empty())
        {
            // A completed torrent whose resume lost its pieces bitfield
            // (saved before the first file check finished) would
            // otherwise re-hash every file on each restart; paused
            // ones never even start the check, so it repeats forever.
            // seed_mode trusts the resume and verifies only file
            // sizes, falling back to a full check on a short file.
            std::int64_t const total = ti.total_size();
            if (total > 0
                && (root.dict_find_int_value("done-date", 0) != 0
                    || root.dict_find_int_value("downloaded", 0) >= total))
            {
                params.flags |= lt::torrent_flags::seed_mode;
            }
        }
    }
    // File priorities: `dnd` (do-not-download) beats `priority`
    // (-1 low / 0 normal / 1 high), mirroring set_file_priority.
    if (auto const dnd = root.dict_find_list("dnd"); dnd && dnd.list_size() == ti.num_files())
    {
        std::vector<lt::download_priority_t> priorities;
        priorities.reserve(static_cast<std::size_t>(ti.num_files()));
        auto const priority_list = root.dict_find_list("priority");
        for (int i = 0; i < ti.num_files(); ++i)
        {
            if (dnd.list_int_value_at(i) != 0)
            {
                priorities.push_back(lt::dont_download);
            }
            else if (priority_list && i < priority_list.list_size())
            {
                priorities.push_back(transmission_to_libtorrent_priority(
                    priority_list.list_int_value_at(i)));
            }
            else
            {
                priorities.push_back(lt::default_priority);
            }
        }
        params.file_priorities = std::move(priorities);
    }
    // Renamed files (e.g. .part suffixes left by a pause): the
    // resume `files` list holds the on-disk names, so apply any
    // difference from the .torrent layout or the restore would
    // look for plain names and report 0% until a full recheck.
    if (auto const saved_files = root.dict_find_list("files");
        saved_files && saved_files.list_size() == ti.num_files())
    {
        for (int i = 0; i < ti.num_files(); ++i)
        {
            auto const saved = saved_files.list_string_value_at(i);
            if (!saved.empty()
                && std::string(saved) != ti.files().file_path(lt::file_index_t(i), ""))
            {
                params.renamed_files[lt::file_index_t(i)] = std::string(saved);
            }
        }
    }
    leg_mark(leg_progress);
    bool defer_start = false;
    if (probe_now)
    {
        apply_part_probe(ti, params, destination);
    }
    else
    {
        // Complete files are plain-named by construction: drop
        // their stale .part renames in memory, no disk access.
        // User renames (torrent-rename-path) are not .part names
        // and must survive the restart.
        for (auto it = params.renamed_files.begin(); it != params.renamed_files.end();)
        {
            if (file_complete_in(ti, params, it->first) && ends_with_part(it->second))
            {
                it = params.renamed_files.erase(it);
            }
            else
            {
                ++it;
            }
        }
        if (part_probe_needed(ti, params) && !probe_exempt(root, ti, params))
        {
            // Probe deferred: the list loads first, then
            // run_pending_probes() fixes .part names on the handles.
            pending_probes_.push_back(
                {ti.info_hashes().get_best(), destination, resume_path});
            // Add paused and start only after the probe: an unpaused
            // add with the wrong (plain) names would already write
            // fresh plain files over the data still in *.part.
            defer_start = !paused;
            if (defer_start)
            {
                params.flags |= lt::torrent_flags::paused;
            }
        }
    }
    leg_mark(leg_probe);
    if (!params.renamed_files.empty())
    {
        std::cerr << "restore probe: "
                  << (root.dict_find_string("name")
                          ? root.dict_find_string("name").string_value().to_string()
                          : std::string{"?"})
                  << " renamed_files=" << params.renamed_files.size() << '\n';
    }
    // Totals / times and direct handle limits, in native units.
    params.total_uploaded = root.dict_find_int_value("uploaded", 0);
    params.total_downloaded = root.dict_find_int_value("downloaded", 0);
    params.added_time = static_cast<std::time_t>(root.dict_find_int_value("added-date", 0));
    params.completed_time = static_cast<std::time_t>(root.dict_find_int_value("done-date", 0));
    params.seeding_time = static_cast<int>(root.dict_find_int_value("seeding-time-seconds", 0));
    params.active_time = static_cast<int>(root.dict_find_int_value("downloading-time-seconds", 0));
    int const max_peers = root.dict_find_int_value("max-peers", -1);
    params.max_connections = max_peers == 65535 ? -1 : max_peers;
    auto apply_speed_limit = [&](char const* key, int& target) {
        if (auto const limit = root.dict_find_dict(key))
        {
            if (limit.dict_find_int_value("use-speed-limit", 0) != 0)
            {
                target = static_cast<int>(limit.dict_find_int_value("speed-Bps", -1));
            }
        }
    };
    apply_speed_limit("speed-limit-down", params.download_limit);
    apply_speed_limit("speed-limit-up", params.upload_limit);

    lt::error_code add_ec;
    auto const added = engine_.session().add_torrent(std::move(params), add_ec);
    leg_mark(leg_add);
    if (add_ec || !added.is_valid())
    {
        return false;
    }
    TorrentMeta meta;
    meta.id = 0; // assigned below
    lt::torrent_status st = added.status();
    meta.info_hash = st.info_hashes.get_best();
    meta.has_info_hash = true;
    meta.name = root.dict_find_string("name")
        ? root.dict_find_string("name").string_value().to_string()
        : added.name();
    meta.download_dir = destination;
    meta.added_date = root.dict_find_int_value("added-date", 0);
    meta.source = "file";
    meta.torrent_file = torrent_file;
    int id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        id = next_id_++;
        meta.id = id;
        metas_.emplace(id, std::move(meta));
        if (defer_start)
        {
            // Started by restore_resume() after run_pending_probes().
            deferred_starts_.insert(id);
        }
        // Restoring is not adding: files_added_ counts only
        // torrents added this session, else it grows by N per restart.
    }
    // Own state from the resume dict (setters take the lock themselves).
    if (auto const labels = root.dict_find_list("labels"))
    {
        std::vector<std::string> parsed;
        for (std::size_t i = 0; i < static_cast<std::size_t>(labels.list_size()); ++i)
        {
            parsed.push_back(labels.list_string_value_at(i).to_string());
        }
        set_labels(id, parsed);
    }
    set_bandwidth_priority(id, static_cast<int>(root.dict_find_int_value("bandwidth-priority", 0)));
    set_group(id, root.dict_find_string("group")
                    ? root.dict_find_string("group").string_value().to_string()
                    : std::string{});
    // Upstream resume modes 0 global / 1 single / 2 unlimited
    // map to internal 0 session / 2 per-torrent / 3 unlimited.
    auto const to_internal_mode = [](std::int64_t upstream) -> int {
        return upstream == 1 ? 2 : (upstream == 2 ? 3 : 0);
    };
    if (auto const ratio = root.dict_find_dict("ratio-limit"))
    {
        // Transmission stores ratio-limit as a decimal string.
        double limit = -1.0;
        if (auto const value = ratio.dict_find_string("ratio-limit"))
        {
            try
            {
                limit = std::stod(value.string_value().to_string());
            }
            catch (...)
            {
            }
        }
        set_seed_ratio(id, limit,
                       to_internal_mode(ratio.dict_find_int_value("ratio-mode", 0)));
    }
    if (auto const idle = root.dict_find_dict("idle-limit"))
    {
        set_seed_idle(id, static_cast<int>(idle.dict_find_int_value("idle-limit", -1)),
                      to_internal_mode(idle.dict_find_int_value("idle-mode", 0)));
    }
    if (auto const limit = root.dict_find_dict("speed-limit-down"))
    {
        if (limit.dict_find_int_value("use-speed-limit", 0) != 0)
        {
            set_download_limit(id, static_cast<int>(limit.dict_find_int_value("speed-Bps", 0)) / 1024,
                               true);
        }
    }
    if (auto const limit = root.dict_find_dict("speed-limit-up"))
    {
        if (limit.dict_find_int_value("use-speed-limit", 0) != 0)
        {
            set_upload_limit(id, static_cast<int>(limit.dict_find_int_value("speed-Bps", 0)) / 1024,
                             true);
        }
    }
    bool const sequential = root.dict_find_int_value("sequential_download", 0) != 0;
    if (sequential)
    {
        set_sequential_download(id, true);
        set_sequential_download_from_piece(
            id, static_cast<int>(root.dict_find_int_value("sequential_download_from_piece", -1)));
    }
    leg_mark(leg_setters);
    if (!paused && !defer_start)
    {
        start_one(id);
    }
    leg_mark(leg_start);
    leg_report();
    return true;
}

void TorrentStore::restore_resume()
{
    if (resume_dir_.empty() || !engine_.running())
    {
        return;
    }
    pending_probes_.clear();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        deferred_starts_.clear();
        cap_paused_.clear();
        verify_repause_.clear();
        complete_recheck_pending_.clear();
    }
    // Periodically re-apply the queue / check caps while restoring:
    // start_one() resumes every unpaused torrent, and without an
    // intervening refresh hundreds would hash at once on the disk
    // threads and the restore would crawl on USB disks.
    std::size_t restored_since_refresh = 0;
    std::int64_t timing_legacy = 0, timing_decode = 0, timing_add = 0;
    std::int64_t timing_setters = 0, timing_start = 0, timing_refresh = 0;
    std::int64_t timing_total = 0;
    std::size_t timing_processed = 0;
    auto const maybe_refresh = [&] {
        if (++restored_since_refresh >= 64)
        {
            restored_since_refresh = 0;
            auto const rt0 = std::chrono::steady_clock::now();
            refresh_queue_activation();
            timing_refresh += std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - rt0).count();
        }
    };
    // Own-state sidecar, matched by hash after re-adding.
    nlohmann::json saved;
    {
        std::ifstream in(resume_dir_ / "torrents.json");
        if (in)
        {
            try
            {
                in >> saved;
            }
            catch (...)
            {
                saved = nlohmann::json::array();
            }
        }
    }
    std::error_code ec;
    // Queue order saved by the previous run (queue.json); restored
    // after the resume loop, since restore enqueues in directory
    // order. Ids are only meaningful within this run: stale ones
    // (removed torrents) are dropped by the membership check.
    std::vector<int> saved_download_queue;
    std::vector<int> saved_seed_queue;
    {
        std::ifstream in(resume_dir_.parent_path() / "queue.json");
        if (in)
        {
            try
            {
                nlohmann::json doc;
                in >> doc;
                if (doc.is_object())
                {
                    auto const collect = [](nlohmann::json const& doc, char const* key,
                                            std::vector<int>& out) {
                        if (doc.contains(key) && doc.at(key).is_array())
                        {
                            for (auto const& v : doc.at(key))
                            {
                                if (v.is_number_integer())
                                {
                                    out.push_back(v.get<int>());
                                }
                            }
                        }
                    };
                    collect(doc, "download", saved_download_queue);
                    collect(doc, "seed", saved_seed_queue);
                }
            }
            catch (...)
            {
            }
        }
    }
    // Hash stems already restored (resume files are named by hash),
    // so a legacy Transmission config does not double-add torrents
    // this store already has in its own resume format.
    std::set<std::string> seen_hashes;
    auto const lowercased = [](std::string value) {
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return value;
    };
    auto process_resume_file = [&](std::filesystem::path const& resume_path) {
        auto pt_prev = std::chrono::steady_clock::now();
        auto const mark = [&](std::int64_t& acc) {
            auto const now = std::chrono::steady_clock::now();
            acc += std::chrono::duration_cast<std::chrono::milliseconds>(now - pt_prev).count();
            pt_prev = now;
        };
        if (resume_path.extension() != ".resume")
        {
            return;
        }
        std::ifstream in(resume_path, std::ios::binary);
        std::vector<char> buf((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
        if (buf.empty())
        {
            return;
        }
        lt::error_code bec;
        lt::bdecode_node root = lt::bdecode(buf, bec);
        if (bec || !root)
        {
            return;
        }
        if (root.dict_find_string("destination") && root.dict_find_list("files")
            && !root.dict_find_string("file-format"))
        {
            // Legacy upstream Transmission resume.
            if (!seen_hashes.insert(lowercased(resume_path.stem().string())).second)
            {
                return;
            }
            restore_transmission_resume(root, resume_path, false);
            mark(timing_legacy);
            return;
        }
        seen_hashes.insert(lowercased(resume_path.stem().string()));
        lt::add_torrent_params params = lt::read_resume_data(root, bec);
        if (bec || !(params.info_hashes.has_v1() || params.info_hashes.has_v2()))
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (settings_.torrent_added_verify_mode == "full")
            {
                // Ignore resume progress: libtorrent rechecks all files on add.
                params.have_pieces.clear();
                if (!params.unfinished_pieces.empty())
                {
                    params.unfinished_pieces.clear();
                }
            }
        }
        if (!params.ti)
        {
            // Resume data carries no metainfo: reload the .torrent
            // (saved copy in the resume dir, or the legacy
            // <config>/torrents/<hash>.torrent) so files / trackers
            // are available without waiting for metadata.
            std::error_code tec;
            std::optional<lt::torrent_info> loaded;
            auto try_load = [&](std::filesystem::path const& candidate) {
                if (!std::filesystem::is_regular_file(candidate, tec))
                {
                    return false;
                }
                std::ifstream tin(candidate, std::ios::binary);
                std::vector<char> bytes((std::istreambuf_iterator<char>(tin)),
                                        std::istreambuf_iterator<char>());
                if (bytes.empty())
                {
                    return false;
                }
                lt::error_code lec;
                loaded.emplace(bytes.data(), static_cast<int>(bytes.size()), lec);
                return !lec;
            };
            std::string torrent_name = hash_hex_upper(params.info_hashes.get_best());
            std::transform(torrent_name.begin(), torrent_name.end(), torrent_name.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (try_load(resume_dir_ / (torrent_name + ".torrent"))
                || try_load(resume_path.parent_path().parent_path() / "torrents"
                            / (resume_path.stem().string() + ".torrent")))
            {
                params.ti = std::make_shared<lt::torrent_info>(*loaded);
                params.info_hashes = loaded->info_hashes();
            }
        }
        params.flags &= ~lt::torrent_flags::auto_managed;
        params.flags &= ~lt::torrent_flags::duplicate_is_error;
        mark(timing_decode);
        lt::error_code add_ec;
        auto const added = engine_.session().add_torrent(std::move(params), add_ec);
        mark(timing_add);
        if (add_ec || !added.is_valid())
        {
            return;
        }
        // Register meta (info_hashes were moved into add_torrent;
        // recover the hash via status). The sidecar below supplies
        // the name/download_dir for magnets without metadata.
        TorrentMeta meta;
        lt::torrent_status st = added.status();
        meta.info_hash = st.info_hashes.get_best();
        meta.has_info_hash = true;
        meta.name = added.name();
        meta.download_dir = st.save_path.empty()
            ? std::filesystem::path() : std::filesystem::path(st.save_path);
        int id = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            id = next_id_++;
            meta.id = id;
            metas_.emplace(id, std::move(meta));
            // Restoring is not adding (see restore_transmission_resume).
        }
        // Apply own state from the sidecar.
        if (saved.is_array())
        {
            for (auto const& j : saved)
            {
                if (!j.is_object()
                    || j.value("hash", std::string{}) != hash_hex_upper(st.info_hashes.get_best()))
                {
                    continue;
                }
                if (meta.name.empty())
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (auto const it = metas_.find(id); it != metas_.end())
                    {
                        it->second.name = j.value("name", std::string{});
                    }
                }
                set_labels(id, j.value("labels", std::vector<std::string>{}));
                set_bandwidth_priority(id, j.value("bandwidth_priority", 0));
                set_honors_session_limits(id, j.value("honors_session_limits", true));
                set_seed_ratio(id, j.value("seed_ratio_limit", -1.0),
                               j.value("seed_ratio_mode", 0));
                set_seed_idle(id, j.value("seed_idle_limit", -1),
                              j.value("seed_idle_mode", 0));
                set_group(id, j.value("group", std::string{}));
                set_sequential_download(id, j.value("sequential_download", false));
                if (j.value("has_download_limit", false))
                {
                    set_download_limit(id, j.value("download_limit", -1),
                                       j.value("download_limited", false));
                }
                if (j.value("has_upload_limit", false))
                {
                    set_upload_limit(id, j.value("upload_limit", -1),
                                     j.value("upload_limited", false));
                }
                if (j.value("has_peer_limit", false))
                {
                    set_peer_limit(id, j.value("peer_limit", 0));
                }
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (auto const it = metas_.find(id); it != metas_.end())
                    {
                        it->second.added_date = j.value("added_date", std::int64_t{0});
                        it->second.corrupt_ever = j.value("corrupt_ever", std::int64_t{0});
                        it->second.edit_date = j.value("edit_date", std::int64_t{0});
                        it->second.start_date = j.value("start_date", std::int64_t{0});
                        it->second.source = j.value("source", std::string{});
                        if (!j.value("torrent_file", std::string{}).empty())
                        {
                            it->second.torrent_file = j.value("torrent_file", std::string{});
                        }
                        if (!j.value("download_dir", std::string{}).empty())
                        {
                            it->second.download_dir = j.value("download_dir", std::string{});
                        }
                    }
                }
                // Via the setter (not a direct assignment) so the
                // piece deadlines are applied too; sequential was
                // already restored by set_sequential_download() above.
                set_sequential_download_from_piece(
                    id, j.value("sequential_download_from_piece", -1));
                break;
            }
        }
        mark(timing_setters);
        // Paused flag came from the resume params; re-apply the
        // queue membership for active torrents.
        if (!bool(st.flags & lt::torrent_flags::paused))
        {
            start_one(id);
        }
        mark(timing_start);
    };
    for (auto const& entry : std::filesystem::directory_iterator(resume_dir_, ec))
    {
        if (entry.is_regular_file())
        {
            auto const restore_t0 = std::chrono::steady_clock::now();
            process_resume_file(entry.path());
            auto const restore_dt = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - restore_t0).count();
            timing_total += restore_dt;
            if (++timing_processed % 200 == 0)
            {
                std::cerr << "restore timing: processed=" << timing_processed
                          << " total_ms=" << timing_total
                          << " legacy=" << timing_legacy
                          << " decode=" << timing_decode
                          << " add=" << timing_add
                          << " setters=" << timing_setters
                          << " start=" << timing_start
                          << " refresh=" << timing_refresh << '\n';
            }
            if (restore_dt > 2000)
            {
                std::cerr << "restore slow: " << entry.path().filename().string()
                          << " " << restore_dt << " ms\n";
            }
            maybe_refresh();
        }
    }
    // Adopt a legacy upstream config next to this one (e.g.
    // ~/.config/transmission-daemon when this store lives in
    // ~/.config/transmission-lt/resume) on first start.
    std::filesystem::path const config_dir = resume_dir_.parent_path();
    if (!config_dir.filename().empty() && config_dir.filename() != "transmission-daemon")
    {
        std::filesystem::path const legacy = config_dir.parent_path()
            / "transmission-daemon" / "resume";
        if (std::filesystem::is_directory(legacy))
        {
            for (auto const& entry : std::filesystem::directory_iterator(legacy, ec))
            {
                if (entry.is_regular_file())
                {
                    process_resume_file(entry.path());
                    maybe_refresh();
                }
            }
        }
    }
    // The list is loaded by now: fix .part names on the handles
    // (the probe deferred from phase 1). Torrents whose checks
    // were started by add_torrent show as waiting/checking via the
    // check cap in refresh_queue_activation() below.
    run_pending_probes();
    // Now that .part names are right, start the torrents phase 1
    // added paused for the deferred probe.
    {
        std::set<int> deferred;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            deferred.swap(deferred_starts_);
        }
        for (int const id : deferred)
        {
            start_one(id);
        }
    }
    // Re-queue torrents the sidecar recorded as queued but which
    // came back paused: start_one() only enqueued the resumed
    // ones, so queue-waiting torrents (paused by the queue, not
    // by the user) would otherwise lose their slot and show as
    // stopped. refresh_queue_activation() below resumes the
    // first `limit` and pauses the rest again.
    if (saved.is_array())
    {
        for (auto const& m : metas())
        {
            if (!m.has_info_hash)
            {
                continue;
            }
            std::string queue;
            for (auto const& j : saved)
            {
                if (j.is_object()
                    && j.value("hash", std::string{}) == hash_hex_upper(m.info_hash))
                {
                    queue = j.value("queue", std::string{});
                    break;
                }
            }
            if (queue != "seed" && queue != "download")
            {
                continue;
            }
            std::lock_guard<std::mutex> lock(mutex_);
            bool const already = std::find(download_queue_.begin(), download_queue_.end(), m.id)
                    != download_queue_.end()
                || std::find(seed_queue_.begin(), seed_queue_.end(), m.id) != seed_queue_.end();
            if (!already)
            {
                enqueue_locked(m.id, queue == "seed");
            }
        }
    }
    // Restore the saved queue order: restore enqueued in
    // directory order, so re-place ids in the order queue.json
    // recorded, keeping each id in the queue it was restored
    // into (a torrent that finished downloading meanwhile stays
    // in the download queue). Ids not in the saved file keep
    // their restore order, appended after the saved ones.
    if (!saved_download_queue.empty() || !saved_seed_queue.empty())
    {
        std::vector<int> current_download;
        std::vector<int> current_seed;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            current_download = download_queue_;
            current_seed = seed_queue_;
            download_queue_.clear();
            seed_queue_.clear();
            std::set<int> placed;
            auto const in_queue = [](std::vector<int> const& queue, int id) {
                return std::find(queue.begin(), queue.end(), id) != queue.end();
            };
            auto const place = [&](int id, bool seed_queue) {
                if (placed.count(id) == 0
                    && in_queue(seed_queue ? current_seed : current_download, id))
                {
                    placed.insert(id);
                    enqueue_locked(id, seed_queue);
                }
            };
            for (int id : saved_download_queue)
            {
                place(id, false);
            }
            for (int id : saved_seed_queue)
            {
                place(id, true);
            }
            for (int id : current_download)
            {
                place(id, false);
            }
            for (int id : current_seed)
            {
                place(id, true);
            }
        }
    }
    // Restore enqueued via start_one() without refreshing; apply the
    // queue limits once now instead of once per restored torrent.
    refresh_queue_activation();
    // Torrents restored paused never pass through a start/pause
    // cycle, so their .part files (renamed while a previous check
    // was still pending) would linger: strip them once here.
    if (rename_partial_files_enabled())
    {
        // Only paused ones need it: resumed torrents already went
        // through start_one()'s clear_partial_files().
        for (auto const& handle : all_handles())
        {
            if (handle.status().flags & lt::torrent_flags::paused)
            {
                clear_partial_files(handle);
            }
        }
    }
}

// --- blocklist (M4) ----------------------------------------------------------

std::size_t TorrentStore::load_blocklist_file(std::filesystem::path const& path)
{
    std::ifstream in(path);
    if (!in)
    {
        return 0;
    }
    lt::ip_filter filter;
    std::size_t count = 0;
    std::string line;
    while (std::getline(in, line))
    {
        // Skip the leading count line and blank lines.
        if (line.empty() || (line.find('.') == std::string::npos && line.find('-') == std::string::npos))
        {
            continue;
        }
        std::size_t const dash = line.find('-');
        if (dash == std::string::npos)
        {
            continue;
        }
        lt::error_code ec1, ec2;
        auto const first_s = line.substr(0, dash);
        auto const last_s = line.substr(dash + 1);
        if (first_s.find(':') == std::string::npos
            && last_s.find(':') == std::string::npos)
        {
            auto const first = lt::make_address_v4(first_s, ec1);
            auto const last = lt::make_address_v4(last_s, ec2);
            if (ec1 || ec2)
            {
                continue;
            }
            filter.add_rule(first, last, lt::ip_filter::blocked);
            ++count;
        }
        else
        {
            auto const first = lt::make_address_v6(first_s, ec1);
            auto const last = lt::make_address_v6(last_s, ec2);
            if (ec1 || ec2)
            {
                continue;
            }
            filter.add_rule(first, last, lt::ip_filter::blocked);
            ++count;
        }
    }
    if (count > 0)
    {
        engine_.session().set_ip_filter(filter);
        blocklist_count_ = count;
        blocklist_updated_ = now_epoch_seconds();
    }
    return count;
}

std::int64_t TorrentStore::blocklist_updated() const
{
    return blocklist_updated_;
}

std::size_t TorrentStore::blocklist_size() const
{
    return blocklist_count_;
}

std::optional<std::string> TorrentStore::fetch_url(std::string const& url,
                                                   std::string const& ca_file)
{
    bool const tls = url.rfind("https://", 0) == 0;
    std::string const scheme = tls ? "https://" : "http://";
    if (url.rfind(scheme, 0) != 0)
    {
        return std::nullopt;
    }
    std::string const rest = url.substr(scheme.size());
    std::size_t const slash = rest.find('/');
    std::string const hostport = slash == std::string::npos ? rest : rest.substr(0, slash);
    std::string const path = slash == std::string::npos ? "/" : rest.substr(slash);
    std::string const host = hostport.substr(0, hostport.find(':'));
    std::string port_str = tls ? "443" : "80";
    if (auto const colon = hostport.find(':'); colon != std::string::npos)
    {
        port_str = hostport.substr(colon + 1);
    }
    if (host.empty() || hostport.empty())
    {
        return std::nullopt;
    }

#if defined(_WIN32)
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    using sock_t = SOCKET;
    constexpr sock_t kBadSock = INVALID_SOCKET;
    auto const close_sock = [](sock_t s) { ::closesocket(s); };
#else
    using sock_t = int;
    constexpr sock_t kBadSock = -1;
    auto const close_sock = [](sock_t s) { ::close(s); };
#endif

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* results = nullptr;
    if (::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &results) != 0
        || results == nullptr)
    {
        return std::nullopt;
    }
    sock_t sock = kBadSock;
    for (addrinfo* ai = results; ai != nullptr; ai = ai->ai_next)
    {
        sock = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock != kBadSock && ::connect(sock, ai->ai_addr, ai->ai_addrlen) == 0)
        {
            break;
        }
        if (sock != kBadSock)
        {
            close_sock(sock);
        }
        sock = kBadSock;
    }
    ::freeaddrinfo(results);
    if (sock == kBadSock)
    {
        return std::nullopt;
    }
    timeval timeout{};
    timeout.tv_sec = 10;
    ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO,
                 reinterpret_cast<char const*>(&timeout), sizeof(timeout));

    SSL* ssl = nullptr;
    SSL_CTX* ctx = nullptr;
    if (tls)
    {
        ctx = SSL_CTX_new(TLS_client_method());
        if (ctx == nullptr)
        {
            close_sock(sock);
            return std::nullopt;
        }
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
        SSL_CTX_set_default_verify_paths(ctx);
        if (!ca_file.empty())
        {
            SSL_CTX_load_verify_locations(ctx, ca_file.c_str(), nullptr);
        }
        ssl = SSL_new(ctx);
        if (ssl == nullptr)
        {
            SSL_CTX_free(ctx);
            close_sock(sock);
            return std::nullopt;
        }
        SSL_set_fd(ssl, static_cast<int>(sock));
        SSL_set_tlsext_host_name(ssl, host.c_str());
        SSL_set1_host(ssl, host.c_str());
        if (SSL_connect(ssl) != 1)
        {
            SSL_free(ssl);
            SSL_CTX_free(ctx);
            close_sock(sock);
            return std::nullopt;
        }
    }

    auto const write_all = [&](std::string const& data) -> bool {
        std::size_t sent_total = 0;
        while (sent_total < data.size())
        {
            int const n = ssl != nullptr
                ? SSL_write(ssl, data.data() + sent_total,
                            static_cast<int>(data.size() - sent_total))
                : ::send(sock, data.data() + sent_total,
                         static_cast<int>(data.size() - sent_total), 0);
            if (n <= 0)
            {
                return false;
            }
            sent_total += static_cast<std::size_t>(n);
        }
        return true;
    };
    auto const read_some = [&](char* buf, std::size_t cap) -> int {
        return ssl != nullptr ? SSL_read(ssl, buf, static_cast<int>(cap))
                               : ::recv(sock, buf, cap, 0);
    };

    std::string const request = "GET " + path + " HTTP/1.0\r\nHost: " + hostport
                                + "\r\nConnection: close\r\n\r\n";
    std::string response;
    if (write_all(request))
    {
        char buf[8192];
        while (true)
        {
            int const n = read_some(buf, sizeof(buf));
            if (n > 0)
            {
                response.append(buf, static_cast<std::size_t>(n));
            }
            else
            {
                break;
            }
        }
    }
    if (ssl != nullptr)
    {
        SSL_shutdown(ssl);
        SSL_free(ssl);
        SSL_CTX_free(ctx);
    }
    close_sock(sock);

    auto const header_end = response.find("\r\n\r\n");
    if (header_end == std::string::npos
        || (response.rfind("HTTP/1.1 2", 0) != 0 && response.rfind("HTTP/1.0 2", 0) != 0))
    {
        return std::nullopt;
    }
    return response.substr(header_end + 4);
}

bool TorrentStore::update_blocklist(Settings const& settings)
{
    if (!settings.blocklist_enabled || settings.blocklist_url.empty())
    {
        // Clear a filter left by a previous enabled state.
        engine_.session().set_ip_filter(lt::ip_filter{});
        return false;
    }
    std::string const url = settings.blocklist_url;
    std::filesystem::path source;
    if (url.rfind("file://", 0) == 0)
    {
        source = std::filesystem::path(url.substr(7));
    }
    else if (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0)
    {
        auto const body = fetch_url(url);
        if (!body.has_value())
        {
            return false;
        }
        if (resume_dir_.empty())
        {
            // No cache: parse the body straight from memory.
            std::ofstream tmp(std::filesystem::temp_directory_path()
                              / "transmission-lt-blocklist.tmp");
            if (!tmp)
            {
                return false;
            }
            tmp << *body;
            tmp.close();
            return load_blocklist_file(
                std::filesystem::temp_directory_path() / "transmission-lt-blocklist.tmp") > 0;
        }
        std::ofstream cached(resume_dir_ / "blocklist", std::ios::trunc);
        if (!cached)
        {
            return false;
        }
        cached << *body;
        cached.close();
        return load_blocklist_file(resume_dir_ / "blocklist") > 0;
    }
    else
    {
        source = std::filesystem::path(url); // plain local path
    }
    if (!source.empty())
    {
        // Cache next to the resume dir when one is set.
        if (!resume_dir_.empty())
        {
            std::filesystem::path cached = resume_dir_ / "blocklist";
            std::error_code ec;
            std::filesystem::copy_file(source, cached,
                                        std::filesystem::copy_options::overwrite_existing, ec);
            if (!ec)
            {
                return load_blocklist_file(cached) > 0;
            }
        }
        return load_blocklist_file(source) > 0;
    }
    return false;
}
