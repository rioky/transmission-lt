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

// Transmission status (0-6) from libtorrent state + flags.
// Paused + auto_managed torrents are queued (wait states); paused
// without auto_managed are stopped. checking_resume_data is treated
// as checking (its queue variant is check wait).
int transmission_status(libtorrent::torrent_status const& status)
{
    bool const paused = bool(status.flags & libtorrent::torrent_flags::paused);
    bool const auto_managed = bool(status.flags & libtorrent::torrent_flags::auto_managed);
    auto wait_or_stopped = [&](int wait_code)
    {
        return paused ? (auto_managed ? wait_code : 0) : wait_code;
    };
#if defined(TORRENT_ABI_VERSION) && (TORRENT_ABI_VERSION == 1)
    // queued_for_checking (value 0, deprecated enumerator).
    if (static_cast<int>(status.state) == 0)
    {
        return 1;
    }
#endif
    switch (status.state)
    {
        case libtorrent::torrent_status::checking_files:
        case libtorrent::torrent_status::checking_resume_data:
            return paused ? (auto_managed ? 1 : 0) : 2;
        case libtorrent::torrent_status::seeding:
        case libtorrent::torrent_status::finished:
            return wait_or_stopped(6);
        case libtorrent::torrent_status::downloading:
        case libtorrent::torrent_status::downloading_metadata:
            return wait_or_stopped(4);
        default:
            if (paused)
            {
                return auto_managed ? (status.is_seeding ? 5 : 3) : 0;
            }
            return status.is_seeding ? 6 : 4;
    }
}

} // namespace

nlohmann::json torrent_get_json(libtorrent::torrent_handle const& handle,
                                TorrentMeta const& meta,
                                std::vector<std::string> const& fields)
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
    // Store queue_position 0 means "not queued" (queue policy is a
    // later milestone); a positive value is an own-queue position
    // and wins, otherwise libtorrent's queue position is used.
    std::int64_t const queue_position = meta.queue_position > 0
        ? static_cast<std::int64_t>(meta.queue_position)
        : (have_status ? static_cast<std::int64_t>(static_cast<int>(status.queue_position))
                       : static_cast<std::int64_t>(meta.queue_position));

    // Static torrent_info, when status() carried it.
    std::shared_ptr<const libtorrent::torrent_info> info;
    if (have_status)
    {
        info = status.torrent_file.lock();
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
    std::int64_t upload_limit_kib = 0;
    bool upload_limited = false;
    if (have_status && handle.is_valid()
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
    std::int64_t download_limit_kib = 0;
    bool download_limited = false;
    if (have_status && handle.is_valid()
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

    std::int64_t const have_valid = info
        ? std::min<std::int64_t>(static_cast<std::int64_t>(status.num_pieces)
                                 * static_cast<std::int64_t>(info->piece_length()),
                                 info->total_size())
        : (have_status ? status.total_done : 0);

    std::int64_t eta = -1;
    if (have_status && !status.is_seeding)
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
            eta = -1;
        }
    }

    // --- entries -----------------------------------------------------
    // Exact: status counters/rates, all_time_*, is_* flags, handle
    // limits, meta id/name/hash/dir/labels/queue, torrent_info fields.
    // Approximate: status (queue heuristic), seeders/leechers (connected
    // peers only, not swarm counts), error (errc ? 6 : 0), error_string
    // (errc.message()), activity_date (last_seen_complete, else
    // added_date), last_announce_time (0), next_announce_time
    // (now + next_announce), percent_* (wanted/total bytes, see above),
    // left_until_done (total_wanted - total_wanted_done), eta,
    // availability (piece_availability, -1 overlay), peer_limit
    // (status.connections_limit, -1 -> 0), upload/download limits
    // (handle B/s -> KiB/s truncated), have_valid, is_stalled,
    // peers_sending/getting_from_us (payload-rate proxy),
    // seconds_downloading (active - finished), seconds_seeding.
    // Placeholders: corrupt_ever 0, bandwidth_priority 0,
    // announce_response "", recheck_progress (checking progress only),
    // peers / trackers [] (nested objects are M2.1).
    std::vector<Entry> entries;
    entries.push_back({"id", meta.id, {}});
    entries.push_back({"name", name, {}});
    entries.push_back({"info_hash", info_hash, {"hash_string"}});
    entries.push_back({"hash_string", info_hash, {}});
    entries.push_back({"download_dir", download_dir, {}});
    entries.push_back({"total_size", total_size, {}});
    entries.push_back({"percent_done", percent_done, {}});
    entries.push_back({"percent_complete", percent_complete, {}});
    entries.push_back({"status", have_status ? transmission_status(status) : 0, {}});
    entries.push_back({"error", have_status && status.errc != libtorrent::error_code{} ? 6 : 0, {}});
    entries.push_back({"error_string",
                       have_status && status.errc != libtorrent::error_code{} ? status.errc.message()
                                                                             : std::string{},
                       {}});
    entries.push_back({"rate_download", have_status ? static_cast<std::int64_t>(status.download_payload_rate) : std::int64_t{0}, {}});
    entries.push_back({"rate_upload", have_status ? static_cast<std::int64_t>(status.upload_payload_rate) : std::int64_t{0}, {}});
    entries.push_back({"uploaded_ever", have_status ? status.all_time_upload : std::int64_t{0}, {}});
    entries.push_back({"downloaded_ever", have_status ? status.all_time_download : std::int64_t{0}, {}});
    entries.push_back({"upload_ratio",
                       have_status && status.all_time_download > 0
                           ? static_cast<double>(status.all_time_upload)
                                 / static_cast<double>(status.all_time_download)
                           : -1.0,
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
    std::int64_t const peer_limit = have_status
        ? (status.connections_limit < 0 ? std::int64_t{0} : static_cast<std::int64_t>(status.connections_limit))
        : std::int64_t{0};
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
    entries.push_back({"availability", availability, {}});
    entries.push_back({"upload_limit", upload_limit_kib, {}});
    entries.push_back({"upload_limited", upload_limited, {"upload_limit_enabled", "upload-limited-enabled"}});
    entries.push_back({"download_limit", download_limit_kib, {}});
    entries.push_back({"download_limited", download_limited, {"download_limit_enabled", "download-limited-enabled"}});
    entries.push_back({"metadata_percent_complete", have_status && status.has_metadata ? 1.0 : 0.0, {}});
    entries.push_back({"is_finished", have_status && status.is_finished, {}});
    entries.push_back({"is_stalled",
                       have_status
                           && !(bool(status.flags & libtorrent::torrent_flags::paused))
                           && (status.state == libtorrent::torrent_status::downloading
                               || status.state == libtorrent::torrent_status::downloading_metadata)
                           && status.download_payload_rate == 0 && status.upload_payload_rate == 0,
                       {}});
    entries.push_back({"is_private", info ? info->priv() : false, {}});
    entries.push_back({"piece_count", info ? static_cast<std::int64_t>(info->num_pieces()) : std::int64_t{0}, {}});
    entries.push_back({"piece_size", info ? static_cast<std::int64_t>(info->piece_length()) : std::int64_t{0}, {}});
    entries.push_back({"have_valid", have_valid, {}});
    entries.push_back({"comment", info ? info->comment() : std::string{}, {}});
    entries.push_back({"creator", info ? info->creator() : std::string{}, {}});
    entries.push_back({"date_created", info ? static_cast<std::int64_t>(info->creation_date()) : std::int64_t{0}, {}});
    entries.push_back({"corrupt_ever", std::int64_t{0}, {}});
    entries.push_back({"bandwidth_priority", std::int64_t{0}, {}});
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
    entries.push_back({"honors_session_limits", true, {}});
    entries.push_back({"sequential_download",
                       have_status && bool(status.flags & libtorrent::torrent_flags::sequential_download),
                       {}});
    entries.push_back({"peers", nlohmann::json::array(), {}});
    entries.push_back({"trackers", nlohmann::json::array(), {}});
    entries.push_back({"manual_announce_time", std::int64_t{0}, {}});

    nlohmann::json out;
    emit(entries, fields, out);
    return out;
}

nlohmann::json session_get_json(Settings const& settings,
                                libtorrent::session_status const& status,
                                std::size_t torrent_count)
{
    // No `fields` parameter in this signature: always all fields.
    std::vector<std::string> const fields;
    // Exact: straight Settings copies (KiB/s, minutes, flags) and
    // the constants. Approximate / derived: tcp/utp-enabled
    // (effective, see effective_transport), blocklist-size 0,
    // active-torrent-count (the count passed in; no active/paused
    // split), download/upload-speed (session_status B/s rates,
    // ABI 1 only). umask is returned as the stored integer (decimal
    // rendering of the usual octal value, as in settings.json).
    std::vector<Entry> entries;
    entries.push_back({"version", std::string{"transmission-lt 0.1.0"}, {}});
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
    entries.push_back({"preferred-transports", nlohmann::json(settings.preferred_transports), {}});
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
    entries.push_back({"alt-speed-time-day", settings.alt_speed_time_day, {}});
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
    entries.push_back({"blocklist-size", std::int64_t{0}, {}});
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

    nlohmann::json out;
    emit(entries, fields, out);
    return out;
}
