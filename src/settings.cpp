#include "settings.hpp"

#include <charconv>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>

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
        if (value >= 0)
        {
            dst = static_cast<Int>(value);
        }
    }
}

// umask: a JSON number is the value verbatim, but settings.json also
// spells it as an octal string (upstream writes "022"), so accept a
// string of octal digits only -- "022" -> 18. Anything else keeps the
// current (default) value.
void take_umask(nlohmann::json const& doc, std::uint32_t& dst)
{
    take_uint(doc, "umask", dst);
    if (auto it = doc.find("umask"); it != doc.end() && it->is_string())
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
        "blocklist-enabled", "blocklist-url", "cache-size-mib", "default-trackers",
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

} // namespace

void Settings::load_from_json(nlohmann::json const& doc)
{
    if (!doc.is_object())
    {
        throw std::runtime_error("settings.json: top level is not an object");
    }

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
    if (auto const mb = doc.find("cache-size-mb"); mb != doc.end() && mb->is_number_unsigned())
    {
        cache_size_mib = static_cast<std::uint32_t>(mb->get<std::uint64_t>());
    }
    else
    {
        take_uint(doc, "cache-size-mib", cache_size_mib);
    }
    take_uint(doc, "download-queue-size", download_queue_size);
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
    take_uint(doc, "rpc-socket-mode", rpc_socket_mode);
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
    set("lpd-enabled", lpd_enabled);
    set("message-level", message_level);
    set("peer-congestion-algorithm", peer_congestion_algorithm);
    set("peer-limit-global", peer_limit_global);
    set("peer-limit-per-torrent", peer_limit_per_torrent);
    set("peer-port", peer_port);
    set("peer-port-random-high", peer_port_random_high);
    set("peer-port-random-low", peer_port_random_low);
    set("peer-port-random-on-start", peer_port_random_on_start);
    set("peer-socket-diffserv", peer_socket_diffserv);
    set("pex-enabled", pex_enabled);
    set("port-forwarding-enabled", port_forwarding_enabled);
    set("preallocation", preallocation);
    set("preferred-transports", preferred_transports);
    if (proxy_url.has_value())
    {
        set("proxy-url", *proxy_url);
    }
    else
    {
        set("proxy-url", nullptr);
    }
    set("queue-stalled-enabled", queue_stalled_enabled);
    set("queue-stalled-minutes", queue_stalled_minutes);
    set("seed-ratio-limit", seed_ratio_limit);
    set("seed-ratio-limited", ratio_limit_enabled);
    set("rename-partial-files", rename_partial_files);
    set("reqq", reqq);
    set("scrape-paused-torrents-enabled", scrape_paused_torrents_enabled);
    set("script-torrent-added-enabled", script_torrent_added_enabled);
    set("script-torrent-added-filename", script_torrent_added_filename);
    set("script-torrent-done-enabled", script_torrent_done_enabled);
    set("script-torrent-done-filename", script_torrent_done_filename);
    set("script-torrent-done-seeding-enabled", script_torrent_done_seeding_enabled);
    set("script-torrent-done-seeding-filename", script_torrent_done_seeding_filename);
    set("seed-queue-enabled", seed_queue_enabled);
    set("seed-queue-size", seed_queue_size);
    set("sequential-download", sequential_download);
    set("sleep-per-seconds-during-verify", sleep_per_seconds_during_verify);
    set("speed-limit-down", speed_limit_down);
    set("speed-limit-down-enabled", speed_limit_down_enabled);
    set("speed-limit-up", speed_limit_up);
    set("speed-limit-up-enabled", speed_limit_up_enabled);
    set("start-added-torrents", start_added_torrents);
    set("tcp-enabled", tcp_enabled);
    set("torrent-added-verify-mode", torrent_added_verify_mode);
    set("torrent-complete-verify-enabled", torrent_complete_verify_enabled);
    set("trash-original-torrent-files", trash_original_torrent_files);
    set("umask", umask);
    set("upload-slots-per-torrent", upload_slots_per_torrent);
    set("utp-enabled", utp_enabled);

    set("alt-speed-down", alt_speed_down);
    set("alt-speed-enabled", alt_speed_enabled);
    set("alt-speed-time-begin", alt_speed_time_begin);
    set("alt-speed-time-day", alt_speed_time_day);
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
    tmp.load_from_json(nlohmann::json::parse(in));
    *const_cast<Settings*>(this) = std::move(tmp);
    return true;
}

void Settings::save_to_file(std::filesystem::path const& config_dir) const
{
    std::filesystem::create_directories(config_dir);
    auto const file = config_dir / "settings.json";
    std::ofstream out(file);
    if (!out)
    {
        throw std::runtime_error("cannot write " + file.string());
    }
    out << to_json().dump(4) << '\n';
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
