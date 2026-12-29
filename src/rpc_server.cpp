#include "rpc_server.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <ctime>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <utility>

#include <libtorrent/announce_entry.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_status.hpp>
#include <libtorrent/torrent_handle.hpp>

#include "rpc_fields.hpp"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace
{

// --- header / JSON helpers -------------------------------------------------

// HttpRequest.headers keys are lower-case by contract.
std::optional<std::string> get_header(HttpRequest const& req, std::string const& lower_key)
{
    if (auto it = req.headers.find(lower_key); it != req.headers.end())
    {
        return it->second;
    }
    return std::nullopt;
}

// Find a key, trying the hyphenated spelling first then the
// underscore spelling ("download-limit" / "download_limit"). The
// legacy dialect is hyphenated; the underscore form is accepted
// for clients that send it.
nlohmann::json const* arg_find(nlohmann::json const& args, std::string const& hyphen_key)
{
    if (auto it = args.find(hyphen_key); it != args.end())
    {
        return &*it;
    }
    std::string underscored = hyphen_key;
    std::replace(underscored.begin(), underscored.end(), '-', '_');
    if (auto it = args.find(underscored); it != args.end())
    {
        return &*it;
    }
    return nullptr;
}

// Insert a value under every spelling of a snake_case key
// (snake_case, hyphenated, camelCase), as session-get / torrent-get
// do via emit(). Legacy clients read the hyphenated form, current
// ones the snake_case form; emitting only one spelling leaves the
// other dialect looking up a missing member.
void put_aliases(nlohmann::json& out, std::string_view snake, nlohmann::json value)
{
    out[std::string(snake)] = value;
    std::string hyphen;
    std::string camel;
    bool capitalise_next = false;
    for (char ch : snake)
    {
        if (ch == '_')
        {
            hyphen.push_back('-');
            capitalise_next = true;
            continue;
        }
        hyphen.push_back(ch);
        camel.push_back(capitalise_next
                            ? static_cast<char>(std::toupper(static_cast<unsigned char>(ch)))
                            : ch);
        capitalise_next = false;
    }
    if (hyphen != snake)
    {
        out[hyphen] = value;
    }
    if (!camel.empty() && camel != snake && camel != hyphen)
    {
        out[camel] = value;
    }
}

bool get_bool_arg(nlohmann::json const& args, std::string const& key, bool fallback)
{
    if (auto const* value = arg_find(args, key); value != nullptr && value->is_boolean())
    {
        return value->get<bool>();
    }
    return fallback;
}

std::optional<bool> get_bool_arg_opt(nlohmann::json const& args, std::string const& key)
{
    if (auto const* value = arg_find(args, key); value != nullptr && value->is_boolean())
    {
        return value->get<bool>();
    }
    return std::nullopt;
}

// Integer argument as std::optional<int>; nullopt when absent or
// not a JSON number. Out-of-int-range values are clamped.
std::optional<int> get_int_arg(nlohmann::json const& args, std::string const& key)
{
    auto const* value = arg_find(args, key);
    if (value == nullptr || !value->is_number())
    {
        return std::nullopt;
    }
    auto const raw = value->get<std::int64_t>();
    if (raw < static_cast<std::int64_t>(std::numeric_limits<int>::min()))
    {
        return std::numeric_limits<int>::min();
    }
    if (raw > static_cast<std::int64_t>(std::numeric_limits<int>::max()))
    {
        return std::numeric_limits<int>::max();
    }
    return static_cast<int>(raw);
}

std::optional<std::string> get_string_arg(nlohmann::json const& args, std::string const& key)
{
    if (auto const* value = arg_find(args, key); value != nullptr && value->is_string())
    {
        return value->get<std::string>();
    }
    return std::nullopt;
}

std::vector<std::string> get_string_vector_arg(nlohmann::json const& args, std::string const& key)
{
    std::vector<std::string> out;
    if (auto const* value = arg_find(args, key); value != nullptr && value->is_array())
    {
        for (auto const& element : *value)
        {
            if (element.is_string())
            {
                out.push_back(element.get<std::string>());
            }
        }
    }
    return out;
}

// Integer index array (file indices). Empty when absent / not an array;
// callers treat empty as "all files", per the torrent-set spec.
std::vector<int> get_int_vector_arg(nlohmann::json const& args, std::string const& key)
{
    std::vector<int> out;
    if (auto const* value = arg_find(args, key); value != nullptr && value->is_array())
    {
        for (auto const& element : *value)
        {
            if (element.is_number_integer() || element.is_number_unsigned())
            {
                out.push_back(static_cast<int>(element.get<std::int64_t>()));
            }
        }
    }
    return out;
}

// A string argument spelled either as a single string or as an
// array of strings (tracker_add and the single-string tracker
// forms). Empty when absent or of another shape.
std::vector<std::string> string_or_string_vector_arg(nlohmann::json const& args,
                                                     std::string const& key)
{
    std::vector<std::string> out;
    if (auto const* value = arg_find(args, key); value != nullptr)
    {
        if (value->is_string())
        {
            out.push_back(value->get<std::string>());
        }
        else if (value->is_array())
        {
            for (auto const& element : *value)
            {
                if (element.is_string())
                {
                    out.push_back(element.get<std::string>());
                }
            }
        }
    }
    return out;
}

// Tracker URLs of `id` in handle.trackers() order, i.e. indexed by
// the tracker ids used by tracker_remove / tracker_replace. Empty
// when the handle is unavailable.
std::vector<std::string> tracker_urls_for_id(TorrentStore const& store, int id)
{
    std::vector<std::string> out;
    auto const found = store.handle(id);
    if (!found)
    {
        return out;
    }
    try
    {
        for (auto const& entry : found->trackers())
        {
            out.push_back(entry.url);
        }
    }
    catch (...)
    {
    }
    return out;
}

// A JSON object mapping stringified file indices to values, e.g.
// {"0": -1, "2": true} for the legacy priority / wanted maps.
std::vector<std::pair<int, nlohmann::json>> get_index_map_arg(
    nlohmann::json const& args, std::string const& key)
{
    std::vector<std::pair<int, nlohmann::json>> out;
    if (auto const* value = arg_find(args, key); value != nullptr && value->is_object())
    {
        for (auto it = value->begin(); it != value->end(); ++it)
        {
            try
            {
                out.emplace_back(std::stoi(it.key()), it.value());
            }
            catch (...)
            {
            }
        }
    }
    return out;
}

// --- Host whitelist ------------------------------------------------------

// Parses an IPv4 or IPv6 address into `out` (4 or 16 bytes used,
// family returned via `family`). False on bad input.
bool parse_ip(std::string_view text, std::array<unsigned char, 16>& out, int& family)
{
    std::string const copy(text);
    if (::inet_pton(AF_INET, copy.c_str(), out.data()) == 1)
    {
        family = AF_INET;
        return true;
    }
    if (::inet_pton(AF_INET6, copy.c_str(), out.data()) == 1)
    {
        family = AF_INET6;
        return true;
    }
    return false;
}

// `whitelist` is one entry per line: "*", an exact address, or a CIDR
// range ("192.168.1.0/24", "2001:db8::/32"). Blank lines are ignored.
bool host_in_whitelist(std::string const& address, std::string const& whitelist)
{
    std::array<unsigned char, 16> addr{};
    int family = 0;
    if (!parse_ip(address, addr, family))
    {
        return false;
    }
    std::istringstream lines(whitelist);
    for (std::string line; std::getline(lines, line);)
    {
        std::string_view entry(line);
        while (!entry.empty() && (entry.front() == ' ' || entry.front() == '\t'))
        {
            entry.remove_prefix(1);
        }
        while (!entry.empty() && (entry.back() == ' ' || entry.back() == '\t' || entry.back() == '\r'))
        {
            entry.remove_suffix(1);
        }
        if (entry.empty())
        {
            continue;
        }
        if (entry == "*")
        {
            return true;
        }
        // IPv4 wildcard, e.g. "192.168.1.*" (upstream tr_wildmat):
        // each dotted part is "*" or a literal octet.
        if (family == AF_INET && entry.find('*') != std::string_view::npos
            && entry.find('/') == std::string_view::npos)
        {
            std::vector<std::string_view> parts;
            std::size_t start = 0;
            while (start <= entry.size())
            {
                auto const dot = entry.find('.', start);
                parts.push_back(entry.substr(start, dot == std::string_view::npos
                                                  ? std::string_view::npos
                                                  : dot - start));
                if (dot == std::string_view::npos)
                {
                    break;
                }
                start = dot + 1;
            }
            if (parts.size() == 4)
            {
                bool match = true;
                for (int octet = 0; octet < 4 && match; ++octet)
                {
                    if (parts[static_cast<std::size_t>(octet)] == "*")
                    {
                        continue;
                    }
                    try
                    {
                        match = std::stoi(std::string(parts[static_cast<std::size_t>(octet)]))
                            == addr[static_cast<std::size_t>(octet)];
                    }
                    catch (...)
                    {
                        match = false;
                    }
                }
                if (match)
                {
                    return true;
                }
            }
            continue;
        }
        std::array<unsigned char, 16> network{};
        int network_family = 0;
        int prefix = -1;
        if (auto const slash = entry.find('/'); slash != std::string_view::npos)
        {
            if (!parse_ip(entry.substr(0, slash), network, network_family))
            {
                continue;
            }
            try
            {
                prefix = std::stoi(std::string(entry.substr(slash + 1)));
            }
            catch (...)
            {
                continue;
            }
        }
        else if (!parse_ip(entry, network, network_family))
        {
            continue;
        }
        if (network_family != family)
        {
            continue;
        }
        std::size_t const byte_count = family == AF_INET ? 4 : 16;
        if (prefix < 0)
        {
            prefix = static_cast<int>(byte_count) * 8;
        }
        if (prefix < 0 || prefix > static_cast<int>(byte_count) * 8)
        {
            continue;
        }
        bool match = true;
        for (int bit = 0; bit < prefix; ++bit)
        {
            if (((addr[static_cast<std::size_t>(bit) / 8] >> (7 - (bit % 8))) & 1u)
                != ((network[static_cast<std::size_t>(bit) / 8] >> (7 - (bit % 8))) & 1u))
            {
                match = false;
                break;
            }
        }
        if (match)
        {
            return true;
        }
    }
    return false;
}

// rpc-whitelist is comma-separated ("127.0.0.1,::1"), unlike
// rpc-host-whitelist's one-entry-per-line form. Entries may be
// exact addresses, CIDR ranges, or "*": normalise commas to
// newlines and reuse host_in_whitelist() (which trims entries).
bool ip_in_comma_list(std::string const& address, std::string const& comma_list)
{
    std::string lines = comma_list;
    std::replace(lines.begin(), lines.end(), ',', '\n');
    return host_in_whitelist(address, lines);
}

// --- Settings mutation helpers (session-set) -------------------------------
// Same "only overwrite when present and of the expected type" rule
// as settings.cpp, but writing into a live Settings instead of
// loading from a file.

void take_bool(nlohmann::json const& args, char const* key, bool& dst)
{
    if (auto it = args.find(key); it != args.end() && it->is_boolean())
    {
        dst = it->get<bool>();
    }
}

template<typename Int>
void take_uint(nlohmann::json const& args, char const* key, Int& dst)
{
    if (auto it = args.find(key); it != args.end()
        && (it->is_number_integer() || it->is_number_unsigned()))
    {
        auto const value = it->get<std::int64_t>();
        if (value >= 0 && value <= static_cast<std::int64_t>(std::numeric_limits<Int>::max()))
        {
            dst = static_cast<Int>(value);
        }
    }
}

void take_double(nlohmann::json const& args, char const* key, double& dst)
{
    if (auto it = args.find(key); it != args.end() && it->is_number())
    {
        dst = it->get<double>();
    }
}

void take_string(nlohmann::json const& args, char const* key, std::string& dst)
{
    if (auto it = args.find(key); it != args.end() && it->is_string())
    {
        dst = it->get<std::string>();
    }
}

void take_path(nlohmann::json const& args, char const* key, std::filesystem::path& dst)
{
    if (auto it = args.find(key); it != args.end() && it->is_string())
    {
        dst = it->get<std::string>();
    }
}

void take_string_vector(nlohmann::json const& args, char const* key,
                        std::vector<std::string>& dst)
{
    if (auto it = args.find(key); it != args.end() && it->is_array())
    {
        std::vector<std::string> parsed;
        for (auto const& element : *it)
        {
            if (!element.is_string())
            {
                return; // keep current on a malformed array
            }
            parsed.push_back(element.get<std::string>());
        }
        dst = std::move(parsed);
    }
}

// Applies every recognised session-set key to `settings`.
// Unknown keys and getter-only keys are silently ignored, as
// upstream. Numbers are ints except seed-ratio-limit (double);
// speeds are KiB/s. The caller propagates the result to the
// TorrentStore / Engine and saves it.
void apply_session_set(Settings& settings, nlohmann::json args)
{
    // Accept snake_case and camelCase spellings too (upstream's
    // session-set takes all of them): normalize every key to
    // hyphenated form before the take_* calls.
    for (auto it = args.begin(); it != args.end(); ++it)
    {
        std::string kebab;
        for (char ch : it.key())
        {
            if (ch == '_')
            {
                kebab += '-';
                continue;
            }
            if (std::isupper(static_cast<unsigned char>(ch)))
            {
                kebab += '-';
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            kebab += ch;
        }
        if (kebab != it.key() && args.find(kebab) == args.end())
        {
            args[kebab] = it.value();
        }
    }
    // int spellings upstream also accepts: alt-speed-time-day as a
    // TR_SCHED_* bitmask, preferred-transports as [0=utp, 1=tcp],
    // encryption as [0=allowed, 1=preferred, 2=required].
    if (auto it = args.find("alt-speed-time-day"); it != args.end()
        && (it->is_number_integer() || it->is_number_unsigned()))
    {
        *it = sched_day_name(static_cast<int>(it->get<std::int64_t>()));
    }
    if (auto it = args.find("preferred-transports"); it != args.end() && it->is_array())
    {
        bool has_int = false;
        for (auto const& el : *it)
        {
            has_int = has_int || el.is_number();
        }
        if (has_int)
        {
            nlohmann::json converted = nlohmann::json::array();
            for (auto const& el : *it)
            {
                if (el.is_number())
                {
                    auto const code = el.get<std::int64_t>();
                    if (code == 0)
                    {
                        converted.push_back("utp");
                    }
                    else if (code == 1)
                    {
                        converted.push_back("tcp");
                    }
                }
                else if (el.is_string())
                {
                    converted.push_back(el.get<std::string>());
                }
            }
            *it = std::move(converted);
        }
    }
    if (auto it = args.find("encryption"); it != args.end()
        && (it->is_number_integer() || it->is_number_unsigned()))
    {
        static constexpr char const* names[] = { "allowed", "preferred", "required" };
        auto const value = it->get<std::int64_t>();
        if (value >= 0 && value < 3)
        {
            *it = names[value];
        }
    }
    // Booleans.
    take_bool(args, "announce-ip-enabled", settings.announce_ip_enabled);
    take_bool(args, "blocklist-enabled", settings.blocklist_enabled);
    take_bool(args, "dht-enabled", settings.dht_enabled);
    take_bool(args, "download-queue-enabled", settings.download_queue_enabled);
    take_bool(args, "idle-seeding-limit-enabled", settings.idle_seeding_limit_enabled);
    take_bool(args, "incomplete-dir-enabled", settings.incomplete_dir_enabled);
    take_bool(args, "rename-partial-files", settings.rename_partial_files);
    take_bool(args, "lpd-enabled", settings.lpd_enabled);
    take_bool(args, "peer-port-random-on-start", settings.peer_port_random_on_start);
    take_bool(args, "pex-enabled", settings.pex_enabled);
    take_bool(args, "port-forwarding-enabled", settings.port_forwarding_enabled);
    take_bool(args, "queue-stalled-enabled", settings.queue_stalled_enabled);
    take_bool(args, "seed-ratio-limited", settings.ratio_limit_enabled);
    take_bool(args, "script-torrent-added-enabled", settings.script_torrent_added_enabled);
    take_bool(args, "script-torrent-done-enabled", settings.script_torrent_done_enabled);
    take_bool(args, "script-torrent-done-seeding-enabled",
              settings.script_torrent_done_seeding_enabled);
    take_bool(args, "seed-queue-enabled", settings.seed_queue_enabled);
    take_bool(args, "sequential-download", settings.sequential_download);
    take_bool(args, "trash-original-torrent-files", settings.trash_original_torrent_files);
    take_bool(args, "scrape-paused-torrents-enabled", settings.scrape_paused_torrents_enabled);
    take_bool(args, "start-added-torrents", settings.start_added_torrents);
    take_bool(args, "speed-limit-down-enabled", settings.speed_limit_down_enabled);
    take_bool(args, "speed-limit-up-enabled", settings.speed_limit_up_enabled);
    take_bool(args, "tcp-enabled", settings.tcp_enabled);
    take_bool(args, "torrent-complete-verify-enabled", settings.torrent_complete_verify_enabled);
    take_bool(args, "utp-enabled", settings.utp_enabled);
    take_bool(args, "alt-speed-enabled", settings.alt_speed_enabled);
    take_bool(args, "alt-speed-time-enabled", settings.alt_speed_time_enabled);
    take_bool(args, "rpc-enabled", settings.rpc_enabled);
    take_bool(args, "rpc-authentication-required", settings.rpc_authentication_required);
    take_bool(args, "anti-brute-force-enabled", settings.anti_brute_force_enabled);
    take_bool(args, "rpc-host-whitelist-enabled", settings.rpc_host_whitelist_enabled);
    take_bool(args, "rpc-whitelist-enabled", settings.rpc_whitelist_enabled);

    // Numbers.
    take_double(args, "seed-ratio-limit", settings.seed_ratio_limit);
    take_double(args, "ratio-limit", settings.seed_ratio_limit); // legacy Tr4 name
    take_bool(args, "ratio-limit-enabled", settings.ratio_limit_enabled);
    take_uint(args, "cache-size-mib", settings.cache_size_mib);
    take_uint(args, "cache-size-mb", settings.cache_size_mib); // GUI spelling alias
    take_uint(args, "download-queue-size", settings.download_queue_size);
    take_uint(args, "peer-limit-global", settings.peer_limit_global);
    take_uint(args, "peer-limit-per-torrent", settings.peer_limit_per_torrent);
    // Upstream's peer limits are uint16_t.
    settings.peer_limit_global = std::min<std::uint32_t>(settings.peer_limit_global, 65535);
    settings.peer_limit_per_torrent = std::min<std::uint32_t>(settings.peer_limit_per_torrent, 65535);
    take_uint(args, "queue-stalled-minutes", settings.queue_stalled_minutes);
    take_uint(args, "reqq", settings.reqq);
    take_uint(args, "seed-queue-size", settings.seed_queue_size);
    take_uint(args, "speed-limit-down", settings.speed_limit_down);
    take_uint(args, "speed-limit-up", settings.speed_limit_up);
    take_uint(args, "upload-slots-per-torrent", settings.upload_slots_per_torrent);
    take_uint(args, "idle-seeding-limit", settings.idle_seeding_limit);
    take_uint(args, "sleep-per-seconds-during-verify", settings.sleep_per_seconds_during_verify);
    take_uint(args, "peer-port", settings.peer_port);
    take_uint(args, "peer-port-random-low", settings.peer_port_random_low);
    take_uint(args, "peer-port-random-high", settings.peer_port_random_high);
    take_uint(args, "peer-socket-diffserv", settings.peer_socket_diffserv);
    take_uint(args, "umask", settings.umask);
    take_uint(args, "alt-speed-down", settings.alt_speed_down);
    take_uint(args, "alt-speed-up", settings.alt_speed_up);
    take_uint(args, "alt-speed-time-begin", settings.alt_speed_time_begin);
    take_uint(args, "alt-speed-time-end", settings.alt_speed_time_end);
    take_uint(args, "anti-brute-force-threshold", settings.anti_brute_force_threshold);
    take_uint(args, "rpc-socket-mode", settings.rpc_socket_mode);
    take_uint(args, "rpc-port", settings.rpc_port);

    // Vectors / strings / paths.
    take_string_vector(args, "preferred-transports", settings.preferred_transports);
    take_string_vector(args, "ip-endpoints-ipv4", settings.ip_endpoints_ipv4);
    take_string_vector(args, "ip-endpoints-ipv6", settings.ip_endpoints_ipv6);
    take_string(args, "announce-ip", settings.announce_ip);
    take_string(args, "bind-address-ipv4", settings.bind_address_ipv4);
    take_string(args, "bind-address-ipv6", settings.bind_address_ipv6);
    take_string(args, "blocklist-url", settings.blocklist_url);
    take_string(args, "default-trackers", settings.default_trackers);
    take_path(args, "download-dir", settings.download_dir);
    take_path(args, "incomplete-dir", settings.incomplete_dir);
    take_string(args, "peer-congestion-algorithm", settings.peer_congestion_algorithm);
    take_string(args, "script-torrent-added-filename", settings.script_torrent_added_filename);
    take_string(args, "script-torrent-done-filename", settings.script_torrent_done_filename);
    take_string(args, "script-torrent-done-seeding-filename",
                settings.script_torrent_done_seeding_filename);
    take_string(args, "encryption", settings.encryption);
    take_string(args, "preallocation", settings.preallocation);
    take_string(args, "torrent-added-verify-mode", settings.torrent_added_verify_mode);
    take_string(args, "message-level", settings.message_level);
    take_string(args, "alt-speed-time-day", settings.alt_speed_time_day);
    take_string(args, "rpc-bind-address", settings.rpc_bind_address);
    take_string(args, "rpc-host-whitelist", settings.rpc_host_whitelist);
    take_string(args, "rpc-password", settings.rpc_password);
    take_string(args, "rpc-url", settings.rpc_url);
    take_string(args, "rpc-username", settings.rpc_username);
    take_string(args, "rpc-whitelist", settings.rpc_whitelist);
    if (auto it = args.find("proxy-url"); it != args.end())
    {
        if (it->is_null())
        {
            settings.proxy_url.reset();
        }
        else if (it->is_string())
        {
            settings.proxy_url = it->get<std::string>();
        }
    }
}

// --- base64 (standard alphabet) ---------------------------------------------

// Decodes base64 to bytes. Whitespace is skipped, '=' padding ends
// the input, and an invalid character ends the decode early. The
// result may be empty for an empty / undecodable input.
std::vector<char> decode_base64(std::string const& encoded)
{
    auto value_of = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::vector<char> out;
    std::vector<int> sextets;
    for (char c : encoded)
    {
        if (std::isspace(static_cast<unsigned char>(c)) != 0)
        {
            continue;
        }
        if (c == '=')
        {
            break;
        }
        int const value = value_of(c);
        if (value < 0)
        {
            break;
        }
        sextets.push_back(value);
        if (sextets.size() == 4)
        {
            out.push_back(static_cast<char>((sextets[0] << 2) | (sextets[1] >> 4)));
            out.push_back(static_cast<char>(((sextets[1] & 0xF) << 4) | (sextets[2] >> 2)));
            out.push_back(static_cast<char>(((sextets[2] & 0x3) << 6) | sextets[3]));
            sextets.clear();
        }
    }
    if (sextets.size() == 2)
    {
        out.push_back(static_cast<char>((sextets[0] << 2) | (sextets[1] >> 4)));
    }
    else if (sextets.size() == 3)
    {
        out.push_back(static_cast<char>((sextets[0] << 2) | (sextets[1] >> 4)));
        out.push_back(static_cast<char>(((sextets[1] & 0xF) << 4) | (sextets[2] >> 2)));
    }
    return out;
}

std::string decode_base64_string(std::string const& encoded)
{
    std::vector<char> bytes = decode_base64(encoded);
    return std::string(bytes.begin(), bytes.end());
}

// --- id resolution -----------------------------------------------------------

std::string lowercased(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

// Uppercase hex of a binary sha1_hash (sha1_hash::to_string() returns
// the 20 raw bytes, not hex) — the spelling Transmission uses for
// infoHash / hashString.
std::string hash_string_hex(libtorrent::sha1_hash const& hash)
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

// Resolves one ids element: an integer id, or a string — either an
// info-hash (case-insensitive, optionally "urn:btih:..." prefixed)
// or a numeric id in string form.
std::optional<int> parse_id_value(nlohmann::json const& element,
                                  std::vector<TorrentMeta> const& metas)
{
    if (element.is_number_integer() || element.is_number_unsigned())
    {
        auto const raw = element.get<std::int64_t>();
        if (raw >= std::numeric_limits<int>::min()
            && raw <= std::numeric_limits<int>::max())
        {
            return static_cast<int>(raw);
        }
        return std::nullopt;
    }
    if (!element.is_string())
    {
        return std::nullopt;
    }
    std::string text = element.get<std::string>();
    // Strip an "urn:btih:" prefix (case-insensitive) if present.
    std::string const lowered = lowercased(text);
    if (auto const pos = lowered.find("btih:"); pos != std::string::npos)
    {
        text = text.substr(pos + 5);
        if (!text.empty() && text.front() == ':')
        {
            text.erase(text.begin());
        }
    }
    std::string const wanted = lowercased(text);
    for (auto const& meta : metas)
    {
        // sha1_hash::to_string() is the 20 raw bytes, not hex: compare
        // against the uppercase hex form (case-insensitively), and
        // also against the raw bytes for a binary-spelled hash.
        if (meta.has_info_hash
            && (lowercased(hash_string_hex(meta.info_hash)) == wanted
                || lowercased(meta.info_hash.to_string()) == wanted))
        {
            return meta.id;
        }
    }
    // Numeric string form of an id.
    if (!wanted.empty()
        && (std::isdigit(static_cast<unsigned char>(wanted.front())) != 0
            || (wanted.size() > 1 && wanted.front() == '-'
                && std::isdigit(static_cast<unsigned char>(wanted[1])) != 0)))
    {
        try
        {
            std::size_t consumed = 0;
            long const parsed = std::stol(wanted, &consumed);
            if (consumed == wanted.size())
            {
                return static_cast<int>(parsed);
            }
        }
        catch (...)
        {
        }
    }
    return std::nullopt;
}

std::vector<int> all_meta_ids(std::vector<TorrentMeta> const& metas)
{
    std::vector<int> ids;
    ids.reserve(metas.size());
    for (auto const& meta : metas)
    {
        ids.push_back(meta.id);
    }
    return ids;
}

// Resolves arguments.ids to concrete torrent ids, in request order
// (metas order when ids is absent / "all" / "recently-active").
// "recently-active" resolves like "all" (all current torrents);
// torrent-get additionally reports the removed list for it.
// Unresolvable elements are skipped and duplicates are dropped.
std::vector<int> resolve_ids(nlohmann::json const& args,
                             std::vector<TorrentMeta> const& metas)
{
    auto const it = args.find("ids");
    if (it == args.end())
    {
        return all_meta_ids(metas);
    }
    if (it->is_string())
    {
        std::string const value = it->get<std::string>();
        if (value == "all" || value == "recently-active" || value == "recently_active")
        {
            return all_meta_ids(metas);
        }
        if (auto const id = parse_id_value(*it, metas); id.has_value())
        {
            return {*id};
        }
        return {};
    }
    if (it->is_number_integer() || it->is_number_unsigned())
    {
        if (auto const id = parse_id_value(*it, metas); id.has_value())
        {
            return {*id};
        }
        return {};
    }
    if (it->is_array())
    {
        std::vector<int> ids;
        std::set<int> seen;
        for (auto const& element : *it)
        {
            if (auto const id = parse_id_value(element, metas); id.has_value()
                && seen.insert(*id).second)
            {
                ids.push_back(*id);
            }
        }
        return ids;
    }
    return all_meta_ids(metas);
}

// --- port-test -----------------------------------------------------------------

// Builds a minimal DNS A-query for "example.com": 12-byte header
// (random transaction id, recursion desired, one question) followed
// by the wire-format name and QTYPE=A / QCLASS=IN. The reply only
// counts if its first two bytes echo the transaction id, so a stray
// packet on the socket cannot fake a successful probe.
std::array<unsigned char, 30> build_dns_a_query(std::uint16_t transaction_id)
{
    std::array<unsigned char, 30> query{};
    auto put16 = [&query](std::size_t offset, std::uint16_t value) {
        query[offset] = static_cast<unsigned char>(value >> 8);
        query[offset + 1] = static_cast<unsigned char>(value & 0xFFu);
    };
    put16(0, transaction_id);
    put16(2, 0x0100); // RD: recursion desired
    put16(4, 1);      // QDCOUNT
    // ANCOUNT / NSCOUNT / ARCOUNT stay zero.
    std::size_t offset = 12;
    auto put_label = [&query, &offset](std::string_view label) {
        query[offset++] = static_cast<unsigned char>(label.size());
        std::copy(label.begin(), label.end(), query.data() + offset);
        offset += label.size();
    };
    put_label("example");
    put_label("com");
    query[offset++] = 0; // root label terminates the name
    put16(offset, 1);    // QTYPE A
    offset += 2;
    put16(offset, 1); // QCLASS IN
    return query;
}

std::uint16_t random_transaction_id()
{
    std::random_device device;
    return static_cast<std::uint16_t>(device());
}

// `timeval` for the time left until a deadline, clamped to at least
// 1 us so a sub-microsecond remainder still waits instead of polling.
timeval timeval_from_remaining(std::chrono::steady_clock::duration remaining)
{
    if (remaining <= std::chrono::steady_clock::duration::zero())
    {
        return timeval{0, 0};
    }
    auto microseconds = std::chrono::duration_cast<std::chrono::microseconds>(remaining).count();
    if (microseconds <= 0)
    {
        microseconds = 1;
    }
    return timeval{static_cast<long>(microseconds / 1'000'000),
                  static_cast<long>(microseconds % 1'000'000)};
}

// NAT probe: a UDP socket bound to the peer port when bindable,
// otherwise an ephemeral port since the daemon usually holds
// peer_port itself, sends a DNS A-query for "example.com" to a
// public resolver on port 53 and waits up to 2 seconds (per
// server) for a reply echoing the query's transaction id. Only a
// matching-id reply counts, so the packet having to come back to
// the peer port proves the router forwards that port. IPv4 probes
// 8.8.8.8 then 1.1.1.1; IPv6 probes 2001:4860:4860::8888 then
// 2606:4700:4700::1111, each with a fresh transaction id.
bool test_port(std::uint16_t peer_port, bool ipv6)
{
    static constexpr std::array<char const*, 2> k_ipv4_servers{"8.8.8.8", "1.1.1.1"};
    static constexpr std::array<char const*, 2> k_ipv6_servers{
        "2001:4860:4860::8888", "2606:4700:4700::1111"};
    auto const& servers = ipv6 ? k_ipv6_servers : k_ipv4_servers;

#if defined(_WIN32)
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        return false;
    }
    struct WinsockGuard
    {
        ~WinsockGuard() { WSACleanup(); }
    } guard;

    SOCKET sock = socket(ipv6 ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET)
    {
        return false;
    }
    struct SocketGuard
    {
        SOCKET sock;
        ~SocketGuard() { closesocket(sock); }
    } socket_guard{sock};

    sockaddr_storage bind_addr{};
    socklen_t bind_len = 0;
    auto fill_bind = [&](std::uint16_t port) {
        if (ipv6)
        {
            auto* addr = reinterpret_cast<sockaddr_in6*>(&bind_addr);
            addr->sin6_family = AF_INET6;
            addr->sin6_addr = in6addr_any;
            addr->sin6_port = htons(port);
            bind_len = sizeof(*addr);
        }
        else
        {
            auto* addr = reinterpret_cast<sockaddr_in*>(&bind_addr);
            addr->sin_family = AF_INET;
            addr->sin_addr.s_addr = htonl(INADDR_ANY);
            addr->sin_port = htons(port);
            bind_len = sizeof(*addr);
        }
    };
    fill_bind(peer_port);
    if (peer_port != 0 && bind(sock, reinterpret_cast<sockaddr*>(&bind_addr), bind_len) == SOCKET_ERROR)
    {
        fill_bind(0); // peer_port held by the session: use ephemeral
        if (bind(sock, reinterpret_cast<sockaddr*>(&bind_addr), bind_len) == SOCKET_ERROR)
        {
            return false;
        }
    }

    for (char const* server : servers)
    {
        sockaddr_storage dest{};
        socklen_t dest_len = 0;
        if (ipv6)
        {
            auto* addr = reinterpret_cast<sockaddr_in6*>(&dest);
            addr->sin6_family = AF_INET6;
            addr->sin6_port = htons(53);
            if (inet_pton(AF_INET6, server, &addr->sin6_addr) != 1)
            {
                continue;
            }
            dest_len = sizeof(*addr);
        }
        else
        {
            auto* addr = reinterpret_cast<sockaddr_in*>(&dest);
            addr->sin_family = AF_INET;
            addr->sin_port = htons(53);
            if (inet_pton(AF_INET, server, &addr->sin_addr) != 1)
            {
                continue;
            }
            dest_len = sizeof(*addr);
        }
        if (connect(sock, reinterpret_cast<sockaddr*>(&dest), dest_len) != 0)
        {
            continue;
        }
        std::uint16_t const transaction_id = random_transaction_id();
        std::array<unsigned char, 30> const query = build_dns_a_query(transaction_id);
        if (send(sock, reinterpret_cast<char const*>(query.data()), static_cast<int>(query.size()), 0)
            != static_cast<int>(query.size()))
        {
            continue;
        }
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (std::chrono::steady_clock::now() < deadline)
        {
            timeval timeout = timeval_from_remaining(deadline - std::chrono::steady_clock::now());
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout),
                       sizeof(timeout));
            char buffer[512];
            int const received = recv(sock, buffer, sizeof(buffer), 0);
            if (received <= 0)
            {
                break; // timeout or error: try the next server
            }
            if (received >= 2
                && ((static_cast<std::uint16_t>(static_cast<unsigned char>(buffer[0])) << 8)
                        | static_cast<std::uint16_t>(static_cast<unsigned char>(buffer[1])))
                    == transaction_id)
            {
                return true;
            }
            // Stray / mismatched reply: keep waiting until the deadline.
        }
    }
    return false;
#else
    int sock = ::socket(ipv6 ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0)
    {
        return false;
    }
    struct SocketGuard
    {
        int sock;
        ~SocketGuard() { ::close(sock); }
    } socket_guard{sock};

    sockaddr_storage bind_addr{};
    socklen_t bind_len = 0;
    auto fill_bind = [&](std::uint16_t port) {
        if (ipv6)
        {
            auto* addr = reinterpret_cast<sockaddr_in6*>(&bind_addr);
            addr->sin6_family = AF_INET6;
            addr->sin6_addr = in6addr_any;
            addr->sin6_port = htons(port);
            bind_len = sizeof(*addr);
        }
        else
        {
            auto* addr = reinterpret_cast<sockaddr_in*>(&bind_addr);
            addr->sin_family = AF_INET;
            addr->sin_addr.s_addr = htonl(INADDR_ANY);
            addr->sin_port = htons(port);
            bind_len = sizeof(*addr);
        }
    };
    fill_bind(peer_port);
    if (peer_port != 0 && ::bind(sock, reinterpret_cast<sockaddr*>(&bind_addr), bind_len) < 0)
    {
        fill_bind(0); // peer_port held by the session: use ephemeral
        if (::bind(sock, reinterpret_cast<sockaddr*>(&bind_addr), bind_len) < 0)
        {
            return false;
        }
    }

    for (char const* server : servers)
    {
        sockaddr_storage dest{};
        socklen_t dest_len = 0;
        if (ipv6)
        {
            auto* addr = reinterpret_cast<sockaddr_in6*>(&dest);
            addr->sin6_family = AF_INET6;
            addr->sin6_port = htons(53);
            if (inet_pton(AF_INET6, server, &addr->sin6_addr) != 1)
            {
                continue;
            }
            dest_len = sizeof(*addr);
        }
        else
        {
            auto* addr = reinterpret_cast<sockaddr_in*>(&dest);
            addr->sin_family = AF_INET;
            addr->sin_port = htons(53);
            if (inet_pton(AF_INET, server, &addr->sin_addr) != 1)
            {
                continue;
            }
            dest_len = sizeof(*addr);
        }
        if (::connect(sock, reinterpret_cast<sockaddr*>(&dest), dest_len) != 0)
        {
            continue;
        }
        std::uint16_t const transaction_id = random_transaction_id();
        std::array<unsigned char, 30> const query = build_dns_a_query(transaction_id);
        if (::send(sock, query.data(), query.size(), 0) != static_cast<ssize_t>(query.size()))
        {
            continue;
        }
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (std::chrono::steady_clock::now() < deadline)
        {
            timeval timeout = timeval_from_remaining(deadline - std::chrono::steady_clock::now());
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            char buffer[512];
            int const received = ::recv(sock, buffer, sizeof(buffer), 0);
            if (received <= 0)
            {
                break; // timeout or error: try the next server
            }
            if (received >= 2
                && ((static_cast<std::uint16_t>(static_cast<unsigned char>(buffer[0])) << 8)
                        | static_cast<std::uint16_t>(static_cast<unsigned char>(buffer[1])))
                    == transaction_id)
            {
                return true;
            }
            // Stray / mismatched reply: keep waiting until the deadline.
        }
    }
    return false;
#endif
}

nlohmann::json empty_arguments()
{
    return nlohmann::json::object();
}

} // namespace

// --- RpcServer -----------------------------------------------------------------

RpcServer::RpcServer(Engine& engine, TorrentStore& store, Settings& settings,
                     std::filesystem::path config_dir)
    : engine_(engine)
    , store_(store)
    , settings_(settings)
    , config_dir_(std::move(config_dir))
{
    // 32 hex chars = 16 random bytes.
    static const char hex[] = "0123456789abcdef";
    std::random_device rd;
    session_id_.reserve(32);
    for (int i = 0; i < 16; ++i)
    {
        unsigned int const value = rd();
        session_id_.push_back(hex[(value >> 4) & 0xF]);
        session_id_.push_back(hex[value & 0xF]);
    }
}

RpcServer::~RpcServer()
{
    stop();
}

void RpcServer::start()
{
    if (running())
    {
        return;
    }
    start_server();
}

void RpcServer::start_server()
{
    // A rpc_bind_address starting with '/' (POSIX) binds an AF_UNIX
    // socket instead of TCP; rpc_socket_mode (already parsed from
    // the octal string in Settings) chmods that socket.
    server_ = std::make_unique<HttpServer>(
        settings_.rpc_port, settings_.rpc_bind_address,
        [this](HttpRequest const& req) { return handle(req); },
        settings_.rpc_socket_mode);
    server_->start();
}

void RpcServer::stop()
{
    if (server_)
    {
        server_->stop();
    }
}

bool RpcServer::running() const
{
    return server_ && server_->running();
}

HttpResponse RpcServer::handle(HttpRequest const& req)
{
    // Match the RPC path; strip any query string. Upstream stores
    // `rpc-url` as a prefix ("/transmission/") and serves
    // prefix + "rpc", while other clients store the full path
    // ("/transmission/rpc") -- accept both spellings.
    std::string const path = req.path.substr(0, req.path.find('?'));
    std::string base = settings_.rpc_url;
    while (!base.empty() && base.back() == '/')
    {
        base.pop_back();
    }
    if (path != base && path != base + "/rpc" && path != settings_.rpc_url)
    {
        HttpResponse response;
        response.status = 404;
        response.body = "";
        return response;
    }

    // Host whitelist: one entry per line (address, CIDR, or "*").
    // An empty whitelist disables the check; unknown peer addresses
    // (hand-built test requests) pass through.
    if (settings_.rpc_host_whitelist_enabled && !settings_.rpc_host_whitelist.empty()
        && !req.remote_address.empty()
        && !host_in_whitelist(req.remote_address, settings_.rpc_host_whitelist))
    {
        HttpResponse response;
        response.status = 403;
        response.body = "";
        return response;
    }

    // Legacy rpc-whitelist: comma-separated exact / CIDR entries
    // (default "127.0.0.1,::1"), checked independently of
    // rpc-host-whitelist. An empty list disables the check; unknown
    // peer addresses (hand-built test requests) pass through.
    if (settings_.rpc_whitelist_enabled && !settings_.rpc_whitelist.empty()
        && !req.remote_address.empty()
        && !ip_in_comma_list(req.remote_address, settings_.rpc_whitelist))
    {
        HttpResponse response;
        response.status = 403;
        response.body = "";
        return response;
    }

    // Session-id handshake: clients retry with the issued id.
    if (get_header(req, "x-transmission-session-id") != session_id_)
    {
        HttpResponse response;
        response.status = 409;
        response.headers["X-Transmission-Session-Id"] = session_id_;
        response.headers["X-Transmission-Rpc-Version"] = "6.1.0";
        response.body = "";
        return response;
    }

    // Optional HTTP Basic auth. Only when enabled and a username is
    // configured. Upstream stores `rpc-password` as a SHA1 hex digest
    // (40 chars); a shorter stored value is compared verbatim.
    if (settings_.rpc_authentication_required && !settings_.rpc_username.empty())
    {
        // Anti-brute-force: after `anti-brute-force-threshold`
        // consecutive failures the address pauses for 10 seconds.
        auto const now = std::chrono::steady_clock::now();
        if (settings_.anti_brute_force_enabled && settings_.anti_brute_force_threshold > 0)
        {
            std::lock_guard<std::mutex> lock(auth_mutex_);
            if (auto const it = auth_by_address_.find(req.remote_address);
                it != auth_by_address_.end() && it->second.paused_until > now)
            {
                HttpResponse response;
                response.status = 401;
                response.headers["WWW-Authenticate"] = "Basic realm=\"transmission\"";
                response.body = "";
                return response;
            }
        }
        bool ok = false;
        if (auto const auth = get_header(req, "authorization"); auth.has_value()
            && auth->size() > 6 && lowercased(auth->substr(0, 6)) == "basic ")
        {
            std::string const credentials = decode_base64_string(auth->substr(6));
            if (auto const colon = credentials.find(':'); colon != std::string::npos)
            {
                std::string const password = credentials.substr(colon + 1);
                bool password_ok = password == settings_.rpc_password;
                if (!password_ok && settings_.rpc_password.size() == 40
                    && std::all_of(settings_.rpc_password.begin(), settings_.rpc_password.end(),
                                   [](unsigned char c) { return std::isxdigit(c); }))
                {
                    libtorrent::sha1_hash const hashed(password);
                    static constexpr char digits[] = "0123456789abcdef";
                    std::string digest;
                    for (unsigned char byte : hashed.to_string())
                    {
                        digest.push_back(digits[byte >> 4]);
                        digest.push_back(digits[byte & 0x0f]);
                    }
                    password_ok = lowercased(digest) == lowercased(settings_.rpc_password);
                }
                ok = credentials.substr(0, colon) == settings_.rpc_username && password_ok;
            }
        }
        if (settings_.anti_brute_force_enabled && settings_.anti_brute_force_threshold > 0)
        {
            std::lock_guard<std::mutex> lock(auth_mutex_);
            AuthState& state = auth_by_address_[req.remote_address];
            if (ok)
            {
                state.failures = 0;
                state.paused_until = {};
            }
            else if (++state.failures >= static_cast<int>(settings_.anti_brute_force_threshold))
            {
                state.failures = 0;
                state.paused_until = now + std::chrono::seconds{10};
            }
        }
        if (!ok)
        {
            HttpResponse response;
            response.status = 401;
            response.headers["WWW-Authenticate"] = "Basic realm=\"transmission\"";
            response.body = "";
            return response;
        }
    }

    nlohmann::json doc;
    try
    {
        doc = req.body.empty() ? nlohmann::json::object() : nlohmann::json::parse(req.body);
    }
    catch (...)
    {
        return HttpResponse::json(
            nlohmann::json{{"result", "success"}, {"arguments", nlohmann::json::object()}}, 400);
    }

    if (doc.is_array())
    {
        // Batch: one response object per element (notifications in
        // the batch have no "id" and get no entry of their own).
        nlohmann::json responses = nlohmann::json::array();
        for (auto const& element : doc)
        {
            if (element.is_object())
            {
                auto const single = respond_to(element);
                if (single.status != 204)
                {
                    responses.push_back(nlohmann::json::parse(single.body));
                }
            }
        }
        return HttpResponse::json(responses, 200);
    }
    return respond_to(doc);
}

HttpResponse RpcServer::respond_to(nlohmann::json const& doc)
{
    std::string method;
    nlohmann::json arguments = nlohmann::json::object();
    if (doc.is_object())
    {
        if (auto it = doc.find("method"); it != doc.end() && it->is_string())
        {
            method = it->get<std::string>();
        }
        // Legacy dialect uses "arguments"; accept "params" as a
        // fallback for JSON-RPC-style clients.
        if (auto it = doc.find("arguments"); it != doc.end() && it->is_object())
        {
            arguments = *it;
        }
        else if (auto it = doc.find("params"); it != doc.end() && it->is_object())
        {
            arguments = *it;
        }
    }

    nlohmann::json args;
    try
    {
        args = call_method(method, arguments);
    }
    catch (...)
    {
        args = empty_arguments();
    }
    bool const jsonrpc = doc.is_object() && doc.contains("jsonrpc");
    if (jsonrpc)
    {
        // JSON-RPC 2.0: result is the arguments object itself;
        // no "id" means a notification -> HTTP 204, empty body.
        if (!doc.contains("id"))
        {
            return HttpResponse::json(nlohmann::json::object(), 204);
        }
        nlohmann::json response;
        response["jsonrpc"] = "2.0";
        response["result"] = args;
        response["error"] = nullptr;
        response["id"] = doc["id"];
        return HttpResponse::json(response, 200);
    }
    nlohmann::json response;
    response["result"] = "success";
    response["arguments"] = args;
    return HttpResponse::json(response, 200);
}

nlohmann::json RpcServer::call_method(std::string const& method, nlohmann::json const& arguments)
{
    // Accept both hyphenated (wire) and underscored method names.
    std::string normalized = method;
    std::replace(normalized.begin(), normalized.end(), '_', '-');

    if (normalized == "session-get")
    {
        std::vector<std::string> fields;
        if (auto it = arguments.find("fields"); it != arguments.end() && it->is_array())
        {
            for (auto const& field : *it)
            {
                if (field.is_string())
                {
                    fields.push_back(field.get<std::string>());
                }
            }
        }
        std::size_t active = 0;
        for (auto const& handle : store_.all_handles())
        {
            if (!handle.is_paused())
            {
                ++active;
            }
        }
        Settings effective = settings_;
        if (settings_.peer_port_random_on_start)
        {
            // Report the port the Engine actually picked, not the
            // configured base port.
            effective.peer_port = engine_.peer_port();
        }
        return session_get_json(effective, engine_.session().status(), fields, active,
                                store_.blocklist_size(), session_id_, config_dir_);
    }

    if (normalized == "session-set")
    {
        std::uint16_t const old_port = settings_.rpc_port;
        std::string const old_bind = settings_.rpc_bind_address;
        std::uint32_t const old_socket_mode = settings_.rpc_socket_mode;
        apply_session_set(settings_, arguments);
        store_.set_settings(settings_);
        // set_settings() may have discovered announce-ip (fetching
        // ip-endpoints-* when enabled and empty); pick it up so the
        // apply below and the save do not overwrite it with "".
        settings_ = store_.settings();
        engine_.apply_settings(settings_);
        // Recompute the effective alt state from the schedule and
        // re-assert it: apply_settings() rebuilds the pack, so
        // without this a session-set inside an alt window (or with a
        // changed alt limit) could leave the normal limits in place.
        store_.refresh_alt_speed();
        if (arguments.contains("blocklist-enabled") || arguments.contains("blocklist-url")
            || arguments.contains("blocklist_enabled") || arguments.contains("blocklist_url"))
        {
            store_.update_blocklist(settings_);
        }
        settings_.save_to_file(config_dir_);
        // The HTTP server was created from the old port/bind/mode;
        // restart it so a new one takes effect (a mode change only
        // re-chmods the unix socket, but that needs a fresh bind).
        if (running() && (old_port != settings_.rpc_port || old_bind != settings_.rpc_bind_address
                          || old_socket_mode != settings_.rpc_socket_mode))
        {
            server_->stop();
            start_server();
        }
        return empty_arguments();
    }

    if (normalized == "torrent-get")
    {
        std::vector<std::string> fields;
        if (auto it = arguments.find("fields"); it != arguments.end() && it->is_array())
        {
            for (auto const& field : *it)
            {
                if (field.is_string())
                {
                    fields.push_back(field.get<std::string>());
                }
            }
        }
        // Absent (or non-array) fields -> empty = all fields.
        std::vector<TorrentMeta> const metas = store_.metas();
        std::unordered_map<int, TorrentMeta const*> by_id;
        by_id.reserve(metas.size());
        for (auto const& meta : metas)
        {
            by_id[meta.id] = &meta;
        }
        nlohmann::json torrents = nlohmann::json::array();
        auto const tracker_times = store_.tracker_times();
        for (int const id : resolve_ids(arguments, metas))
        {
            auto const found = by_id.find(id);
            if (found == by_id.end())
            {
                continue;
            }
            auto const handle = store_.handle(found->second->id);
            if (!handle.has_value())
            {
                continue; // skip metas whose handle is invalid
            }
            std::time_t last_activity = 0;
            if (auto const idle = store_.idle_seconds_since_activity(id); idle.has_value())
            {
                last_activity = std::time(nullptr) - *idle;
            }
            torrents.push_back(torrent_get_json(*handle, *found->second, fields, &tracker_times,
                                                &settings_, last_activity));
        }
        // Only "recently-active" drains the removed list (and reports
        // it); "all" and explicit ids leave it for the next such call.
        bool const recently_active = [&] {
            auto const it = arguments.find("ids");
            return it != arguments.end() && it->is_string()
                && (it->get<std::string>() == "recently-active"
                    || it->get<std::string>() == "recently_active");
        }();
        std::vector<std::string> removed;
        if (recently_active)
        {
            removed = store_.take_removed();
        }
        if (auto it = arguments.find("format"); it != arguments.end() && it->is_string()
            && it->get<std::string>() == "table")
        {
            // Table format: first row is the requested field names
            // (only those present in the rendered objects), then one
            // array of values per torrent.
            std::vector<std::string> header;
            for (auto const& requested : fields)
            {
                if (torrents.empty() || torrents.front().contains(requested))
                {
                    header.push_back(requested);
                }
            }
            nlohmann::json table = nlohmann::json::array();
            table.push_back(nlohmann::json(header));
            for (auto const& torrent : torrents)
            {
                nlohmann::json row = nlohmann::json::array();
                for (auto const& field : header)
                {
                    auto const found = torrent.find(field);
                    row.push_back(found != torrent.end() ? *found : nlohmann::json(nullptr));
                }
                table.push_back(std::move(row));
            }
            if (recently_active)
            {
                return nlohmann::json{{"torrents", std::move(table)}, {"removed", removed}};
            }
            return nlohmann::json{{"torrents", std::move(table)}};
        }
        if (recently_active)
        {
            return nlohmann::json{{"torrents", torrents}, {"removed", removed}};
        }
        return nlohmann::json{{"torrents", torrents}};
    }

    if (normalized == "torrent-add")
    {
        std::vector<std::string> const labels = get_string_vector_arg(arguments, "labels");
        // Without an explicit `paused`, start-added-torrents decides.
        bool const paused = arg_find(arguments, "paused") != nullptr
            ? get_bool_arg(arguments, "paused", false)
            : !settings_.start_added_torrents;
        std::optional<std::filesystem::path> download_dir;
        if (auto const dir = get_string_arg(arguments, "download-dir"); dir.has_value())
        {
            download_dir = std::filesystem::path(*dir);
        }

        // Magnet wins if both metainfo and magnet-link are present.
        std::optional<AddOutcome> outcome;
        if (auto const magnet = get_string_arg(arguments, "magnet-link");
            magnet.has_value() && !magnet->empty())
        {
            outcome = store_.add_magnet(*magnet, paused, download_dir);
        }
        else if (auto const metainfo = get_string_arg(arguments, "metainfo");
                 metainfo.has_value())
        {
            std::vector<char> bytes = decode_base64(*metainfo);
            if (!bytes.empty())
            {
                outcome = store_.add_metainfo(bytes, paused, download_dir);
            }
        }
        else if (auto const filename = get_string_arg(arguments, "filename");
                 filename.has_value() && filename->starts_with("magnet:"))
        {
            outcome = store_.add_magnet(*filename, paused, download_dir);
        }
        else if (auto const filename = get_string_arg(arguments, "filename");
                 filename.has_value() && std::filesystem::is_regular_file(*filename))
        {
            outcome = store_.add_file(std::filesystem::path(*filename), paused, download_dir);
        }
        else if (auto const filename = get_string_arg(arguments, "filename");
                 filename.has_value()
                 && (filename->rfind("http://", 0) == 0 || filename->rfind("https://", 0) == 0))
        {
            // Fetch the .torrent over HTTP(S) first (fetch_url handles
            // TLS, SNI and peer verification), then add the bytes.
            if (auto const body = store_.fetch_url(*filename); body.has_value() && !body->empty())
            {
                outcome = store_.add_metainfo(
                    std::vector<char>(body->begin(), body->end()), paused, download_dir);
            }
        }
        else
        {
            return nlohmann::json{{"torrent-added", false}};
        }
        if (!outcome.has_value() || !outcome->id.has_value())
        {
            return nlohmann::json{{"torrent-added", false}};
        }
        if (!outcome->duplicate)
        {
            if (!labels.empty())
            {
                store_.set_labels(*outcome->id, labels);
            }
            // Per-torrent options that only make sense on a fresh add.
            if (auto const peer_limit = get_int_arg(arguments, "peer-limit"); peer_limit.has_value())
            {
                store_.set_peer_limit(*outcome->id, *peer_limit);
            }
            if (auto const priority = get_int_arg(arguments, "bandwidth-priority"); priority.has_value())
            {
                store_.set_bandwidth_priority(*outcome->id, *priority);
            }
            else if (auto const priority = get_int_arg(arguments, "bandwidth_priority"); priority.has_value())
            {
                store_.set_bandwidth_priority(*outcome->id, *priority);
            }
            else if (auto const priority = get_int_arg(arguments, "bandwidthPriority"); priority.has_value())
            {
                store_.set_bandwidth_priority(*outcome->id, *priority);
            }
            if (auto const seq = get_bool_arg_opt(arguments, "sequential-download"); seq.has_value())
            {
                store_.set_sequential_download(*outcome->id, *seq);
            }
            if (auto const from = get_int_arg(arguments, "sequential-download-from-piece"); from.has_value())
            {
                store_.set_sequential_download_from_piece(*outcome->id, *from);
            }
            for (auto const& index : get_int_vector_arg(arguments, "files-wanted"))
            {
                store_.set_files_wanted(*outcome->id, {index}, true);
            }
            for (auto const& index : get_int_vector_arg(arguments, "files-unwanted"))
            {
                store_.set_files_wanted(*outcome->id, {index}, false);
            }
            for (auto const& index : get_int_vector_arg(arguments, "priority-high"))
            {
                store_.set_file_priority(*outcome->id, {index}, 1);
            }
            for (auto const& index : get_int_vector_arg(arguments, "priority-low"))
            {
                store_.set_file_priority(*outcome->id, {index}, -1);
            }
            for (auto const& index : get_int_vector_arg(arguments, "priority-normal"))
            {
                store_.set_file_priority(*outcome->id, {index}, 0);
            }
        }
        // Upstream shape: {"torrent-added": {"hashString", "id",
        // "name"}} or {"torrent-duplicate": {...}} (not a bare bool).
        auto const meta = store_.meta(*outcome->id);
        nlohmann::json const entry = {
            {"hashString", meta.has_value() && meta->has_info_hash
                               ? hash_string_hex(meta->info_hash) : ""},
            {"id", *outcome->id},
            {"name", meta.has_value() ? meta->name : ""},
        };
        return nlohmann::json{{outcome->duplicate ? "torrent-duplicate" : "torrent-added",
                               entry}};
    }

    if (normalized == "torrent-start")
    {
        store_.start(resolve_ids(arguments, store_.metas()));
        return empty_arguments();
    }

    if (normalized == "torrent-start-now")
    {
        store_.start_now(resolve_ids(arguments, store_.metas()));
        return empty_arguments();
    }

    if (normalized == "torrent-stop" || normalized == "torrent-pause")
    {
        store_.pause(resolve_ids(arguments, store_.metas()));
        return empty_arguments();
    }

    if (normalized == "torrent-remove")
    {
        // delete-files is the legacy spelling; delete_local_data /
        // deleteLocalData name the same flag. First present spelling
        // wins.
        bool const delete_files = [&] {
            if (auto const value = get_bool_arg_opt(arguments, "delete-files");
                value.has_value())
            {
                return *value;
            }
            if (auto const value = get_bool_arg_opt(arguments, "delete-local-data");
                value.has_value())
            {
                return *value;
            }
            if (auto it = arguments.find("deleteLocalData");
                it != arguments.end() && it->is_boolean())
            {
                return it->get<bool>();
            }
            return false;
        }();
        store_.remove(resolve_ids(arguments, store_.metas()), delete_files);
        return empty_arguments();
    }

    if (normalized == "torrent-verify")
    {
        store_.verify(resolve_ids(arguments, store_.metas()));
        return empty_arguments();
    }

    if (normalized == "torrent-set")
    {
        // Pre-parse the keys that apply to every id, once.
        std::optional<std::string> const location = get_string_arg(arguments, "location");
        std::optional<int> const peer_limit = get_int_arg(arguments, "peer-limit");
        std::optional<int> const upload_slots = get_int_arg(arguments, "upload-slots");
        std::optional<int> const bandwidth_priority = get_int_arg(arguments, "bandwidth_priority");
        std::optional<int> const bandwidth_priority_hyphen = get_int_arg(arguments, "bandwidth-priority");
        std::optional<int> const bandwidth_priority_camel = get_int_arg(arguments, "bandwidthPriority");
        std::optional<bool> const paused_arg = [&]() -> std::optional<bool> {
            if (auto const* value = arg_find(arguments, "paused");
                value != nullptr && value->is_boolean())
            {
                return value->get<bool>();
            }
            return std::optional<bool>{};
        }();
        // Rate limits, per direction: an enabled flag without a
        // limit only toggles the flag, keeping the stored limit. A
        // limit without an enabled flag keeps the stored enabled
        // flag (resolved per id below), rather than forcing it on.
        auto const download_limit = get_int_arg(arguments, "download-limit");
        auto const upload_limit = get_int_arg(arguments, "upload-limit");
        bool const download_limit_present = arg_find(arguments, "download-limit") != nullptr;
        bool const upload_limit_present = arg_find(arguments, "upload-limit") != nullptr;
        bool const download_enabled_present = arg_find(arguments, "download-limited") != nullptr
            || arg_find(arguments, "download-limit-enabled") != nullptr;
        bool const upload_enabled_present = arg_find(arguments, "upload-limited") != nullptr
            || arg_find(arguments, "upload-limit-enabled") != nullptr;
        bool const download_enabled = get_bool_arg(arguments, "download-limited",
                                                   get_bool_arg(arguments, "download-limit-enabled",
                                                                false));
        bool const upload_enabled = get_bool_arg(arguments, "upload-limited",
                                                  get_bool_arg(arguments, "upload-limit-enabled",
                                                               false));
        std::optional<std::string> const group = get_string_arg(arguments, "group");
        std::optional<std::string> const tracker_list = get_string_arg(arguments, "tracker-list");
        // tracker_add: array of URLs upstream, single string also
        // accepted. tracker_remove: array of tracker ids upstream,
        // single string / array of URL strings also accepted.
        // tracker_replace: flat [id, url, id, url, ...] upstream,
        // [old-url, new-url] string pairs also accepted.
        std::vector<std::string> const tracker_add_urls =
            string_or_string_vector_arg(arguments, "tracker-add");
        std::vector<int> tracker_remove_ids;
        std::vector<std::string> tracker_remove_urls;
        if (auto const* value = arg_find(arguments, "tracker-remove"); value != nullptr)
        {
            if (value->is_string())
            {
                tracker_remove_urls.push_back(value->get<std::string>());
            }
            else if (value->is_number_integer() || value->is_number_unsigned())
            {
                tracker_remove_ids.push_back(static_cast<int>(value->get<std::int64_t>()));
            }
            else if (value->is_array())
            {
                for (auto const& element : *value)
                {
                    if (element.is_number_integer() || element.is_number_unsigned())
                    {
                        tracker_remove_ids.push_back(static_cast<int>(element.get<std::int64_t>()));
                    }
                    else if (element.is_string())
                    {
                        std::string const text = element.get<std::string>();
                        // A bare integer names a tracker id; anything
                        // else (a URL) names a tracker directly.
                        try
                        {
                            std::size_t consumed = 0;
                            long const parsed = std::stol(text, &consumed);
                            if (consumed == text.size())
                            {
                                tracker_remove_ids.push_back(static_cast<int>(parsed));
                            }
                            else
                            {
                                tracker_remove_urls.push_back(text);
                            }
                        }
                        catch (...)
                        {
                            tracker_remove_urls.push_back(text);
                        }
                    }
                }
            }
        }
        std::vector<std::pair<int, std::string>> tracker_replace_by_id;
        std::vector<std::pair<std::string, std::string>> tracker_replace_by_url;
        if (auto const* value = arg_find(arguments, "tracker-replace"); value != nullptr)
        {
            if (value->is_string())
            {
                if (auto const replacement = get_string_arg(arguments, "tracker-replace-new");
                    replacement.has_value())
                {
                    tracker_replace_by_url.emplace_back(value->get<std::string>(), *replacement);
                }
            }
            else if (value->is_array())
            {
                for (std::size_t i = 0; i + 1 < value->size(); i += 2)
                {
                    auto const& first = (*value)[i];
                    auto const& second = (*value)[i + 1];
                    if ((first.is_number_integer() || first.is_number_unsigned())
                        && second.is_string())
                    {
                        tracker_replace_by_id.emplace_back(
                            static_cast<int>(first.get<std::int64_t>()), second.get<std::string>());
                    }
                    else if (first.is_string() && second.is_string())
                    {
                        tracker_replace_by_url.emplace_back(
                            first.get<std::string>(), second.get<std::string>());
                    }
                }
            }
        }
        std::optional<bool> const sequential = [&]() -> std::optional<bool> {
            if (auto const* value = arg_find(arguments, "sequential-download");
                value != nullptr && value->is_boolean())
            {
                return value->get<bool>();
            }
            return std::optional<bool>{};
        }();
        auto const files_wanted = get_int_vector_arg(arguments, "files-wanted");
        auto const files_unwanted = get_int_vector_arg(arguments, "files-unwanted");
        auto const priority_high = get_int_vector_arg(arguments, "priority-high");
        auto const priority_low = get_int_vector_arg(arguments, "priority-low");
        auto const priority_normal = get_int_vector_arg(arguments, "priority-normal");
        auto const priority_map = get_index_map_arg(arguments, "priority");
        auto const wanted_map = get_index_map_arg(arguments, "wanted");
        bool const has_files_wanted = arg_find(arguments, "files-wanted") != nullptr;
        bool const has_files_unwanted = arg_find(arguments, "files-unwanted") != nullptr;
        bool const has_priority_high = arg_find(arguments, "priority-high") != nullptr;
        bool const has_priority_low = arg_find(arguments, "priority-low") != nullptr;
        bool const has_priority_normal = arg_find(arguments, "priority-normal") != nullptr;

        for (int const id : resolve_ids(arguments, store_.metas()))
        {
            // Snapshot before any setter for this id runs: a
            // limit-only update preserves the stored enabled flag /
            // mode from here, instead of defaulting them.
            auto const prior_meta = store_.meta(id);
            if (location.has_value())
            {
                store_.set_download_dir(id, std::filesystem::path(*location));
            }
            if (paused_arg.has_value())
            {
                store_.set_paused(id, *paused_arg);
            }
            if (peer_limit.has_value())
            {
                store_.set_peer_limit(id, *peer_limit);
            }
            if (upload_slots.has_value())
            {
                store_.set_upload_slots(id, *upload_slots);
            }
            if (bandwidth_priority.has_value())
            {
                store_.set_bandwidth_priority(id, *bandwidth_priority);
            }
            else if (bandwidth_priority_hyphen.has_value())
            {
                store_.set_bandwidth_priority(id, *bandwidth_priority_hyphen);
            }
            else if (bandwidth_priority_camel.has_value())
            {
                store_.set_bandwidth_priority(id, *bandwidth_priority_camel);
            }
            if (arg_find(arguments, "honors-session-limits") != nullptr)
            {
                store_.set_honors_session_limits(id,
                    get_bool_arg(arguments, "honors-session-limits", true));
            }
            // Upstream modes 0 global / 1 single / 2 unlimited map to
            // internal 0 session / 2 per-torrent / 3 unlimited.
            auto const to_internal_mode = [](int upstream) -> int {
                return upstream == 1 ? 2 : (upstream == 2 ? 3 : 0);
            };
            if (auto const* value = arg_find(arguments, "seed-ratio-limit"); value != nullptr && value->is_number())
            {
                auto const mode_arg = get_int_arg(arguments, "seed-ratio-mode");
                int const mode = mode_arg.has_value() ? to_internal_mode(*mode_arg)
                                                      : (prior_meta ? prior_meta->seed_ratio_mode : 0);
                store_.set_seed_ratio(id, value->get<double>(), mode);
            }
            else if (auto const mode = get_int_arg(arguments, "seed-ratio-mode"); mode.has_value())
            {
                store_.set_seed_ratio(id, prior_meta ? prior_meta->seed_ratio_limit : -1.0,
                                      to_internal_mode(*mode));
            }
            if (auto const limit = get_int_arg(arguments, "seed-idle-limit"); limit.has_value())
            {
                auto const mode_arg = get_int_arg(arguments, "seed-idle-mode");
                int const mode = mode_arg.has_value() ? to_internal_mode(*mode_arg)
                                                      : (prior_meta ? prior_meta->seed_idle_mode : 0);
                store_.set_seed_idle(id, *limit, mode);
            }
            else if (auto const mode = get_int_arg(arguments, "seed-idle-mode"); mode.has_value())
            {
                store_.set_seed_idle(id, prior_meta ? prior_meta->seed_idle_limit : -1,
                                      to_internal_mode(*mode));
            }
            if (group.has_value())
            {
                store_.set_group(id, *group);
            }
            if (download_limit_present && download_limit.has_value())
            {
                bool const enabled = download_enabled_present
                    ? download_enabled
                    : (prior_meta ? prior_meta->download_limited : false);
                store_.set_download_limit(id, *download_limit, enabled);
            }
            else if (download_enabled_present)
            {
                store_.set_download_limited(id, download_enabled);
            }
            if (upload_limit_present && upload_limit.has_value())
            {
                bool const enabled = upload_enabled_present
                    ? upload_enabled
                    : (prior_meta ? prior_meta->upload_limited : false);
                store_.set_upload_limit(id, *upload_limit, enabled);
            }
            else if (upload_enabled_present)
            {
                store_.set_upload_limited(id, upload_enabled);
            }
            if (sequential.has_value())
            {
                store_.set_sequential_download(id, *sequential);
            }
            if (auto const from = get_int_arg(arguments, "sequential-download-from-piece"); from.has_value())
            {
                store_.set_sequential_download_from_piece(id, *from);
            }
            if (auto const position = get_int_arg(arguments, "queue-position"); position.has_value())
            {
                store_.queue_move_to(id, *position);
            }
            if (auto const* value = arg_find(arguments, "labels");
                value != nullptr && value->is_array())
            {
                store_.set_labels(id, get_string_vector_arg(arguments, "labels"));
            }
            // File priorities / wanted. Empty index arrays = all files
            // (the store treats an empty vector that way).
            if (has_files_wanted)
            {
                store_.set_files_wanted(id, files_wanted, true);
            }
            if (has_files_unwanted)
            {
                store_.set_files_wanted(id, files_unwanted, false);
            }
            if (has_priority_high)
            {
                store_.set_file_priority(id, priority_high, 1);
            }
            if (has_priority_low)
            {
                store_.set_file_priority(id, priority_low, -1);
            }
            if (has_priority_normal)
            {
                store_.set_file_priority(id, priority_normal, 0);
            }
            // Wanted first, then priority: in libtorrent both live in
            // one value, so applying priority last keeps it when both
            // maps name the same index (as upstream does).
            for (auto const& [index, value] : wanted_map)
            {
                if (value.is_boolean())
                {
                    store_.set_files_wanted(id, {index}, value.get<bool>());
                }
            }
            for (auto const& [index, value] : priority_map)
            {
                if (value.is_number())
                {
                    store_.set_file_priority(id, {index}, static_cast<int>(value.get<std::int64_t>()));
                }
            }
            if (tracker_list.has_value())
            {
                store_.set_tracker_list(id, *tracker_list);
            }
            else
            {
                for (std::string const& url : tracker_add_urls)
                {
                    store_.tracker_add(id, url);
                }
                if (!tracker_remove_ids.empty() || !tracker_remove_urls.empty())
                {
                    // Resolve ids against the current tracker list
                    // first, so several removals do not shift each
                    // other's index.
                    std::vector<std::string> remove_urls = tracker_remove_urls;
                    std::vector<std::string> const current = tracker_urls_for_id(store_, id);
                    for (int const tracker_id : tracker_remove_ids)
                    {
                        if (tracker_id >= 0
                            && static_cast<std::size_t>(tracker_id) < current.size())
                        {
                            remove_urls.push_back(current[static_cast<std::size_t>(tracker_id)]);
                        }
                    }
                    for (std::string const& url : remove_urls)
                    {
                        store_.tracker_remove(id, url);
                    }
                }
                if (!tracker_replace_by_id.empty() || !tracker_replace_by_url.empty())
                {
                    // Same snapshot idea for id -> url resolution.
                    std::vector<std::pair<std::string, std::string>> replacements =
                        tracker_replace_by_url;
                    std::vector<std::string> const current = tracker_urls_for_id(store_, id);
                    for (auto const& [tracker_id, new_url] : tracker_replace_by_id)
                    {
                        if (tracker_id >= 0
                            && static_cast<std::size_t>(tracker_id) < current.size())
                        {
                            replacements.emplace_back(
                                current[static_cast<std::size_t>(tracker_id)], new_url);
                        }
                    }
                    for (auto const& [old_url, new_url] : replacements)
                    {
                        store_.tracker_replace(id, old_url, new_url);
                    }
                }
            }
        }
        return empty_arguments();
    }

    if (normalized == "torrent-set-location")
    {
        if (auto const location = get_string_arg(arguments, "location"); location.has_value())
        {
            for (int const id : resolve_ids(arguments, store_.metas()))
            {
                store_.set_download_dir(id, std::filesystem::path(*location));
            }
        }
        return empty_arguments();
    }

    if (normalized == "free-space")
    {
        std::filesystem::path path = settings_.download_dir;
        if (auto const requested = get_string_arg(arguments, "path"); requested.has_value())
        {
            path = std::filesystem::path(*requested);
        }
        // -1/-1 on error (e.g. a path that does not exist), not 0/0.
        std::int64_t available = -1;
        std::int64_t total = -1;
        std::error_code ec;
        auto const info = std::filesystem::space(path, ec);
        if (!ec)
        {
            available = static_cast<std::int64_t>(info.available);
            total = static_cast<std::int64_t>(info.capacity);
        }
        nlohmann::json result = nlohmann::json::object();
        result["path"] = path.string();
        put_aliases(result, "size_bytes", available);
        put_aliases(result, "total_size", total);
        return result;
    }

    if (normalized == "port-test")
    {
        // "ip-protocol" (or "ip_protocol"): "ipv6" probes the IPv6
        // resolver; "ipv4" or absent probes IPv4. Echo the family
        // actually used when a valid one was requested.
        std::optional<std::string> const protocol = get_string_arg(arguments, "ip-protocol");
        std::string const normalized_protocol = protocol.has_value() ? lowercased(*protocol) : "";
        bool const ipv6 = normalized_protocol == "ipv6";
        // engine_.peer_port() is the port actually picked when
        // peer-port-random-on-start is on; settings_ may still hold
        // the pre-pick value.
        nlohmann::json result = nlohmann::json::object();
        put_aliases(result, "port_is_open", test_port(engine_.peer_port(), ipv6));
        if (normalized_protocol == "ipv4" || normalized_protocol == "ipv6")
        {
            result["ip-protocol"] = normalized_protocol;
            result["ip_protocol"] = normalized_protocol;
        }
        return result;
    }

    if (normalized == "blocklist-size")
    {
        nlohmann::json result = nlohmann::json::object();
        put_aliases(result, "total_size", static_cast<std::int64_t>(store_.blocklist_size()));
        put_aliases(result, "last_updated_time", store_.blocklist_updated());
        return result;
    }
    if (normalized == "blocklist-update")
    {
        store_.update_blocklist(settings_);
        auto const size = static_cast<std::int64_t>(store_.blocklist_size());
        // Only the blocklist size: underscore spelling upstream,
        // hyphenated legacy spelling alongside it.
        return nlohmann::json{
            {"blocklist_size", size},
            {"blocklist-size", size},
        };
    }

    if (normalized == "session-stats")
    {
        auto const status = engine_.session().status();
        int active = 0;
        int paused_count = 0;
        for (auto const& handle : store_.all_handles())
        {
            if (handle.is_paused())
            {
                ++paused_count;
            }
            else
            {
                ++active;
            }
        }
        // session_status::total_download / total_upload accumulate
        // since session start, so they serve as current_stats.
        // cumulative_stats adds the persisted base folded in at the
        // previous save_stats() (stats.json in the resume dir).
        auto const make_stats = [&](std::int64_t uploaded, std::int64_t downloaded,
                                    std::int64_t files_added, std::int64_t seconds_active,
                                    std::int64_t session_count)
        {
            nlohmann::json stats = nlohmann::json::object();
            put_aliases(stats, "uploaded_bytes", uploaded);
            put_aliases(stats, "downloaded_bytes", downloaded);
            put_aliases(stats, "files_added", files_added);
            put_aliases(stats, "seconds_active", seconds_active);
            put_aliases(stats, "session_count", session_count);
            return stats;
        };
        nlohmann::json const current_stats = make_stats(
            status.total_upload, status.total_download, store_.files_added(),
            store_.seconds_active(), 1);
        auto const base = store_.stats_base();
        nlohmann::json const cumulative_stats = make_stats(
            base.uploaded_bytes + static_cast<std::int64_t>(status.total_upload),
            base.downloaded_bytes + static_cast<std::int64_t>(status.total_download),
            base.files_added + store_.files_added(),
            base.seconds_active + store_.seconds_active(),
            base.session_count + 1);
        nlohmann::json result = nlohmann::json::object();
        put_aliases(result, "active_torrent_count", active);
        put_aliases(result, "paused_torrent_count", paused_count);
        put_aliases(result, "torrent_count", static_cast<std::int64_t>(store_.metas().size()));
        put_aliases(result, "download_speed", status.download_rate);
        put_aliases(result, "upload_speed", status.upload_rate);
        put_aliases(result, "current_stats", current_stats);
        put_aliases(result, "cumulative_stats", cumulative_stats);
        return result;
    }

    if (normalized == "group-get")
    {
        std::vector<std::string> names;
        if (auto it = arguments.find("name"); it != arguments.end())
        {
            if (it->is_string())
            {
                names.push_back(it->get<std::string>());
            }
            else if (it->is_array())
            {
                for (auto const& element : *it)
                {
                    if (element.is_string())
                    {
                        names.push_back(element.get<std::string>());
                    }
                }
            }
        }
        nlohmann::json out = nlohmann::json::array();
        for (auto const& group : store_.groups(names))
        {
            // Both spellings, as elsewhere: hyphenated is the wire
            // form clients send back to group-set.
            out.push_back({
                {"name", group.name},
                {"speed-limit-down", group.speed_limit_down},
                {"speed_limit_down", group.speed_limit_down},
                {"speed-limit-down-enabled", group.speed_limit_down_enabled},
                {"speed_limit_down_enabled", group.speed_limit_down_enabled},
                {"speed-limit-up", group.speed_limit_up},
                {"speed_limit_up", group.speed_limit_up},
                {"speed-limit-up-enabled", group.speed_limit_up_enabled},
                {"speed_limit_up_enabled", group.speed_limit_up_enabled},
                {"honors-session-limits", group.honors_session_limits},
                {"honors_session_limits", group.honors_session_limits},
            });
        }
        return nlohmann::json{{"group", std::move(out)}};
    }

    if (normalized == "torrent-reannounce")
    {
        store_.reannounce(resolve_ids(arguments, store_.metas()));
        return empty_arguments();
    }

    if (normalized == "torrent-rename-path")
    {
        auto const ids = resolve_ids(arguments, store_.metas());
        auto const path = get_string_arg(arguments, "path");
        auto const name = get_string_arg(arguments, "name");
        if (ids.size() == 1 && path.has_value() && name.has_value()
            && store_.rename_path(ids[0], *path, *name))
        {
            return nlohmann::json{
                {"id", ids[0]},
                {"path", *path},
                {"name", *name},
            };
        }
        // Fire-and-forget failure: no metadata yet, unknown path, or
        // not exactly one id.
        return nlohmann::json{{"error", std::string{"no such file"}}};
    }

    if (normalized == "queue-move-top")
    {
        store_.queue_move_top(resolve_ids(arguments, store_.metas()));
        return empty_arguments();
    }
    if (normalized == "queue-move-up")
    {
        store_.queue_move_up(resolve_ids(arguments, store_.metas()));
        return empty_arguments();
    }
    if (normalized == "queue-move-down")
    {
        store_.queue_move_down(resolve_ids(arguments, store_.metas()));
        return empty_arguments();
    }
    if (normalized == "queue-move-bottom")
    {
        store_.queue_move_bottom(resolve_ids(arguments, store_.metas()));
        return empty_arguments();
    }

    if (normalized == "group-set")
    {
        if (auto const name = get_string_arg(arguments, "name"); name.has_value())
        {
            // Partial updates: start from the existing group so keys
            // absent from this call keep their previous values.
            BandwidthGroup group;
            group.name = *name;
            for (auto const& existing : store_.groups({*name}))
            {
                group = existing;
            }
            if (auto const value = get_int_arg(arguments, "speed-limit-down"); value.has_value())
            {
                group.speed_limit_down = *value;
            }
            if (auto const value = get_bool_arg_opt(arguments, "speed-limit-down-enabled"); value.has_value())
            {
                group.speed_limit_down_enabled = *value;
            }
            if (auto const value = get_int_arg(arguments, "speed-limit-up"); value.has_value())
            {
                group.speed_limit_up = *value;
            }
            if (auto const value = get_bool_arg_opt(arguments, "speed-limit-up-enabled"); value.has_value())
            {
                group.speed_limit_up_enabled = *value;
            }
            if (auto const value = get_bool_arg_opt(arguments, "honors-session-limits"); value.has_value())
            {
                group.honors_session_limits = *value;
            }
            store_.group_set(group);
        }
        return empty_arguments();
    }

    if (normalized == "session-close")
    {
        if (on_close_)
        {
            on_close_();
        }
        return empty_arguments();
    }

    // Unknown method: success with empty arguments, as upstream.
    return empty_arguments();
}
