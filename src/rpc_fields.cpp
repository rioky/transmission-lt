#include "rpc_fields.hpp"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace
{

double clamp01(double value)
{
    return std::clamp(value, 0.0, 1.0);
}

std::int64_t clamp_nonnegative(std::int64_t value)
{
    return value < 0 ? 0 : value;
}

std::string hex_encode(std::string_view binary)
{
    static constexpr char digits[] = "0123456789ABCDEF"; // Transmission spells infoHash uppercase
    std::string out;
    out.reserve(binary.size() * 2);
    for (unsigned char byte : binary)
    {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 0x0f]);
    }
    return out;
}

// Primary field names are snake_case (torrent-get) or hyphenated
// (session-get). The other spellings are derived by replacing the
// separator; camelCase capitalises the segment after each separator.
std::string to_snake(std::string_view primary)
{
    std::string out;
    out.reserve(primary.size());
    for (char ch : primary)
    {
        out.push_back(ch == '-' ? '_' : ch);
    }
    return out;
}

std::string to_hyphen(std::string_view primary)
{
    std::string out;
    out.reserve(primary.size());
    for (char ch : primary)
    {
        out.push_back(ch == '_' ? '-' : ch);
    }
    return out;
}

std::string to_camel(std::string_view primary)
{
    std::string out;
    bool capitalise_next = false;
    for (char ch : primary)
    {
        if (ch == '_' || ch == '-')
        {
            capitalise_next = true;
            continue;
        }
        out.push_back(capitalise_next
                          ? static_cast<char>(std::toupper(static_cast<unsigned char>(ch)))
                          : ch);
        capitalise_next = false;
    }
    return out;
}

struct Entry
{
    std::string primary; // snake_case or hyphenated
    nlohmann::json value;
    std::vector<std::string> extra_aliases; // literal, unexpanded
};

// primary, snake_case, hyphenated, camelCase, then extras --
// de-duplicated, in that order.
std::vector<std::string> all_aliases(Entry const& entry)
{
    std::vector<std::string> aliases;
    auto add = [&aliases](std::string name)
    {
        if (!name.empty() && std::find(aliases.begin(), aliases.end(), name) == aliases.end())
        {
            aliases.push_back(std::move(name));
        }
    };
    add(entry.primary);
    add(to_snake(entry.primary));
    add(to_hyphen(entry.primary));
    add(to_camel(entry.primary));
    for (auto const& extra : entry.extra_aliases)
    {
        add(extra);
    }
    return aliases;
}

bool wants_field(std::vector<std::string> const& fields, std::string_view primary,
                 std::vector<std::string> const& extra_aliases)
{
    if (fields.empty())
    {
        return true;
    }
    Entry probe{std::string(primary), nullptr, extra_aliases};
    for (auto const& alias : all_aliases(probe))
    {
        if (std::find(fields.begin(), fields.end(), alias) != fields.end())
        {
            return true;
        }
    }
    return false;
}

void emit(std::vector<Entry> const& entries, std::vector<std::string> const& fields,
          nlohmann::json& out)
{
    out = nlohmann::json::object();
    if (fields.empty())
    {
        // All implemented fields, under every spelling.
        for (auto const& entry : entries)
        {
            for (auto const& alias : all_aliases(entry))
            {
                out[alias] = entry.value;
            }
        }
        return;
    }
    std::unordered_map<std::string, Entry const*> by_alias;
    for (auto const& entry : entries)
    {
        for (auto const& alias : all_aliases(entry))
        {
            by_alias.emplace(alias, &entry);
        }
    }
    for (auto const& requested : fields)
    {
        if (auto it = by_alias.find(requested); it != by_alias.end())
        {
            out[requested] = it->second->value;
        }
    }
}

bool contains_transport(std::vector<std::string> const& transports, std::string_view wanted)
{
    for (auto const& transport : transports)
    {
        bool equal = transport.size() == wanted.size();
        for (std::size_t i = 0; equal && i < transport.size(); ++i)
        {
            equal = std::tolower(static_cast<unsigned char>(transport[i]))
                == std::tolower(static_cast<unsigned char>(wanted[i]));
        }
        if (equal)
        {
            return true;
        }
    }
    return false;
}

// Effective transport flag, as settings_map.cpp applies it: the
// stored flag intersected with preferred_transports (an empty list
// disables nothing).
bool effective_transport(Settings const& settings, bool flag, std::string_view transport)
{
    return flag
        && (settings.preferred_transports.empty()
            || contains_transport(settings.preferred_transports, transport));
}

// Transmission status (0-7) from libtorrent state + the store's
// queue state (meta.queued, refreshed by TorrentStore::metas()).
// paused -> 0; queued_for_checking -> 1 (check wait); checking -> 2;
// queued (in a queue past its active slot) -> 3 / 5; otherwise
// active -> 4 / 6.
int transmission_status(libtorrent::torrent_status const& status, TorrentMeta const& meta)
{
    bool const paused = bool(status.flags & libtorrent::torrent_flags::paused);
    // Queue-paused torrents carry the paused flag too; they report
    // 3/5 (wait), not 0 -- a user-paused torrent is dequeued, so
    // meta.queued only ever means "waiting for a queue slot".
    if (meta.queued)
    {
        return (status.is_seeding || status.is_finished
                || status.state == libtorrent::torrent_status::seeding
                || status.state == libtorrent::torrent_status::finished)
            ? 5 : 3;
    }
    if (paused)
    {
        return 0;
    }
#if defined(TORRENT_ABI_VERSION) && (TORRENT_ABI_VERSION == 1)
    if (status.state == libtorrent::torrent_status::queued_for_checking)
    {
        return 1;
    }
#endif
    switch (status.state)
    {
        case libtorrent::torrent_status::checking_files:
        case libtorrent::torrent_status::checking_resume_data:
            return 2;
        case libtorrent::torrent_status::seeding:
        case libtorrent::torrent_status::finished:
            return meta.queued ? 5 : 6;
        case libtorrent::torrent_status::downloading:
        case libtorrent::torrent_status::downloading_metadata:
            return meta.queued ? 3 : 4;
        default:
            break;
    }
    return (status.is_seeding || status.is_finished) ? (meta.queued ? 5 : 6)
                                                     : (meta.queued ? 3 : 4);
}

// Transmission error (approx): 0 ok, 5 while checking with a hash
// failure, 6 for any other errc. libtorrent 2.0.16 torrent_status has
// no dedicated hash-failure flag: a checking state with errc set, or
// with counted hash failures (meta.corrupt_ever), is the proxy.
int transmission_error(libtorrent::torrent_status const& status, TorrentMeta const& meta)
{
    bool const checking = status.state == libtorrent::torrent_status::checking_files
        || status.state == libtorrent::torrent_status::checking_resume_data;
    if (checking)
    {
        return status.errc != libtorrent::error_code{} || meta.corrupt_ever > 0 ? 5 : 0;
    }
    return status.errc != libtorrent::error_code{} ? 6 : 0;
}

// is_stalled: not paused, downloading / downloading_metadata, both
// payload rates 0. With queue_stalled_enabled, also idle for at
// least queue_stalled_minutes, from `last_activity` (the sweep's
// last_activity_ baseline, converted to epoch seconds by the caller;
// 0 = not seeded yet, so not stalled yet). Disabled / 0 minutes, or
// no settings, keep the rates-only rule.
bool is_stalled(libtorrent::torrent_status const& status, Settings const* settings,
                std::time_t last_activity)
{
    if (bool(status.flags & libtorrent::torrent_flags::paused)
        || (status.state != libtorrent::torrent_status::downloading
            && status.state != libtorrent::torrent_status::downloading_metadata)
        || status.download_payload_rate != 0 || status.upload_payload_rate != 0)
    {
        return false;
    }
    if (settings == nullptr || !settings->queue_stalled_enabled
        || settings->queue_stalled_minutes == 0)
    {
        return true;
    }
    if (last_activity <= 0)
    {
        return false;
    }
    return static_cast<std::int64_t>(std::time(nullptr) - last_activity)
        >= static_cast<std::int64_t>(settings->queue_stalled_minutes) * 60;
}

std::string base64_encode(std::string_view binary)
{
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((binary.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < binary.size(); i += 3)
    {
        int const remaining = static_cast<int>(std::min<std::size_t>(3, binary.size() - i));
        std::uint32_t const triple = (static_cast<std::uint32_t>(
                                          static_cast<unsigned char>(binary[i])) << 16)
            | (remaining > 1 ? static_cast<std::uint32_t>(
                                   static_cast<unsigned char>(binary[i + 1])) << 8
                             : 0)
            | (remaining > 2 ? static_cast<std::uint32_t>(
                                   static_cast<unsigned char>(binary[i + 2]))
                             : 0);
        out.push_back(alphabet[(triple >> 18) & 0x3f]);
        out.push_back(alphabet[(triple >> 12) & 0x3f]);
        out.push_back(remaining > 1 ? alphabet[(triple >> 6) & 0x3f] : '=');
        out.push_back(remaining > 2 ? alphabet[triple & 0x3f] : '=');
    }
    return out;
}

// `pieces` as upstream reports it: a base64 bitfield, MSB first,
// one bit per piece (bit i = piece i, 1 = have).
std::string pieces_base64(libtorrent::torrent_status const& status)
{
    std::size_t const count = status.num_pieces;
    std::string bytes((count + 7) / 8, '\0');
    for (std::size_t i = 0; i < count; ++i)
    {
        if (status.pieces.get_bit(libtorrent::piece_index_t(static_cast<std::int32_t>(i))))
        {
            bytes[i / 8] = static_cast<char>(bytes[i / 8] | (1u << (7 - (i % 8))));
        }
    }
    return base64_encode(bytes);
}

// Host portion of a URL: after "://", up to the next '/' or ':'.
std::string url_host(std::string_view url)
{
    std::size_t pos = url.find("://");
    if (pos == std::string_view::npos)
    {
        return std::string(url);
    }
    pos += 3;
    std::size_t const end = url.find_first_of("/:", pos);
    return std::string(url.substr(pos, end == std::string_view::npos ? std::string_view::npos
                                                                      : end - pos));
}

// Scrape URL derived from an announce URL: UDP trackers scrape at
// the same URL; HTTP(S) trackers replace a trailing "/announce"
// with "/scrape", otherwise append "/scrape".
std::string scrape_url_for(std::string const& announce)
{
    if (announce.rfind("udp://", 0) == 0)
    {
        return announce;
    }
    static constexpr char suffix[] = "/announce";
    if (announce.size() >= sizeof(suffix) - 1
        && announce.compare(announce.size() - (sizeof(suffix) - 1),
                            std::string_view(suffix).size(), std::string(suffix))
            == 0)
    {
        return announce.substr(0, announce.size() - (sizeof(suffix) - 1)) + "/scrape";
    }
    return announce + "/scrape";
}

// Sets a nested-object field under both its snake_case name and its
// camelCase spelling (nested objects are consumed by both dialects).
void put_nested(nlohmann::json& obj, std::string const& snake, nlohmann::json value)
{
    obj[snake] = value;
    std::string camel = to_camel(snake);
    if (camel != snake)
    {
        obj[camel] = value;
    }
}

// Transmission priority for a libtorrent download_priority_t raw
// value: 0 (dont_download) and 1 (low) -> -1, 7 (top) -> 1, anything
// else (2..6, incl. 4 default) -> 0. Wanted = raw != 0.
int transmission_priority(std::uint8_t raw)
{
    if (raw == 7) return 1;
    if (raw == 0 || raw == 1) return -1;
    return 0;
}

// Epoch seconds for a libtorrent time_point32 on the (non-system)
// clock_type clock, via its delta from now. 0 when unset / in the past.
std::int64_t epoch_from_clock_time(libtorrent::time_point32 value)
{
    if (value == (libtorrent::time_point32::min)())
    {
        return 0;
    }
    auto const delta = std::chrono::duration_cast<std::chrono::seconds>(
        value - libtorrent::clock_type::now());
    if (delta.count() <= 0)
    {
        return 0;
    }
    return static_cast<std::int64_t>(std::time(nullptr)) + delta.count();
}

// Effective idle-seeding limit in minutes, replicating
// TorrentStore::effective_idle_limit_minutes: mode 2 is the
// per-torrent value, mode 1 the session value (enable ignored),
// mode 0 the session value only when idle_seeding_limit_enabled.
// -1 when unlimited or when a session value is needed but `settings`
// was not passed.
double effective_idle_limit_minutes(TorrentMeta const& meta, Settings const* settings)
{
    switch (meta.seed_idle_mode)
    {
        case 1:
            return settings ? static_cast<double>(settings->idle_seeding_limit) : -1.0;
        case 2:
            return static_cast<double>(meta.seed_idle_limit);
        case 3:
            return -1.0; // unlimited
        default: // 0 session
            return settings && settings->idle_seeding_limit_enabled
                ? static_cast<double>(settings->idle_seeding_limit) : -1.0;
    }
}

// eta_idle, as upstream reports it: -1 unless the torrent is seeding
// (not paused), uploading at < 1 B/s and an idle-seeding limit
// applies; then the seconds left until that limit fires, i.e. the
// limit minus the time since the last activity. The activity
// baseline is `last_activity` (epoch seconds, 0 = unknown), falling
// back to meta.start_date; with neither, -1. An elapsed idle time
// past the limit reports 0, matching upstream's idle_seconds_left.
std::int64_t compute_eta_idle(libtorrent::torrent_status const& status, TorrentMeta const& meta,
                              Settings const* settings, std::time_t last_activity)
{
    if (bool(status.flags & libtorrent::torrent_flags::paused))
    {
        return -1;
    }
    bool const seeding = status.is_seeding || status.is_finished
        || status.state == libtorrent::torrent_status::seeding
        || status.state == libtorrent::torrent_status::finished;
    if (!seeding || status.upload_payload_rate >= 1)
    {
        return -1;
    }
    double const idle_minutes = effective_idle_limit_minutes(meta, settings);
    if (idle_minutes < 0.0)
    {
        return -1;
    }
    std::time_t const baseline = last_activity > 0 ? last_activity
        : (meta.start_date > 0 ? static_cast<std::time_t>(meta.start_date) : std::time_t{0});
    if (baseline == std::time_t{0})
    {
        return -1;
    }
    std::int64_t const limit_seconds = static_cast<std::int64_t>(idle_minutes * 60.0);
    std::int64_t const idle_seconds =
        std::max<std::int64_t>(0, static_cast<std::int64_t>(std::time(nullptr) - baseline));
    return limit_seconds > idle_seconds ? limit_seconds - idle_seconds : std::int64_t{0};
}

// primary_mime_type: a guess from the first non-pad file with a
// non-empty path, by extension (case-insensitive). Unknown extension
// or no such file -> "".
std::string primary_mime_type(libtorrent::torrent_info const& info)
{
    auto const& files = info.files();
    for (int i = 0; i < files.num_files(); ++i)
    {
        auto const idx = libtorrent::file_index_t(i);
        if (files.pad_file_at(idx))
        {
            continue;
        }
        std::string const path = files.file_path(idx, "");
        if (path.empty())
        {
            continue;
        }
        std::string_view const name(path);
        auto const sep = name.find_last_of("/\\");
        std::string_view const base = sep == std::string_view::npos
            ? name : name.substr(sep + 1);
        auto const dot = base.find_last_of('.');
        if (dot == std::string_view::npos || dot == 0 || dot + 1 >= base.size())
        {
            return {};
        }
        std::string ext(base.substr(dot + 1));
        for (auto& ch : ext)
        {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (ext == "mkv") return "video/x-matroska";
        if (ext == "mp4") return "video/mp4";
        if (ext == "avi") return "video/x-msvideo";
        if (ext == "mov") return "video/quicktime";
        if (ext == "webm") return "video/webm";
        if (ext == "mp3") return "audio/mpeg";
        if (ext == "flac") return "audio/flac";
        if (ext == "ogg") return "audio/ogg";
        if (ext == "wav") return "audio/wav";
        if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
        if (ext == "png") return "image/png";
        if (ext == "gif") return "image/gif";
        if (ext == "webp") return "image/webp";
        if (ext == "txt" || ext == "md") return "text/plain";
        if (ext == "pdf") return "application/pdf";
        if (ext == "zip") return "application/zip";
        if (ext == "torrent") return "application/x-bittorrent";
        return {};
    }
    return {};
}

} // namespace

nlohmann::json torrent_get_json(
    libtorrent::torrent_handle const& handle, TorrentMeta const& meta,
    std::vector<std::string> const& fields,
    std::map<std::pair<int, std::string>, TrackerTimes> const* tracker_times,
    Settings const* settings, std::time_t last_activity)
{
    bool have_status = handle.is_valid();
    libtorrent::torrent_status status;
    if (have_status)
    {
        try
        {
            // Default flags: includes name, save_path, torrent_file,
            // pieces and last_seen_complete.
            status = handle.status();
        }
        catch (...)
        {
            have_status = false;
        }
    }

    // --- resolved identity / server-side state ----------------------
    std::string const name = !meta.name.empty() ? meta.name
        : (have_status && !status.name.empty() ? status.name : std::string{});
    std::string info_hash;
    if (meta.has_info_hash && !meta.info_hash.is_all_zeros())
    {
        // Store's info_hash is get_best(): v1, or truncated v2.
        info_hash = hex_encode(meta.info_hash.to_string());
    }
    else if (have_status && status.info_hashes.has_v1())
    {
        info_hash = hex_encode(status.info_hashes.v1.to_string());
    }
    else if (have_status && status.info_hashes.has_v2())
    {
        // v2-only: truncated (first 20 bytes) hash, as info_hash_t::get(V2).
        info_hash = hex_encode(libtorrent::sha1_hash(status.info_hashes.v2.data()).to_string());
    }
    std::string const download_dir = !meta.download_dir.empty()
        ? meta.download_dir.string()
        : (have_status && !status.save_path.empty() ? status.save_path : std::string{});
    std::int64_t const added_date = meta.added_date != 0 ? meta.added_date
        : (have_status ? static_cast<std::int64_t>(status.added_time) : 0);
    // Own queue position (TorrentStore refreshes meta on metas()):
    // index in the download/seed queue, 0 when not queued.
    std::int64_t const queue_position = static_cast<std::int64_t>(meta.queue_position);

    // Static torrent_info. status().torrent_file is a weak_ptr that
    // may not be populated for every handle; query it directly.
    std::shared_ptr<const libtorrent::torrent_info> info;
    if (have_status && handle.is_valid())
    {
        try
        {
            info = handle.torrent_file();
        }
        catch (...)
        {
        }
    }

    std::int64_t const left_until_done = have_status
        ? clamp_nonnegative(status.total_wanted - status.total_wanted_done) : 0;
    std::int64_t const total_size = info ? info->total_size()
        : (have_status ? status.total : 0);

    // --- derived / expensive values, only when requested -----------
    double percent_done = 0.0;
    if (have_status)
    {
        if (status.total_wanted > 0)
        {
            // Wanted-bytes fraction (percentDone), not status.progress:
            // in 2.0.16 progress is the wanted fraction except while
            // checking / downloading metadata, where it is task progress.
            percent_done = clamp01(static_cast<double>(status.total_wanted_done)
                                   / static_cast<double>(status.total_wanted));
        }
        else if (status.total > 0)
        {
            percent_done = clamp01(static_cast<double>(status.total_done)
                                   / static_cast<double>(status.total));
        }
        else if (status.is_seeding || status.is_finished)
        {
            percent_done = 1.0;
        }
    }
    double percent_complete = 0.0;
    if (have_status && status.total > 0)
    {
        // All downloaded bytes (status.total excludes pad files).
        percent_complete = clamp01(static_cast<double>(status.total_done)
                                   / static_cast<double>(status.total));
    }
    else if (have_status && (status.is_seeding || status.is_finished))
    {
        percent_complete = 1.0;
    }

    // upload_limit() / download_limit() return B/s, -1 when
    // unlimited. Query each at most once, only when a limit field
    // for that direction is wanted; KiB values truncate raw / 1024
    // and encode unlimited as 0.
    // Own state wins when torrent-set stored a limit; otherwise fall
    // back to the handle (B/s -> KiB/s truncated, -1 = 0 unlimited).
    std::int64_t upload_limit_kib = meta.has_upload_limit
        ? static_cast<std::int64_t>(meta.upload_limit < 0 ? 0 : meta.upload_limit)
        : std::int64_t{0};
    bool upload_limited = meta.has_upload_limit ? meta.upload_limited : false;
    if (!meta.has_upload_limit && have_status && handle.is_valid()
        && (wants_field(fields, "upload_limit", {})
            || wants_field(fields, "upload_limited", {"upload_limit_enabled", "upload-limited-enabled"})))
    {
        try
        {
            int const raw = handle.upload_limit();
            upload_limit_kib = raw < 0 ? std::int64_t{0} : static_cast<std::int64_t>(raw / 1024);
            upload_limited = raw != -1;
        }
        catch (...)
        {
        }
    }
    std::int64_t download_limit_kib = meta.has_download_limit
        ? static_cast<std::int64_t>(meta.download_limit < 0 ? 0 : meta.download_limit)
        : std::int64_t{0};
    bool download_limited = meta.has_download_limit ? meta.download_limited : false;
    if (!meta.has_download_limit && have_status && handle.is_valid()
        && (wants_field(fields, "download_limit", {})
            || wants_field(fields, "download_limited", {"download_limit_enabled", "download-limited-enabled"})))
    {
        try
        {
            int const raw = handle.download_limit();
            download_limit_kib = raw < 0 ? std::int64_t{0} : static_cast<std::int64_t>(raw / 1024);
            download_limited = raw != -1;
        }
        catch (...)
        {
        }
    }

    nlohmann::json availability = nlohmann::json::array();
    if (wants_field(fields, "availability", {}) && have_status && handle.is_valid()
        && status.has_metadata)
    {
        try
        {
            std::vector<int> avail;
            handle.piece_availability(avail);
            availability = nlohmann::json(avail);
            // Pieces we have are -1 upstream, even though libtorrent
            // reports 0 for all pieces of a seed (no availability
            // tracking in seed mode).
            for (std::size_t i = 0; i < availability.size()
                 && i < static_cast<std::size_t>(status.pieces.size()); ++i)
            {
                if (status.pieces.get_bit(libtorrent::piece_index_t(static_cast<std::int32_t>(i))))
                {
                    availability[i] = -1;
                }
            }
        }
        catch (...)
        {
            availability = nlohmann::json::array();
        }
    }

    std::int64_t peers_sending_to_us = 0;
    std::int64_t peers_getting_from_us = 0;
    if ((wants_field(fields, "peers_sending_to_us", {})
         || wants_field(fields, "peers_getting_from_us", {}))
        && have_status && handle.is_valid())
    {
        try
        {
            std::vector<libtorrent::peer_info> peers;
            handle.get_peer_info(peers);
            // peer_info has no is_uploading / is_downloading in 2.0;
            // payload rates > 0 are the proxy for currently sending.
            for (auto const& peer : peers)
            {
                if (peer.payload_down_speed > 0)
                {
                    ++peers_sending_to_us;
                }
                if (peer.payload_up_speed > 0)
                {
                    ++peers_getting_from_us;
                }
            }
        }
        catch (...)
        {
        }
    }

    // --- nested objects (M3) ---------------------------------------
    // Live tracker list: handle.trackers() (2.0.16 has no
    // get_tracker_info(); announce_entry carries the live state).
    std::vector<libtorrent::announce_entry> live_trackers;
    if (have_status && handle.is_valid())
    {
        try
        {
            live_trackers = handle.trackers();
        }
        catch (...)
        {
        }
    }
    if (live_trackers.empty() && info)
    {
        live_trackers.assign(info->trackers().begin(), info->trackers().end());
    }

    nlohmann::json peers_json = nlohmann::json::array();
    nlohmann::json peers_from_json = nlohmann::json::object();
    {
        nlohmann::json from;
        for (auto const* key : {"from_cache", "from_dht", "from_holepunch", "from_incoming",
                                "from_lpd", "from_ltep", "from_pex", "from_tracker"})
        {
            from[key] = std::int64_t{0};
        }
        peers_from_json = from;
    }
    if ((wants_field(fields, "peers", {}) || wants_field(fields, "peers_from", {})
         || wants_field(fields, "peers_sending_to_us", {})
         || wants_field(fields, "peers_getting_from_us", {}))
        && have_status && handle.is_valid())
    {
        try
        {
            std::vector<libtorrent::peer_info> peers;
            handle.get_peer_info(peers);
            for (auto const& peer : peers)
            {
                if (peer.source & libtorrent::peer_info::dht) peers_from_json["from_dht"] = std::int64_t(peers_from_json["from_dht"].get<std::int64_t>() + 1);
                if (peer.source & libtorrent::peer_info::pex) peers_from_json["from_pex"] = std::int64_t(peers_from_json["from_pex"].get<std::int64_t>() + 1);
                if (peer.source & libtorrent::peer_info::lsd) peers_from_json["from_lpd"] = std::int64_t(peers_from_json["from_lpd"].get<std::int64_t>() + 1);
                if (peer.source & libtorrent::peer_info::incoming) peers_from_json["from_incoming"] = std::int64_t(peers_from_json["from_incoming"].get<std::int64_t>() + 1);
                if (peer.source & libtorrent::peer_info::tracker) peers_from_json["from_tracker"] = std::int64_t(peers_from_json["from_tracker"].get<std::int64_t>() + 1);
                if (peer.flags & libtorrent::peer_info::holepunched) peers_from_json["from_holepunch"] = std::int64_t(peers_from_json["from_holepunch"].get<std::int64_t>() + 1);
                // from_cache / from_ltep have no libtorrent source: stay 0.
                bool const is_utp = bool(peer.flags & libtorrent::peer_info::utp_socket);
                bool const is_encrypted = bool(peer.flags & libtorrent::peer_info::rc4_encrypted)
                    || bool(peer.flags & libtorrent::peer_info::plaintext_encrypted)
                    || bool(peer.flags & libtorrent::peer_info::ssl_socket);
                bool const is_incoming = !(bool(peer.flags & libtorrent::peer_info::outgoing_connection))
                    || bool(peer.source & libtorrent::peer_info::incoming);
                std::string flag_str;
                auto flag = [&flag_str](bool on, char c) { if (on) flag_str.push_back(c); };
                flag(is_utp, 'u');
                flag(is_encrypted, 'e');
                flag(bool(peer.flags & libtorrent::peer_info::seed), 'S');
                flag(bool(peer.flags & libtorrent::peer_info::choked), 'c');
                flag(bool(peer.flags & libtorrent::peer_info::remote_choked), 'C');
                flag(bool(peer.flags & libtorrent::peer_info::interesting), 'i');
                flag(bool(peer.flags & libtorrent::peer_info::remote_interested), 'I');
                flag(is_incoming, 'n');
                flag(bool(peer.flags & libtorrent::peer_info::handshake), 'h');
                flag(bool(peer.flags & libtorrent::peer_info::connecting), 'k');
                nlohmann::json obj = nlohmann::json::object();
                put_nested(obj, "address", peer.ip.address().to_string());
                put_nested(obj, "port", static_cast<std::int64_t>(peer.ip.port()));
                put_nested(obj, "peer_id", base64_encode(peer.pid.to_string()));
                put_nested(obj, "client_name", peer.client);
                put_nested(obj, "client", peer.client);
                put_nested(obj, "flag_str", flag_str);
                put_nested(obj, "flags", flag_str);
                put_nested(obj, "progress", static_cast<double>(peer.progress));
                put_nested(obj, "rate_to_client", static_cast<std::int64_t>(peer.payload_up_speed));
                put_nested(obj, "rate_to_peer", static_cast<std::int64_t>(peer.payload_down_speed));
                put_nested(obj, "bytes_to_client", peer.total_upload);
                put_nested(obj, "bytes_to_peer", peer.total_download);
                put_nested(obj, "client_is_choked", bool(peer.flags & libtorrent::peer_info::choked));
                put_nested(obj, "peer_is_choked", bool(peer.flags & libtorrent::peer_info::remote_choked));
                put_nested(obj, "client_is_interested", bool(peer.flags & libtorrent::peer_info::interesting));
                put_nested(obj, "peer_is_interested", bool(peer.flags & libtorrent::peer_info::remote_interested));
                put_nested(obj, "is_downloading_from", peer.payload_down_speed > 0
                    || static_cast<int>(peer.downloading_piece_index) >= 0);
                put_nested(obj, "is_uploading_to", peer.payload_up_speed > 0 || peer.upload_queue_length > 0);
                put_nested(obj, "is_incoming", is_incoming);
                put_nested(obj, "is_encrypted", is_encrypted);
                put_nested(obj, "is_utp", is_utp);
                put_nested(obj, "supports_holepunch", bool(peer.flags & libtorrent::peer_info::holepunched));
                peers_json.push_back(std::move(obj));
            }
        }
        catch (...)
        {
            peers_json = nlohmann::json::array();
        }
    }

    nlohmann::json trackers_json = nlohmann::json::array();
    nlohmann::json tracker_stats_json = nlohmann::json::array();
    std::string tracker_list_text;
    {
        // Group by tier for tracker_list, preserving order.
        if (wants_field(fields, "trackers", {}) || wants_field(fields, "tracker_stats", {})
            || wants_field(fields, "tracker_list", {}))
        {
            int tier = -1;
            for (std::size_t idx = 0; idx < live_trackers.size(); ++idx)
            {
                auto const& entry = live_trackers[idx];
                nlohmann::json tracker = nlohmann::json::object();
                put_nested(tracker, "announce", entry.url);
                put_nested(tracker, "id", static_cast<std::int64_t>(idx));
                put_nested(tracker, "scrape", scrape_url_for(entry.url));
                put_nested(tracker, "sitename", url_host(entry.url));
                put_nested(tracker, "tier", static_cast<std::int64_t>(entry.tier));
                trackers_json.push_back(std::move(tracker));

                nlohmann::json stats = nlohmann::json::object();
                put_nested(stats, "announce", entry.url);
                put_nested(stats, "id", static_cast<std::int64_t>(idx));
                put_nested(stats, "scrape", scrape_url_for(entry.url));
                put_nested(stats, "tier", static_cast<std::int64_t>(entry.tier));
                put_nested(stats, "sitename", url_host(entry.url));
                put_nested(stats, "host", url_host(entry.url));
                // Live state lives in the first endpoint's v1 hash.
                libtorrent::announce_infohash const* live = nullptr;
                if (!entry.endpoints.empty())
                {
                    live = &entry.endpoints.front().info_hashes[libtorrent::protocol_version::V1];
                }
                bool const updating = live != nullptr && live->updating;
                bool const succeeded = live != nullptr && live->fails == 0 && live->last_error == libtorrent::error_code{};
                std::int64_t next_announce = live != nullptr ? epoch_from_clock_time(live->next_announce) : 0;
                // tr_tracker_state: 0 inactive, 1 waiting, 2 queued, 3 active.
                // epoch_from_clock_time() returns 0 when next_announce is
                // unset or in the past, so > now means an announce is due
                // in the future.
                int announce_state = 0; // no live entry
                if (live != nullptr)
                {
                    if (updating) announce_state = 3;
                    else if (next_announce > static_cast<std::int64_t>(std::time(nullptr))) announce_state = 1;
                    else if (live->fails > 0) announce_state = 2;
                    else announce_state = 1;
                }
                int scrape_state = (live != nullptr
                    && (live->scrape_complete >= 0 || live->scrape_incomplete >= 0)) ? 2 : 0;
                put_nested(stats, "announce_state", static_cast<std::int64_t>(announce_state));
                put_nested(stats, "scrape_state", static_cast<std::int64_t>(scrape_state));
                // Last_* times come from the store's alert log
                // (TrackerTimes); announce_infohash has no such fields.
                TrackerTimes const* times = nullptr;
                if (tracker_times != nullptr)
                {
                    auto const it = tracker_times->find({meta.id, entry.url});
                    if (it != tracker_times->end())
                    {
                        times = &it->second;
                    }
                }
                put_nested(stats, "has_announced", entry.verified || (live != nullptr && live->start_sent));
                put_nested(stats, "has_scraped", live != nullptr && (live->scrape_complete >= 0 || live->scrape_incomplete >= 0));
                // Upstream spells these only as lastAnnounce* /
                // lastScrape* (legacy camelCase); emit both that and
                // the announce_last_* / scrape_last_* forms.
                nlohmann::json const announce_last_time = times != nullptr ? times->announce_last : std::int64_t{0};
                nlohmann::json const announce_last_start_time = times != nullptr ? times->announce_start : std::int64_t{0};
                nlohmann::json const announce_last_succeeded = times != nullptr ? times->announce_succeeded : succeeded;
                // Prefer the alert-log result: the live entry is
                // whichever listen socket announced last, often a
                // skipped local socket after a successful one.
                std::string announce_last_result_str;
                if (times != nullptr && !times->announce_result.empty())
                {
                    announce_last_result_str = times->announce_result;
                }
                else if (live != nullptr)
                {
                    announce_last_result_str = live->message.empty()
                        ? live->last_error.message() : live->message;
                    if (announce_last_result_str == "skipping tracker announce (unreachable)")
                    {
                        // Per-socket skip, not a tracker outcome: let
                        // the GUI fall back to announce_last_succeeded.
                        announce_last_result_str.clear();
                    }
                }
                nlohmann::json const announce_last_result = announce_last_result_str;
                nlohmann::json const announce_last_timed_out = times != nullptr ? times->announce_timed_out : false;
                nlohmann::json const announce_last_peer_count = times != nullptr ? times->announce_peer_count : std::int64_t{-1};
                nlohmann::json const scrape_last_time = times != nullptr ? times->scrape_last : std::int64_t{0};
                nlohmann::json const scrape_last_start_time = times != nullptr ? times->scrape_start : std::int64_t{0};
                nlohmann::json const scrape_last_succeeded = times != nullptr ? times->scrape_succeeded
                    : (live != nullptr && (live->scrape_complete >= 0 || live->scrape_incomplete >= 0));
                nlohmann::json const scrape_last_timed_out = times != nullptr ? times->scrape_timed_out : false;
                nlohmann::json const scrape_last_peer_count = times != nullptr ? times->scrape_peer_count : std::int64_t{-1};
                // Two spellings only: snake_case and the legacy
                // lastAnnounce*/lastScrape* (upstream has no
                // announceLast* camel form).
                auto put_last = [&stats](std::string const& snake, std::string const& legacy,
                                         nlohmann::json value) {
                    stats[snake] = value;
                    stats[legacy] = value;
                };
                put_last("announce_last_time", "lastAnnounceTime", announce_last_time);
                put_last("announce_last_start_time", "lastAnnounceStartTime", announce_last_start_time);
                put_last("announce_last_succeeded", "lastAnnounceSucceeded", announce_last_succeeded);
                put_last("announce_last_result", "lastAnnounceResult", announce_last_result);
                put_last("announce_last_timed_out", "lastAnnounceTimedOut", announce_last_timed_out);
                put_last("announce_last_peer_count", "lastAnnouncePeerCount", announce_last_peer_count);
                put_last("scrape_last_time", "lastScrapeTime", scrape_last_time);
                put_last("scrape_last_start_time", "lastScrapeStartTime", scrape_last_start_time);
                put_last("scrape_last_succeeded", "lastScrapeSucceeded", scrape_last_succeeded);
                put_last("scrape_last_result", "lastScrapeResult", std::string{});
                put_last("scrape_last_timed_out", "lastScrapeTimedOut", scrape_last_timed_out);
                put_last("scrape_last_peer_count", "lastScrapePeerCount", scrape_last_peer_count);
                put_nested(stats, "next_announce_time", next_announce);
                // libtorrent 2.0.16 has no separate scrape timer:
                // estimate from the last scrape + the default
                // auto_scrape_interval (1800 s); fall back to the
                // announce time when no scrape was seen yet.
                std::int64_t const next_scrape = (times != nullptr && times->scrape_last > 0)
                    ? times->scrape_last + 1800 : next_announce;
                put_nested(stats, "next_scrape_time", next_scrape);
                // Seeder/leecher counts: prefer the scrape, fall
                // back to the announce probe (TrackerTimes) for
                // trackers that report complete/incomplete in the
                // announce response but have no scrape. The probe
                // runs once per session, so correct its counts by
                // how the connected set has moved since: seeds or
                // peers gained/lost locally are assumed to mirror
                // the swarm.
                std::int64_t const probe_seeders = (times != nullptr && times->announce_seeders >= 0)
                    ? (have_status
                        ? std::max<std::int64_t>(0, times->announce_seeders
                            + static_cast<std::int64_t>(status.num_seeds)
                            - times->announce_probe_seeds_connected)
                        : times->announce_seeders)
                    : std::int64_t{-1};
                std::int64_t const probe_leechers = (times != nullptr && times->announce_leechers >= 0)
                    ? (have_status
                        ? std::max<std::int64_t>(0, times->announce_leechers
                            + (static_cast<std::int64_t>(status.num_peers)
                               - static_cast<std::int64_t>(status.num_seeds))
                            - (times->announce_probe_peers_connected
                               - times->announce_probe_seeds_connected))
                        : times->announce_leechers)
                    : std::int64_t{-1};
                std::int64_t const seeders = (live != nullptr && live->scrape_complete >= 0)
                    ? static_cast<std::int64_t>(live->scrape_complete)
                    : probe_seeders;
                std::int64_t const leechers = (live != nullptr && live->scrape_incomplete >= 0)
                    ? static_cast<std::int64_t>(live->scrape_incomplete)
                    : probe_leechers;
                put_nested(stats, "download_count", live != nullptr ? static_cast<std::int64_t>(live->scrape_downloaded) : std::int64_t{-1});
                put_nested(stats, "downloader_count", leechers);
                put_nested(stats, "seeder_count", seeders);
                put_nested(stats, "leecher_count", leechers);
                put_nested(stats, "is_backup", entry.tier != 0);
                tracker_stats_json.push_back(std::move(stats));

                if (static_cast<int>(entry.tier) != tier)
                {
                    if (tier >= 0) tracker_list_text += "\n";
                    tier = static_cast<int>(entry.tier);
                }
                tracker_list_text += entry.url;
                tracker_list_text += "\n";
            }
            // Trim the trailing newline.
            if (!tracker_list_text.empty() && tracker_list_text.back() == '\n')
            {
                tracker_list_text.pop_back();
            }
        }
    }

    // Files / file_stats / priorities / wanted / bytes_completed.
    nlohmann::json files_json = nlohmann::json::array();
    nlohmann::json file_stats_json = nlohmann::json::array();
    nlohmann::json priorities_json = nlohmann::json::array();
    nlohmann::json wanted_json = nlohmann::json::array();
    nlohmann::json bytes_completed_json = nlohmann::json::array();
    nlohmann::json webseeds_json = nlohmann::json::array();
    nlohmann::json webseeds_ex_json = nlohmann::json::array();
    if (info && (wants_field(fields, "files", {}) || wants_field(fields, "file_stats", {})
                 || wants_field(fields, "priorities", {}) || wants_field(fields, "wanted", {})
                 || wants_field(fields, "bytes_completed", {}) || wants_field(fields, "webseeds", {})
                 || wants_field(fields, "webseeds_ex", {})))
    {
        std::vector<std::int64_t> progress;
        std::vector<libtorrent::download_priority_t> priorities_raw;
        if (have_status && handle.is_valid())
        {
            try { handle.file_progress(progress); } catch (...) { progress.clear(); }
            try { priorities_raw = handle.get_file_priorities(); } catch (...) { priorities_raw.clear(); }
        }
        auto const& files = info->files();
        std::int64_t const piece_size = info->piece_length();
        for (int i = 0; i < files.num_files(); ++i)
        {
            auto const idx = libtorrent::file_index_t(i);
            if (files.pad_file_at(idx))
            {
                continue;
            }
            std::int64_t const size = files.file_size(idx);
            std::int64_t const offset = files.file_offset(idx);
            std::int64_t const completed = (i >= 0 && static_cast<std::size_t>(i) < progress.size())
                ? progress[static_cast<std::size_t>(i)] : std::int64_t{0};
            std::uint8_t const raw = (static_cast<std::size_t>(i) < priorities_raw.size())
                ? static_cast<std::uint8_t>(priorities_raw[static_cast<std::size_t>(i)]) : std::uint8_t{4};
            std::int64_t begin_piece = piece_size > 0 ? offset / piece_size : 0;
            std::int64_t end_piece = begin_piece;
            if (size > 0 && piece_size > 0)
            {
                end_piece = (offset + size - 1) / piece_size;
            }
            nlohmann::json file = nlohmann::json::object();
            put_nested(file, "name", files.file_path(idx, ""));
            put_nested(file, "length", size);
            put_nested(file, "bytes_completed", completed);
            put_nested(file, "begin_piece", begin_piece);
            put_nested(file, "end_piece", end_piece);
            files_json.push_back(std::move(file));

            nlohmann::json stat = nlohmann::json::object();
            put_nested(stat, "bytes_completed", completed);
            put_nested(stat, "wanted", raw != 0);
            put_nested(stat, "priority", static_cast<std::int64_t>(transmission_priority(raw)));
            file_stats_json.push_back(std::move(stat));

            priorities_json.push_back(static_cast<std::int64_t>(transmission_priority(raw)));
            wanted_json.push_back(raw != 0);
            bytes_completed_json.push_back(completed);
        }
        for (auto const& seed : info->web_seeds())
        {
            webseeds_json.push_back(seed.url);
            nlohmann::json ex = nlohmann::json::object();
            put_nested(ex, "url", seed.url);
            put_nested(ex, "is_downloading", false);
            put_nested(ex, "download_bytes_per_second", std::int64_t{0});
            webseeds_ex_json.push_back(std::move(ex));
        }
    }

    std::int64_t const have_valid = info
        ? std::min<std::int64_t>(static_cast<std::int64_t>(status.num_pieces)
                                 * static_cast<std::int64_t>(info->piece_length()),
                                 info->total_size())
        : (have_status ? status.total_done : 0);

    // Upstream: -1 unavailable, -2 unknown (no rate yet). Paused and
    // seeding torrents report -1 (seeding ratio ETA is not computed).
    std::int64_t eta = -1;
    if (have_status && !status.is_seeding
        && !(bool(status.flags & libtorrent::torrent_flags::paused)))
    {
        if (left_until_done <= 0)
        {
            eta = 0;
        }
        else if (status.download_payload_rate > 0)
        {
            eta = left_until_done / status.download_payload_rate;
        }
        else
        {
            eta = -2;
        }
    }

    // eta_idle / primary_mime_type are cheap once status / info are
    // resolved; only compute them when requested.
    std::int64_t eta_idle = -1;
    if (wants_field(fields, "eta_idle", {}) && have_status)
    {
        eta_idle = compute_eta_idle(status, meta, settings, last_activity);
    }
    std::string primary_mime;
    if (wants_field(fields, "primary_mime_type", {}) && info)
    {
        primary_mime = primary_mime_type(*info);
    }

    std::string magnet_link;
    if (!info_hash.empty())
    {
        std::string lower_hash = info_hash;
        for (auto& c : lower_hash) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        magnet_link = "magnet:?xt=urn:btih:" + lower_hash;
        if (!name.empty())
        {
            // Minimal percent-encoding: space -> +, non-alphanumerics -> %XX.
            std::string encoded;
            static constexpr char hexd[] = "0123456789ABCDEF";
            for (unsigned char c : name)
            {
                if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
                {
                    encoded.push_back(static_cast<char>(c));
                }
                else if (c == ' ')
                {
                    encoded.push_back('+');
                }
                else
                {
                    encoded.push_back('%');
                    encoded.push_back(hexd[c >> 4]);
                    encoded.push_back(hexd[c & 0x0f]);
                }
            }
            magnet_link += "&dn=" + encoded;
        }
        for (auto const& entry : live_trackers)
        {
            magnet_link += "&tr=";
            for (unsigned char c : entry.url)
            {
                if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/')
                {
                    magnet_link.push_back(static_cast<char>(c));
                }
                else
                {
                    static constexpr char hexd[] = "0123456789ABCDEF";
                    magnet_link.push_back('%');
                    magnet_link.push_back(hexd[c >> 4]);
                    magnet_link.push_back(hexd[c & 0x0f]);
                }
            }
        }
    }

    // --- entries -----------------------------------------------------
    // Exact: status counters/rates, all_time_*, is_* flags, handle
    // limits, meta id/name/hash/dir/labels/queue, torrent_info fields.
    // Approximate: status (queue heuristic), seeders/leechers (connected
    // peers only, not swarm counts), error (see transmission_error),
    // error_string (errc.message()), activity_date (last_seen_complete,
    // else added_date), last_announce_time (0), next_announce_time
    // (now + next_announce), percent_* (wanted/total bytes, see above),
    // left_until_done (total_wanted - total_wanted_done), eta,
    // eta_idle (seeding + upload < 1 B/s + effective idle limit,
    // see compute_eta_idle), primary_mime_type (extension guess
    // from the first non-pad file),
    // availability (piece_availability, -1 overlay), peer_limit
    // (status.connections_limit, -1 -> 0), upload/download limits
    // (handle B/s -> KiB/s truncated), have_valid, is_stalled
    // (see is_stalled: rates 0, plus the queue_stalled idle gate),
    // corrupt_ever (hash_failed_alert count, meta, persisted),
    // peers_sending/getting_from_us (payload-rate proxy),
    // seconds_downloading (active - finished), seconds_seeding.
    // Placeholders: announce_response "", recheck_progress (checking
    // progress only), last_announce_time 0,
    // seed_ratio/idle enforcement (stored, not swept yet).
    std::vector<Entry> entries;
    entries.push_back({"id", meta.id, {}});
    entries.push_back({"name", name, {}});
    entries.push_back({"info_hash", info_hash, {"hash_string"}});
    entries.push_back({"hash_string", info_hash, {}});
    entries.push_back({"download_dir", download_dir, {}});
    entries.push_back({"total_size", total_size, {}});
    entries.push_back({"percent_done", percent_done, {}});
    entries.push_back({"percent_complete", percent_complete, {}});
    entries.push_back({"status", have_status ? transmission_status(status, meta) : 0, {}});
    entries.push_back({"error", have_status ? transmission_error(status, meta) : 0, {}});
    entries.push_back({"error_string",
                       have_status && status.errc != libtorrent::error_code{} ? status.errc.message()
                                                                             : std::string{},
                       {}});
    entries.push_back({"rate_download", have_status ? static_cast<std::int64_t>(status.download_payload_rate) : std::int64_t{0}, {}});
    entries.push_back({"rate_upload", have_status ? static_cast<std::int64_t>(status.upload_payload_rate) : std::int64_t{0}, {}});
    entries.push_back({"uploaded_ever", have_status ? status.all_time_upload : std::int64_t{0}, {}});
    entries.push_back({"downloaded_ever", have_status ? status.all_time_download : std::int64_t{0}, {}});
    // Upstream: uploaded_ever / size_when_done() (total_wanted when
    // set, else total), -2 (inf) when the denominator is 0 and
    // something was uploaded, else 0.
    std::int64_t const size_when_done = have_status
        ? (status.total_wanted > 0 ? status.total_wanted : status.total) : std::int64_t{0};
    entries.push_back({"upload_ratio",
                       have_status && size_when_done > 0
                           ? static_cast<double>(status.all_time_upload)
                                 / static_cast<double>(size_when_done)
                           : (have_status && status.all_time_upload > 0 ? -2.0 : 0.0),
                       {}});
    entries.push_back({"total_uploaded", have_status ? status.total_upload : std::int64_t{0}, {}});
    entries.push_back({"total_downloaded", have_status ? status.total_download : std::int64_t{0}, {}});
    entries.push_back({"seeders", have_status ? static_cast<std::int64_t>(status.num_seeds) : std::int64_t{0}, {}});
    entries.push_back({"leechers",
                       have_status ? clamp_nonnegative(static_cast<std::int64_t>(status.num_peers)
                                                       - static_cast<std::int64_t>(status.num_seeds))
                                   : std::int64_t{0},
                       {}});
    entries.push_back({"peers_connected", have_status ? static_cast<std::int64_t>(status.num_peers) : std::int64_t{0}, {}});
    // -1 (unlimited) is spelled 65535 by upstream.
    std::int64_t const peer_limit = meta.has_peer_limit
        ? static_cast<std::int64_t>(meta.peer_limit < 0 ? 65535 : meta.peer_limit)
        : (have_status
            ? (status.connections_limit < 0 ? std::int64_t{65535} : static_cast<std::int64_t>(status.connections_limit))
            : std::int64_t{0});
    entries.push_back({"peer_limit", peer_limit, {}});
    entries.push_back({"max_connected_peers", peer_limit, {}});
    entries.push_back({"queue_position", queue_position, {}});
    entries.push_back({"labels", nlohmann::json(meta.labels), {}});
    entries.push_back({"added_date", added_date, {"time_added", "timeAdded"}});
    entries.push_back({"activity_date",
                       have_status && status.last_seen_complete != 0
                           ? static_cast<std::int64_t>(status.last_seen_complete)
                           : added_date,
                       {}});
    entries.push_back({"last_announce_time", std::int64_t{0}, {}});
    entries.push_back({"next_announce_time",
                       have_status && libtorrent::total_seconds(status.next_announce) > 0
                           ? static_cast<std::int64_t>(std::time(nullptr))
                                 + libtorrent::total_seconds(status.next_announce)
                           : std::int64_t{0},
                       {}});
    entries.push_back({"left_until_done", left_until_done, {}});
    entries.push_back({"eta", eta, {}});
    entries.push_back({"eta_idle", eta_idle, {}});
    entries.push_back({"primary_mime_type", primary_mime, {}});
    entries.push_back({"availability", availability, {}});
    entries.push_back({"upload_limit", upload_limit_kib, {}});
    entries.push_back({"upload_limited", upload_limited, {"upload_limit_enabled", "upload-limited-enabled"}});
    entries.push_back({"download_limit", download_limit_kib, {}});
    entries.push_back({"download_limited", download_limited, {"download_limit_enabled", "download-limited-enabled"}});
    entries.push_back({"metadata_percent_complete", have_status && status.has_metadata ? 1.0 : 0.0, {}});
    entries.push_back({"is_finished", have_status && status.is_finished, {}});
    entries.push_back({"is_stalled",
                       have_status && is_stalled(status, settings, last_activity), {}});
    entries.push_back({"is_private", info ? info->priv() : false, {}});
    entries.push_back({"piece_count", info ? static_cast<std::int64_t>(info->num_pieces()) : std::int64_t{0}, {}});
    entries.push_back({"piece_size", info ? static_cast<std::int64_t>(info->piece_length()) : std::int64_t{0}, {}});
    entries.push_back({"have_valid", have_valid, {}});
    // Downloaded but not yet hash-checked: total_done minus the
    // bytes in verified pieces (approx: total_done counts all
    // completed pieces, checked or not).
    entries.push_back({"have_unchecked",
                       have_status ? clamp_nonnegative(status.total_done - have_valid) : std::int64_t{0},
                       {}});
    entries.push_back({"comment", info ? info->comment() : std::string{}, {}});
    entries.push_back({"creator", info ? info->creator() : std::string{}, {}});
    entries.push_back({"date_created", info ? static_cast<std::int64_t>(info->creation_date()) : std::int64_t{0}, {}});
    entries.push_back({"corrupt_ever", meta.corrupt_ever, {}});
    entries.push_back({"bandwidth_priority", static_cast<std::int64_t>(meta.bandwidth_priority), {}});
    entries.push_back({"group", meta.group, {}});
    // Internal modes 0 session / 1 global / 2 per-torrent / 3
    // unlimited map to upstream's 0 global / 1 single / 2 unlimited.
    auto const upstream_mode = [](int internal) -> std::int64_t {
        return internal == 2 ? 1 : (internal == 3 ? 2 : 0);
    };
    entries.push_back({"seed_ratio_limit", meta.seed_ratio_limit, {}});
    entries.push_back({"seed_ratio_mode", upstream_mode(meta.seed_ratio_mode), {}});
    entries.push_back({"seed_idle_limit", static_cast<std::int64_t>(meta.seed_idle_limit), {}});
    entries.push_back({"seed_idle_mode", upstream_mode(meta.seed_idle_mode), {}});
    entries.push_back({"files", files_json, {}});
    entries.push_back({"file_stats", file_stats_json, {}});
    entries.push_back({"file_count", info ? static_cast<std::int64_t>(info->num_files()) : std::int64_t{0}, {}});
    entries.push_back({"priorities", priorities_json, {}});
    entries.push_back({"wanted", wanted_json, {}});
    entries.push_back({"bytes_completed", bytes_completed_json, {}});
    entries.push_back({"peers_from", peers_from_json, {}});
    entries.push_back({"tracker_stats", tracker_stats_json, {}});
    entries.push_back({"tracker_list", tracker_list_text, {}});
    entries.push_back({"webseeds", webseeds_json, {}});
    entries.push_back({"webseeds_ex", webseeds_ex_json, {}});
    entries.push_back({"webseeds_sending_to_us", std::int64_t{0}, {}});
    entries.push_back({"magnet_link", magnet_link, {}});
    entries.push_back({"announce_response", std::string{}, {}});
    entries.push_back({"recheck_progress",
                       have_status && (status.state == libtorrent::torrent_status::checking_files
                                       || status.state == libtorrent::torrent_status::checking_resume_data)
                           ? clamp01(static_cast<double>(status.progress))
                           : 0.0,
                       {}});
    entries.push_back({"size_when_done",
                       have_status ? (status.total_wanted > 0 ? status.total_wanted : status.total)
                                   : std::int64_t{0},
                       {}});
    entries.push_back({"desired_available", left_until_done, {}});
    entries.push_back({"peers_sending_to_us", peers_sending_to_us, {}});
    entries.push_back({"peers_getting_from_us", peers_getting_from_us, {}});
    entries.push_back({"seconds_downloading",
                       have_status ? clamp_nonnegative(status.active_duration.count()
                                                       - status.finished_duration.count())
                                   : std::int64_t{0},
                       {}});
    entries.push_back({"seconds_seeding", have_status ? status.seeding_duration.count() : std::int64_t{0}, {}});
    entries.push_back({"done_date", have_status ? static_cast<std::int64_t>(status.completed_time) : std::int64_t{0}, {}});
    entries.push_back({"honors_session_limits", meta.honors_session_limits, {}});
    entries.push_back({"sequential_download",
                       meta.sequential_download
                           || (have_status && bool(status.flags & libtorrent::torrent_flags::sequential_download)),
                       {}});
    entries.push_back({"peers", peers_json, {}});
    entries.push_back({"trackers", trackers_json, {}});
    entries.push_back({"manual_announce_time", std::int64_t{0}, {}});
    entries.push_back({"edit_date", meta.edit_date, {}});
    entries.push_back({"start_date", meta.start_date, {}});
    entries.push_back({"source", meta.source, {}});
    entries.push_back({"torrent_file", meta.torrent_file.string(), {}});
    entries.push_back({"sequential_download_from_piece",
                       static_cast<std::int64_t>(meta.sequential_download_from_piece), {}});
    entries.push_back({"pieces", have_status ? pieces_base64(status) : std::string{}, {}});

    nlohmann::json out;
    emit(entries, fields, out);
    return out;
}

nlohmann::json session_get_json(
    Settings const& settings, libtorrent::session_status const& status,
    std::vector<std::string> const& fields, std::size_t torrent_count,
    std::size_t blocklist_size, std::string const& session_id,
    std::filesystem::path const& config_dir)
{
    // Exact: straight Settings copies (KiB/s, minutes, flags) and
    // the constants. Approximate / derived: tcp/utp-enabled
    // (effective, see effective_transport), active-torrent-count
    // (the count passed in), download/upload-speed (session_status
    // B/s rates). umask is returned as the stored integer (decimal
    // rendering of the usual octal value, as in settings.json).
    std::vector<Entry> entries;
    entries.push_back({"version", std::string{"transmission-lt 0.2.1"}, {}});
    entries.push_back({"rpc-version", 19, {}});
    entries.push_back({"rpc-version-minimum", 14,
                       {"minimum-rpc-version", "min-rpc-version"}});
    entries.push_back({"rpc-version-semver", std::string{"6.1.0"}, {"version-semver"}});
    entries.push_back({"download-dir", settings.download_dir.string(), {}});
    entries.push_back({"peer-port", static_cast<std::int64_t>(settings.peer_port), {}});
    entries.push_back({"dht-enabled", settings.dht_enabled, {}});
    entries.push_back({"utp-enabled", effective_transport(settings, settings.utp_enabled, "utp"), {}});
    entries.push_back({"tcp-enabled", effective_transport(settings, settings.tcp_enabled, "tcp"), {}});
    entries.push_back({"encryption", settings.encryption, {}});
    entries.push_back({"speed-limit-down", static_cast<std::int64_t>(settings.speed_limit_down), {}});
    entries.push_back({"speed-limit-down-enabled", settings.speed_limit_down_enabled, {}});
    entries.push_back({"speed-limit-up", static_cast<std::int64_t>(settings.speed_limit_up), {}});
    entries.push_back({"speed-limit-up-enabled", settings.speed_limit_up_enabled, {}});
    entries.push_back({"seed-ratio-limit", settings.seed_ratio_limit, {}});
    entries.push_back({"seed-ratio-limited", settings.ratio_limit_enabled, {}});
    entries.push_back({"peer-limit-global", static_cast<std::int64_t>(settings.peer_limit_global), {}});
    entries.push_back({"peer-limit-per-torrent", static_cast<std::int64_t>(settings.peer_limit_per_torrent), {}});
    entries.push_back({"cache-size-mib", static_cast<std::int64_t>(settings.cache_size_mib),
                       {"cache-size-mb", "cache_size_mb"}});
    entries.push_back({"download-queue-enabled", settings.download_queue_enabled, {}});
    entries.push_back({"download-queue-size", static_cast<std::int64_t>(settings.download_queue_size), {}});
    entries.push_back({"seed-queue-enabled", settings.seed_queue_enabled, {}});
    entries.push_back({"seed-queue-size", static_cast<std::int64_t>(settings.seed_queue_size), {}});
    entries.push_back({"queue-stalled-enabled", settings.queue_stalled_enabled, {}});
    entries.push_back({"queue-stalled-minutes", static_cast<std::int64_t>(settings.queue_stalled_minutes), {}});
    entries.push_back({"preallocation", settings.preallocation, {}});
    // Upstream reports preferred-transports as int codes
    // (0=utp, 1=tcp), not strings.
    entries.push_back({"preferred-transports",
                       nlohmann::json(transport_codes(settings.preferred_transports)), {}});
    entries.push_back({"proxy-url", settings.proxy_url ? nlohmann::json(*settings.proxy_url)
                                                       : nlohmann::json(nullptr),
                       {}});
    entries.push_back({"rpc-enabled", settings.rpc_enabled, {}});
    entries.push_back({"rpc-port", static_cast<std::int64_t>(settings.rpc_port), {}});
    entries.push_back({"rpc-url", settings.rpc_url, {}});
    entries.push_back({"rpc-whitelist", settings.rpc_whitelist, {}});
    entries.push_back({"rpc-whitelist-enabled", settings.rpc_whitelist_enabled, {}});
    entries.push_back({"rpc-authentication-required", settings.rpc_authentication_required, {}});
    entries.push_back({"rpc-username", settings.rpc_username, {}});
    entries.push_back({"rpc-host-whitelist", settings.rpc_host_whitelist, {}});
    entries.push_back({"rpc-host-whitelist-enabled", settings.rpc_host_whitelist_enabled, {}});
    entries.push_back({"rpc-bind-address", settings.rpc_bind_address, {}});
    entries.push_back({"anti-brute-force-enabled", settings.anti_brute_force_enabled, {}});
    entries.push_back({"anti-brute-force-threshold",
                       static_cast<std::int64_t>(settings.anti_brute_force_threshold), {}});
    entries.push_back({"alt-speed-down", static_cast<std::int64_t>(settings.alt_speed_down), {}});
    entries.push_back({"alt-speed-enabled", settings.alt_speed_enabled, {}});
    entries.push_back({"alt-speed-time-begin",
                       static_cast<std::int64_t>(settings.alt_speed_time_begin), {}});
    // Upstream reports alt-speed-time-day as a TR_SCHED_* bitmask.
    entries.push_back({"alt-speed-time-day",
                       static_cast<std::int64_t>(sched_day_mask(settings.alt_speed_time_day)), {}});
    entries.push_back({"alt-speed-time-enabled", settings.alt_speed_time_enabled, {}});
    entries.push_back({"alt-speed-time-end",
                       static_cast<std::int64_t>(settings.alt_speed_time_end), {}});
    entries.push_back({"alt-speed-up", static_cast<std::int64_t>(settings.alt_speed_up), {}});
    entries.push_back({"incomplete-dir", settings.incomplete_dir.string(), {}});
    entries.push_back({"incomplete-dir-enabled", settings.incomplete_dir_enabled, {}});
    entries.push_back({"lpd-enabled", settings.lpd_enabled, {}});
    entries.push_back({"pex-enabled", settings.pex_enabled, {}});
    entries.push_back({"port-forwarding-enabled", settings.port_forwarding_enabled, {}});
    entries.push_back({"blocklist-enabled", settings.blocklist_enabled, {}});
    entries.push_back({"blocklist-size", static_cast<std::int64_t>(blocklist_size), {}});
    entries.push_back({"blocklist-url", settings.blocklist_url, {}});
    entries.push_back({"message-level", settings.message_level, {}});
    entries.push_back({"umask", static_cast<std::int64_t>(settings.umask), {}});
    entries.push_back({"idle-seeding-limit", static_cast<std::int64_t>(settings.idle_seeding_limit), {}});
    entries.push_back({"idle-seeding-limit-enabled", settings.idle_seeding_limit_enabled, {}});
    entries.push_back({"peer-port-random-on-start", settings.peer_port_random_on_start, {}});
    entries.push_back({"rename-partial-files", settings.rename_partial_files, {}});
    entries.push_back({"reqq", static_cast<std::int64_t>(settings.reqq), {}});
    entries.push_back({"sequential-download", settings.sequential_download, {}});
    entries.push_back({"start-added-torrents", settings.start_added_torrents, {}});
    entries.push_back({"trash-original-torrent-files", settings.trash_original_torrent_files, {}});
    entries.push_back({"default-trackers", settings.default_trackers, {}});
    entries.push_back({"script-torrent-added-enabled", settings.script_torrent_added_enabled, {}});
    entries.push_back({"script-torrent-added-filename", settings.script_torrent_added_filename, {}});
    entries.push_back({"script-torrent-done-enabled", settings.script_torrent_done_enabled, {}});
    entries.push_back({"script-torrent-done-filename", settings.script_torrent_done_filename, {}});
    entries.push_back({"script-torrent-done-seeding-enabled",
                       settings.script_torrent_done_seeding_enabled, {}});
    entries.push_back({"script-torrent-done-seeding-filename",
                       settings.script_torrent_done_seeding_filename, {}});
    entries.push_back({"download-speed", static_cast<std::int64_t>(status.download_rate), {}});
    entries.push_back({"upload-speed", static_cast<std::int64_t>(status.upload_rate), {}});
    entries.push_back({"active-torrent-count", static_cast<std::int64_t>(torrent_count),
                       {"torrent-count", "torrent_count"}});
    entries.push_back({"config-dir", config_dir.string(), {}});
    entries.push_back({"session-id", session_id, {}});
    {
        std::int64_t free_space = -1;
        std::error_code ec;
        auto const info = std::filesystem::space(settings.download_dir, ec);
        if (!ec)
        {
            free_space = static_cast<std::int64_t>(info.available);
        }
        entries.push_back({"download-dir-free-space", free_space, {}});
    }
    entries.push_back({"units",
                       nlohmann::json{
                           {"speed_units", {"B/s", "KiB/s", "MiB/s", "GiB/s", "TiB/s", "PiB/s"}},
                           {"size_units", {"B", "KiB", "MiB", "GiB", "TiB", "PiB"}},
                           {"memory_units", {"B", "KiB", "MiB", "GiB", "TiB", "PiB"}},
                           {"speed_bytes", std::int64_t{1000}},
                           {"size_bytes", std::int64_t{1024}},
                           {"memory_bytes", std::int64_t{1024}},
                       },
                       {}});

    nlohmann::json out;
    emit(entries, fields, out);
    return out;
}
