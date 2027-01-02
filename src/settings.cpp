#include "settings.hpp"

#include <cctype>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

namespace
{

// Typed accessors: only overwrite when the key is present and of the
// expected JSON type; otherwise keep the current (default) value.
void take_bool(nlohmann::json const& doc, char const* key, bool& dst)
{
    if (auto it = doc.find(key); it != doc.end() && it->is_boolean())
    {
        dst = it->get<bool>();
    }
}

template<typename Int>
void take_uint(nlohmann::json const& doc, char const* key, Int& dst)
{
    // Accept both signed and unsigned JSON integers.
    if (auto it = doc.find(key); it != doc.end() && (it->is_number_integer() || it->is_number_unsigned()))
    {
        auto const value = it->get<std::int64_t>();
        // Bound by the destination type: an unbounded cast would wrap
        // e.g. a peer-port of 70000 down to 4464.
        if (value >= 0 && value <= static_cast<std::int64_t>(std::numeric_limits<Int>::max()))
        {
            dst = static_cast<Int>(value);
        }
    }
}

// Mode settings (umask, rpc-socket-mode): a JSON number is the value
// verbatim, but settings.json also spells them as octal strings
// (upstream writes "022"), so accept a string of octal digits only --
// "022" -> 18. Anything else keeps the current (default) value.
void take_octal_mode(nlohmann::json const& doc, char const* key, std::uint32_t& dst)
{
    take_uint(doc, key, dst);
    if (auto it = doc.find(key); it != doc.end() && it->is_string())
    {
        auto const text = it->get<std::string>();
        bool octal = !text.empty();
        for (auto const ch : text)
        {
            octal = octal && ch >= '0' && ch <= '7';
        }
        if (octal)
        {
            std::uint64_t value = 0;
            auto const result = std::from_chars(text.data(), text.data() + text.size(), value, 8);
            if (result.ec == std::errc() && result.ptr == text.data() + text.size()
                && value <= std::numeric_limits<std::uint32_t>::max())
            {
                dst = static_cast<std::uint32_t>(value);
            }
        }
    }
}

void take_umask(nlohmann::json const& doc, std::uint32_t& dst)
{
    take_octal_mode(doc, "umask", dst);
}

void take_double(nlohmann::json const& doc, char const* key, double& dst)
{
    if (auto it = doc.find(key); it != doc.end() && it->is_number())
    {
        dst = it->get<double>();
    }
}

void take_string(nlohmann::json const& doc, char const* key, std::string& dst)
{
    if (auto it = doc.find(key); it != doc.end() && it->is_string())
    {
        dst = it->get<std::string>();
    }
}

void take_path(nlohmann::json const& doc, char const* key, std::filesystem::path& dst)
{
    if (auto it = doc.find(key); it != doc.end() && it->is_string())
    {
        dst = it->get<std::string>();
    }
}

void take_string_vector(nlohmann::json const& doc, char const* key, std::vector<std::string>& dst)
{
    if (auto it = doc.find(key); it != doc.end() && it->is_array())
    {
        std::vector<std::string> parsed;
        for (auto const& el : *it)
        {
            if (!el.is_string())
            {
                return; // keep default on a malformed array
            }
            parsed.push_back(el.get<std::string>());
        }
        dst = std::move(parsed);
    }
}

std::filesystem::path home_dir()
{
    if (auto const* home = std::getenv("HOME"); home != nullptr && *home != '\0')
    {
        return home;
    }
    if (auto const* home = std::getenv("USERPROFILE"); home != nullptr && *home != '\0')
    {
        return home;
    }
    return {};
}

const std::set<std::string>& known_keys()
{
    static const std::set<std::string> keys = {
        // session
        "announce-ip", "announce-ip-enabled", "bind-address-ipv4", "bind-address-ipv6",
        "blocklist-enabled", "blocklist-url", "cache-size-mb", "cache-size-mib", "default-trackers",
        "dht-enabled", "download-dir", "download-queue-enabled", "download-queue-size",
        "encryption", "idle-seeding-limit", "idle-seeding-limit-enabled",
        "incomplete-dir", "incomplete-dir-enabled", "ip-endpoints-ipv4", "ip-endpoints-ipv6",
        "lpd-enabled", "message-level", "peer-congestion-algorithm", "peer-limit-global",
        "peer-limit-per-torrent", "peer-port", "peer-port-random-high",
        "peer-port-random-low", "peer-port-random-on-start", "peer-socket-diffserv",
        "pex-enabled", "port-forwarding-enabled", "preallocation", "preferred-transports",
        "proxy-url", "queue-stalled-enabled", "queue-stalled-minutes", "seed-ratio-limit",
        "seed-ratio-limited", "rename-partial-files", "reqq", "scrape-paused-torrents-enabled",
        "script-torrent-added-enabled", "script-torrent-added-filename",
        "script-torrent-done-enabled", "script-torrent-done-filename",
        "script-torrent-done-seeding-enabled", "script-torrent-done-seeding-filename",
        "seed-queue-enabled", "seed-queue-size", "sequential-download",
        "sleep-per-seconds-during-verify", "speed-limit-down", "speed-limit-down-enabled",
        "speed-limit-up", "speed-limit-up-enabled", "start-added-torrents", "tcp-enabled",
        "torrent-added-verify-mode", "torrent-complete-verify-enabled",
        "trash-original-torrent-files", "umask", "upload-slots-per-torrent", "utp-enabled",
        // alt speeds
        "alt-speed-down", "alt-speed-enabled", "alt-speed-time-begin", "alt-speed-time-day",
        "alt-speed-time-enabled", "alt-speed-time-end", "alt-speed-up",
        // rpc server
        "anti-brute-force-enabled", "anti-brute-force-threshold", "rpc-authentication-required",
        "rpc-bind-address", "rpc-enabled", "rpc-host-whitelist", "rpc-host-whitelist-enabled",
        "rpc-port", "rpc-password", "rpc-socket-mode", "rpc-url", "rpc-username",
        "rpc-whitelist", "rpc-whitelist-enabled",
    };
    return keys;
}

// --- Upstream spellings ----------------------------------------------------
// Upstream writes settings.json in two styles: Tr4 (hyphenated keys,
// some values as ints) and Tr5 (snake_case keys). Internal Settings
// use hyphenated keys and string enum forms, so load_from_json()
// normalizes a copy of the document first: snake_case keys become
// hyphenated, legacy Tr4 names are folded in, and int enum forms
// become strings. to_json() writes the upstream-canonical forms
// back (int enums, plus both key spellings where upstream accepts
// either), so files written here round-trip through upstream.

void normalize_upstream_forms(nlohmann::json& doc)
{
    // snake_case -> hyphenated for every known key.
    for (auto const& kebab : known_keys())
    {
        std::string snake = kebab;
        for (auto& ch : snake)
        {
            if (ch == '-')
            {
                ch = '_';
            }
        }
        if (snake != kebab)
        {
            if (auto it = doc.find(snake); it != doc.end())
            {
                if (doc.find(kebab) == doc.end())
                {
                    doc[kebab] = *it;
                }
                doc.erase(it);
            }
        }
    }
    // Legacy Tr4 names.
    if (auto it = doc.find("ratio-limit"); it != doc.end())
    {
        if (doc.find("seed-ratio-limit") == doc.end())
        {
            doc["seed-ratio-limit"] = *it;
        }
        doc.erase(it);
    }
    if (auto it = doc.find("ratio-limit-enabled"); it != doc.end())
    {
        if (doc.find("seed-ratio-limited") == doc.end())
        {
            doc["seed-ratio-limited"] = *it;
        }
        doc.erase(it);
    }
    if (auto it = doc.find("peer-socket-tos"); it != doc.end())
    {
        if (doc.find("peer-socket-diffserv") == doc.end())
        {
            doc["peer-socket-diffserv"] = *it;
        }
        doc.erase(it);
    }
    // int enum forms -> string forms.
    auto int_to_name = [&doc](char const* key, std::vector<char const*> names)
    {
        if (auto it = doc.find(key); it != doc.end()
            && (it->is_number_integer() || it->is_number_unsigned()))
        {
            auto const value = it->get<std::int64_t>();
            if (value >= 0 && static_cast<std::size_t>(value) < names.size())
            {
                *it = names[static_cast<std::size_t>(value)];
            }
        }
    };
    int_to_name("message-level", { "off", "critical", "error", "warn", "info", "debug", "trace" });
    int_to_name("preallocation", { "none", "sparse", "full" });
    int_to_name("encryption", { "allowed", "preferred", "required" });
    if (auto it = doc.find("alt-speed-time-day"); it != doc.end()
        && (it->is_number_integer() || it->is_number_unsigned()))
    {
        *it = sched_day_name(static_cast<int>(it->get<std::int64_t>()));
    }
    if (auto it = doc.find("preferred-transports"); it != doc.end() && it->is_array())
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
    // peer-socket-diffserv: upstream writes a name ("le", "ef", ...).
    if (auto it = doc.find("peer-socket-diffserv"); it != doc.end() && it->is_string())
    {
        static const std::pair<char const*, int> kDiffServ[] = {
            { "cs0", 0x00 }, { "le", 0x04 }, { "cs1", 0x20 }, { "af11", 0x28 },
            { "af12", 0x30 }, { "af13", 0x38 }, { "cs2", 0x40 }, { "af21", 0x48 },
            { "af22", 0x50 }, { "af23", 0x58 }, { "cs3", 0x60 }, { "af31", 0x68 },
            { "af32", 0x70 }, { "af33", 0x78 }, { "cs4", 0x80 }, { "af41", 0x88 },
            { "af42", 0x90 }, { "af43", 0x98 }, { "cs5", 0xa0 }, { "ef", 0xb8 },
            { "cs6", 0xc0 }, { "cs7", 0xe0 }, { "routine", 0x00 }, { "lowcost", 0x02 },
            { "mincost", 0x02 }, { "reliable", 0x04 }, { "throughput", 0x08 },
            { "lowdelay", 0x10 },
        };
        auto const name = it->get<std::string>();
        for (auto const& [key, value] : kDiffServ)
        {
            if (name == key)
            {
                *it = value;
                break;
            }
        }
    }
    // rpc-socket-mode as an octal string ("0750") -> int, so the
    // plain take_uint below picks it up.
    if (auto it = doc.find("rpc-socket-mode"); it != doc.end() && it->is_string())
    {
        auto const text = it->get<std::string>();
        bool octal = !text.empty();
        for (auto const ch : text)
        {
            octal = octal && ch >= '0' && ch <= '7';
        }
        if (octal)
        {
            std::uint64_t value = 0;
            auto const result = std::from_chars(text.data(), text.data() + text.size(), value, 8);
            if (result.ec == std::errc() && result.ptr == text.data() + text.size())
            {
                *it = value;
            }
        }
    }
}

// String enum forms -> upstream int forms, for to_json().
int preallocation_code(std::string const& value)
{
    if (value == "full")
    {
        return 2;
    }
    if (value == "sparse")
    {
        return 1;
    }
    return 0; // "none" / "off" / anything else
}

int message_level_code(std::string const& value)
{
    static const std::pair<char const*, int> kLevels[] = {
        { "off", 0 }, { "critical", 1 }, { "error", 2 }, { "warn", 3 },
        { "info", 4 }, { "debug", 5 }, { "trace", 6 },
    };
    for (auto const& [name, code] : kLevels)
    {
        if (value == name)
        {
            return code;
        }
    }
    return 4; // info
}

} // namespace

void Settings::load_from_json(nlohmann::json const& doc_in)
{
    if (!doc_in.is_object())
    {
        throw std::runtime_error("settings.json: top level is not an object");
    }
    // Mutable copy: normalize upstream spellings (snake_case keys,
    // legacy Tr4 names, int enum forms) into the internal forms.
    nlohmann::json doc = doc_in;
    normalize_upstream_forms(doc);

    // Session settings (booleans).
    take_bool(doc, "announce-ip-enabled", announce_ip_enabled);
    take_bool(doc, "blocklist-enabled", blocklist_enabled);
    take_bool(doc, "dht-enabled", dht_enabled);
    take_bool(doc, "download-queue-enabled", download_queue_enabled);
    take_bool(doc, "idle-seeding-limit-enabled", idle_seeding_limit_enabled);
    take_bool(doc, "incomplete-dir-enabled", incomplete_dir_enabled);
    take_bool(doc, "rename-partial-files", rename_partial_files);
    take_bool(doc, "lpd-enabled", lpd_enabled);
    take_bool(doc, "peer-port-random-on-start", peer_port_random_on_start);
    take_bool(doc, "pex-enabled", pex_enabled);
    take_bool(doc, "port-forwarding-enabled", port_forwarding_enabled);
    take_bool(doc, "queue-stalled-enabled", queue_stalled_enabled);
    take_bool(doc, "seed-ratio-limited", ratio_limit_enabled);
    take_bool(doc, "script-torrent-added-enabled", script_torrent_added_enabled);
    take_bool(doc, "script-torrent-done-enabled", script_torrent_done_enabled);
    take_bool(doc, "script-torrent-done-seeding-enabled", script_torrent_done_seeding_enabled);
    take_bool(doc, "seed-queue-enabled", seed_queue_enabled);
    take_bool(doc, "sequential-download", sequential_download);
    take_bool(doc, "trash-original-torrent-files", trash_original_torrent_files);
    take_bool(doc, "scrape-paused-torrents-enabled", scrape_paused_torrents_enabled);
    take_bool(doc, "start-added-torrents", start_added_torrents);
    take_bool(doc, "speed-limit-down-enabled", speed_limit_down_enabled);
    take_bool(doc, "speed-limit-up-enabled", speed_limit_up_enabled);
    take_bool(doc, "tcp-enabled", tcp_enabled);
    take_bool(doc, "torrent-complete-verify-enabled", torrent_complete_verify_enabled);
    take_bool(doc, "utp-enabled", utp_enabled);

    // Session settings (numbers).
    take_double(doc, "seed-ratio-limit", seed_ratio_limit);
    // The disk-cache size (RAM cache for blocks read while seeding).
    // Upstream / the GUI spell it "cache-size-mb"; older files may
    // carry "cache-size-mib". The -mb spelling wins when both are
    // present (it is the one users actually edit).
    if (auto const mb = doc.find("cache-size-mb"); mb != doc.end()
        && (mb->is_number_integer() || mb->is_number_unsigned()))
    {
        auto const value = mb->get<std::int64_t>();
        if (value >= 0)
        {
            cache_size_mib = static_cast<std::uint32_t>(value);
        }
    }
    else
    {
        take_uint(doc, "cache-size-mib", cache_size_mib);
    }
    take_uint(doc, "download-queue-size", download_queue_size);
    take_uint(doc, "max-checking-torrents", max_checking_torrents);
    take_uint(doc, "max-checking-torrents-per-disk", max_checking_torrents_per_disk);
    // Legacy upgrade: 1 used to be the global default, written by
    // set() on every save. Without the per-disk key, treat a lone
    // "1" as that old default (no global cap) so the per-disk cap
    // takes over; an explicit other value is kept as-is.
    if (!doc.contains("max-checking-torrents-per-disk") && max_checking_torrents == 1)
    {
        max_checking_torrents = 0;
    }
    take_uint(doc, "peer-limit-global", peer_limit_global);
    take_uint(doc, "peer-limit-per-torrent", peer_limit_per_torrent);
    take_uint(doc, "queue-stalled-minutes", queue_stalled_minutes);
    take_uint(doc, "reqq", reqq);
    take_uint(doc, "seed-queue-size", seed_queue_size);
    take_uint(doc, "speed-limit-down", speed_limit_down);
    take_uint(doc, "speed-limit-up", speed_limit_up);
    take_uint(doc, "upload-slots-per-torrent", upload_slots_per_torrent);
    take_uint(doc, "idle-seeding-limit", idle_seeding_limit);
    take_uint(doc, "sleep-per-seconds-during-verify", sleep_per_seconds_during_verify);
    take_uint(doc, "peer-port", peer_port);
    take_uint(doc, "peer-port-random-low", peer_port_random_low);
    take_uint(doc, "peer-port-random-high", peer_port_random_high);
    take_uint(doc, "peer-socket-diffserv", peer_socket_diffserv);
    take_umask(doc, umask);

    // Session settings (vectors / strings / paths).
    take_string_vector(doc, "preferred-transports", preferred_transports);
    take_string_vector(doc, "ip-endpoints-ipv4", ip_endpoints_ipv4);
    take_string_vector(doc, "ip-endpoints-ipv6", ip_endpoints_ipv6);
    take_string(doc, "announce-ip", announce_ip);
    take_string(doc, "bind-address-ipv4", bind_address_ipv4);
    take_string(doc, "bind-address-ipv6", bind_address_ipv6);
    take_string(doc, "blocklist-url", blocklist_url);
    take_string(doc, "default-trackers", default_trackers);
    take_path(doc, "download-dir", download_dir);
    take_path(doc, "incomplete-dir", incomplete_dir);
    take_string(doc, "peer-congestion-algorithm", peer_congestion_algorithm);
    take_string(doc, "script-torrent-added-filename", script_torrent_added_filename);
    take_string(doc, "script-torrent-done-filename", script_torrent_done_filename);
    take_string(doc, "script-torrent-done-seeding-filename", script_torrent_done_seeding_filename);
    take_string(doc, "encryption", encryption);
    take_string(doc, "preallocation", preallocation);
    take_string(doc, "torrent-added-verify-mode", torrent_added_verify_mode);
    take_string(doc, "message-level", message_level);
    if (auto it = doc.find("proxy-url"); it != doc.end())
    {
        if (it->is_null())
        {
            proxy_url.reset();
        }
        else if (it->is_string())
        {
            proxy_url = it->get<std::string>();
        }
    }

    // Alt-speed settings.
    take_bool(doc, "alt-speed-enabled", alt_speed_enabled);
    take_bool(doc, "alt-speed-time-enabled", alt_speed_time_enabled);
    take_uint(doc, "alt-speed-down", alt_speed_down);
    take_uint(doc, "alt-speed-up", alt_speed_up);
    take_uint(doc, "alt-speed-time-begin", alt_speed_time_begin);
    take_uint(doc, "alt-speed-time-end", alt_speed_time_end);
    take_string(doc, "alt-speed-time-day", alt_speed_time_day);

    // RPC server settings.
    take_bool(doc, "rpc-enabled", rpc_enabled);
    take_bool(doc, "rpc-authentication-required", rpc_authentication_required);
    take_bool(doc, "anti-brute-force-enabled", anti_brute_force_enabled);
    take_bool(doc, "rpc-host-whitelist-enabled", rpc_host_whitelist_enabled);
    take_bool(doc, "rpc-whitelist-enabled", rpc_whitelist_enabled);
    take_uint(doc, "anti-brute-force-threshold", anti_brute_force_threshold);
    take_string(doc, "rpc-bind-address", rpc_bind_address);
    take_string(doc, "rpc-host-whitelist", rpc_host_whitelist);
    take_string(doc, "rpc-password", rpc_password);
    take_string(doc, "rpc-url", rpc_url);
    take_string(doc, "rpc-username", rpc_username);
    take_string(doc, "rpc-whitelist", rpc_whitelist);
    take_octal_mode(doc, "rpc-socket-mode", rpc_socket_mode);
    take_uint(doc, "rpc-port", rpc_port);

    // Keep anything we do not know, verbatim.
    unknown = nlohmann::json::object();
    for (auto it = doc.begin(); it != doc.end(); ++it)
    {
        if (!known_keys().contains(it.key()))
        {
            unknown[it.key()] = it.value();
        }
    }
}

nlohmann::json Settings::to_json() const
{
    nlohmann::json out = unknown; // unknown keys first; known keys win below
    auto set = [&out](char const* key, auto const& value) { out[key] = value; };

    set("announce-ip", announce_ip);
    set("announce-ip-enabled", announce_ip_enabled);
    set("bind-address-ipv4", bind_address_ipv4);
    set("bind-address-ipv6", bind_address_ipv6);
    set("blocklist-enabled", blocklist_enabled);
    set("blocklist-url", blocklist_url);
    // Write both spellings with the same value so upstream and the
    // GUI both see the cache size they edit.
    set("cache-size-mb", cache_size_mib);
    set("cache-size-mib", cache_size_mib);
    set("default-trackers", default_trackers);
    set("dht-enabled", dht_enabled);
    set("download-dir", download_dir.string());
    set("download-queue-enabled", download_queue_enabled);
    set("download-queue-size", download_queue_size);
    set("encryption", encryption);
    set("idle-seeding-limit", idle_seeding_limit);
    set("idle-seeding-limit-enabled", idle_seeding_limit_enabled);
    set("incomplete-dir", incomplete_dir.string());
    set("incomplete-dir-enabled", incomplete_dir_enabled);
    set("ip-endpoints-ipv4", ip_endpoints_ipv4);
    set("ip-endpoints-ipv6", ip_endpoints_ipv6);
    set("ip_endpoints_ipv4", ip_endpoints_ipv4);
    set("ip_endpoints_ipv6", ip_endpoints_ipv6);
    set("lpd-enabled", lpd_enabled);
    // Upstream writes message-level as an int (0=off .. 6=trace).
    set("message-level", message_level_code(message_level));
    set("peer-congestion-algorithm", peer_congestion_algorithm);
    set("peer-limit-global", peer_limit_global);
    set("peer-limit-per-torrent", peer_limit_per_torrent);
    set("peer-port", peer_port);
    set("peer-port-random-high", peer_port_random_high);
    set("peer-port-random-low", peer_port_random_low);
    set("peer-port-random-on-start", peer_port_random_on_start);
    set("peer-socket-diffserv", peer_socket_diffserv);
    set("peer_socket_diffserv", peer_socket_diffserv);
    set("pex-enabled", pex_enabled);
    set("port-forwarding-enabled", port_forwarding_enabled);
    // Upstream writes preallocation and preferred-transports as ints
    // (0=none,1=sparse,2=full; 0=utp,1=tcp).
    set("preallocation", preallocation_code(preallocation));
    auto const transport_codes_out = transport_codes(preferred_transports);
    set("preferred-transports", transport_codes_out);
    set("preferred_transports", transport_codes_out);
    if (proxy_url.has_value())
    {
        set("proxy-url", *proxy_url);
        set("proxy_url", *proxy_url);
    }
    else
    {
        set("proxy-url", nullptr);
        set("proxy_url", nullptr);
    }
    set("queue-stalled-enabled", queue_stalled_enabled);
    set("queue-stalled-minutes", queue_stalled_minutes);
    set("seed-ratio-limit", seed_ratio_limit);
    set("seed-ratio-limited", ratio_limit_enabled);
    set("seed_ratio_limit", seed_ratio_limit);
    set("seed_ratio_limited", ratio_limit_enabled);
    set("ratio-limit", seed_ratio_limit);
    set("ratio-limit-enabled", ratio_limit_enabled);
    set("rename-partial-files", rename_partial_files);
    set("reqq", reqq);
    set("scrape-paused-torrents-enabled", scrape_paused_torrents_enabled);
    set("script-torrent-added-enabled", script_torrent_added_enabled);
    set("script-torrent-added-filename", script_torrent_added_filename);
    set("script-torrent-done-enabled", script_torrent_done_enabled);
    set("script-torrent-done-filename", script_torrent_done_filename);
    set("script-torrent-done-seeding-enabled", script_torrent_done_seeding_enabled);
    set("script-torrent-done-seeding-filename", script_torrent_done_seeding_filename);
    set("script_torrent_done_seeding_enabled", script_torrent_done_seeding_enabled);
    set("script_torrent_done_seeding_filename", script_torrent_done_seeding_filename);
    set("seed-queue-enabled", seed_queue_enabled);
    set("max-checking-torrents", max_checking_torrents);
    set("max-checking-torrents-per-disk", max_checking_torrents_per_disk);
    set("seed-queue-size", seed_queue_size);
    set("sequential-download", sequential_download);
    set("sequential_download", sequential_download);
    set("sleep-per-seconds-during-verify", sleep_per_seconds_during_verify);
    set("speed-limit-down", speed_limit_down);
    set("speed-limit-down-enabled", speed_limit_down_enabled);
    set("speed-limit-up", speed_limit_up);
    set("speed-limit-up-enabled", speed_limit_up_enabled);
    set("start-added-torrents", start_added_torrents);
    set("tcp-enabled", tcp_enabled);
    set("torrent-added-verify-mode", torrent_added_verify_mode);
    set("torrent-complete-verify-enabled", torrent_complete_verify_enabled);
    set("torrent_complete_verify_enabled", torrent_complete_verify_enabled);
    set("trash-original-torrent-files", trash_original_torrent_files);
    set("umask", umask);
    set("upload-slots-per-torrent", upload_slots_per_torrent);
    set("utp-enabled", utp_enabled);

    set("alt-speed-down", alt_speed_down);
    set("alt-speed-enabled", alt_speed_enabled);
    set("alt-speed-time-begin", alt_speed_time_begin);
    // Upstream writes alt-speed-time-day as a TR_SCHED_* bitmask.
    set("alt-speed-time-day", sched_day_mask(alt_speed_time_day));
    set("alt_speed_time_day", sched_day_mask(alt_speed_time_day));
    set("alt-speed-time-enabled", alt_speed_time_enabled);
    set("alt-speed-time-end", alt_speed_time_end);
    set("alt-speed-up", alt_speed_up);

    set("anti-brute-force-enabled", anti_brute_force_enabled);
    set("anti-brute-force-threshold", anti_brute_force_threshold);
    set("rpc-authentication-required", rpc_authentication_required);
    set("rpc-bind-address", rpc_bind_address);
    set("rpc-enabled", rpc_enabled);
    set("rpc-host-whitelist", rpc_host_whitelist);
    set("rpc-host-whitelist-enabled", rpc_host_whitelist_enabled);
    set("rpc-port", rpc_port);
    set("rpc-password", rpc_password);
    set("rpc-socket-mode", rpc_socket_mode);
    set("rpc_socket_mode", rpc_socket_mode);
    set("rpc-url", rpc_url);
    set("rpc-username", rpc_username);
    set("rpc-whitelist", rpc_whitelist);
    set("rpc-whitelist-enabled", rpc_whitelist_enabled);

    return out;
}

bool Settings::load_from_file(std::filesystem::path const& config_dir) const
{
    auto const file = config_dir / "settings.json";
    if (!std::filesystem::exists(file))
    {
        return false;
    }
    // Mutable copy: load_from_json is a mutator by design (defaults are
    // the starting point), so load into a temporary and copy back.
    Settings tmp;
    tmp.download_dir = download_dir;
    tmp.incomplete_dir = incomplete_dir;
    std::ifstream in(file);
    if (!in)
    {
        throw std::runtime_error("cannot open " + file.string());
    }
    try
    {
        tmp.load_from_json(nlohmann::json::parse(in));
    }
    catch (...)
    {
        // Empty / zeroed / half-written file (a reboot racing the
        // shutdown save): fall back to defaults instead of dying
        // in a restart loop; the next save rewrites the file.
        return false;
    }
    *const_cast<Settings*>(this) = std::move(tmp);
    return true;
}

void Settings::save_to_file(std::filesystem::path const& config_dir) const
{
    std::filesystem::create_directories(config_dir);
    auto const file = config_dir / "settings.json";
    // Write to a temp file and rename over the original: a reboot
    // racing the shutdown save must not leave a zeroed settings.json
    // behind (it used to, and the daemon died parsing it).
    auto const tmp = file.string() + ".tmp";
    {
        std::ofstream out(tmp);
        if (!out)
        {
            throw std::runtime_error("cannot write " + tmp);
        }
        out << to_json().dump(4) << '\n';
        out.flush();
        if (!out)
        {
            throw std::runtime_error("cannot write " + tmp);
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, file, ec);
    if (ec)
    {
        std::filesystem::remove(tmp, ec);
        throw std::runtime_error("cannot rename " + tmp + " to " + file.string());
    }
}

std::filesystem::path Settings::default_config_dir()
{
#if defined(_WIN32)
    if (auto const* appdata = std::getenv("APPDATA"); appdata != nullptr && *appdata != '\0')
    {
        return std::filesystem::path(appdata) / "transmission" / "daemon";
    }
    return home_dir() / "AppData" / "Roaming" / "transmission" / "daemon";
#elif defined(__APPLE__)
    return home_dir() / "Library" / "Application Support" / "transmission" / "daemon";
#else
    if (auto const* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && *xdg != '\0')
    {
        return std::filesystem::path(xdg) / "transmission-daemon";
    }
    return home_dir() / ".config" / "transmission-daemon";
#endif
}

std::filesystem::path default_download_dir()
{
    auto const home = home_dir();
    if (home.empty())
    {
        return {};
    }
    return home / "Downloads";
}
