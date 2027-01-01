#pragma once

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

// Default download directory (the user's Downloads folder), used as
// the initial value for download_dir / incomplete_dir.
std::filesystem::path default_download_dir();

// Alt-speed schedule day bitmask, mirroring upstream's TR_SCHED_*:
// Sun=1, Mon=2, Tue=4, Wed=8, Thu=16, Fri=32, Sat=64, all=127.
// "all"/empty -> 127, "weekdays" -> 62, "weekends" -> 65; otherwise a
// comma-separated list of weekday names (or >=3-letter prefixes).
inline int sched_day_mask(std::string const& day)
{
    std::string lowered = day;
    for (auto& ch : lowered)
    {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    if (lowered.empty() || lowered == "all")
    {
        return 127;
    }
    if (lowered == "none")
    {
        return 0;
    }
    if (lowered == "weekdays")
    {
        return 62;
    }
    if (lowered == "weekends")
    {
        return 65;
    }
    static constexpr char const* kDays[] = {
        "sunday", "monday", "tuesday", "wednesday", "thursday", "friday", "saturday",
    };
    int mask = 0;
    std::size_t start = 0;
    while (start <= lowered.size())
    {
        auto const comma = lowered.find(',', start);
        std::string token = lowered.substr(start, comma == std::string::npos
                                                     ? std::string::npos
                                                     : comma - start);
        auto const first = token.find_first_not_of(" \t");
        if (first != std::string::npos)
        {
            token.erase(0, first);
            token.erase(token.find_last_not_of(" \t") + 1);
        }
        if (token.size() >= 3)
        {
            for (int wday = 0; wday < 7; ++wday)
            {
                if (token == kDays[wday] || token == std::string(kDays[wday]).substr(0, token.size()))
                {
                    mask |= (1 << wday);
                    break;
                }
            }
        }
        if (comma == std::string::npos)
        {
            break;
        }
        start = comma + 1;
    }
    return mask;
}

// Inverse of sched_day_mask(): 127 -> "all", 62 -> "weekdays",
// 65 -> "weekends", otherwise the comma-separated full weekday
// names for the set bits (Sunday first). 0 -> "none": "" would
// mask back to 127 ("all") and lose the empty set on round-trip.
inline std::string sched_day_name(int mask)
{
    if (mask == 0)
    {
        return "none";
    }
    if (mask == 127)
    {
        return "all";
    }
    if (mask == 62)
    {
        return "weekdays";
    }
    if (mask == 65)
    {
        return "weekends";
    }
    static constexpr char const* kDays[] = {
        "sunday", "monday", "tuesday", "wednesday", "thursday", "friday", "saturday",
    };
    std::string out;
    for (int wday = 0; wday < 7; ++wday)
    {
        if (mask & (1 << wday))
        {
            if (!out.empty())
            {
                out += ',';
            }
            out += kDays[wday];
        }
    }
    return out;
}

// Preferred transports as upstream int codes: "utp" -> 0, "tcp" -> 1
// (case-insensitive); unknown names are dropped.
inline std::vector<int> transport_codes(std::vector<std::string> const& transports)
{
    std::vector<int> codes;
    for (auto const& transport : transports)
    {
        std::string lowered = transport;
        for (auto& ch : lowered)
        {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (lowered == "utp")
        {
            codes.push_back(0);
        }
        else if (lowered == "tcp")
        {
            codes.push_back(1);
        }
    }
    return codes;
}

// Settings mirrors Transmission's settings.json: one flat JSON object in
// the config directory, hyphenated keys, defaults matching upstream
// libtransmission/session-settings.h. Unknown keys are preserved
// verbatim so files written by a newer Transmission stay intact.
struct Settings
{
    // --- session settings ---
    bool announce_ip_enabled = false;
    bool blocklist_enabled = false;
    bool dht_enabled = true;
    bool download_queue_enabled = true;
    bool idle_seeding_limit_enabled = false;
    bool incomplete_dir_enabled = false;
    bool rename_partial_files = true; // is_incomplete_file_naming_enabled
    bool lpd_enabled = true;
    bool peer_port_random_on_start = false;
    bool pex_enabled = true;
    bool port_forwarding_enabled = true;
    bool queue_stalled_enabled = true;
    bool ratio_limit_enabled = false; // seed-ratio-limited
    bool script_torrent_added_enabled = false;
    bool script_torrent_done_enabled = false;
    bool script_torrent_done_seeding_enabled = false;
    bool seed_queue_enabled = false;
    bool sequential_download = false;
    bool trash_original_torrent_files = false; // should_delete_source_torrents
    bool scrape_paused_torrents_enabled = true; // should_scrape_paused_torrents
    bool start_added_torrents = true; // should_start_added_torrents
    bool speed_limit_down_enabled = false;
    bool speed_limit_up_enabled = false;
    bool tcp_enabled = true;
    bool torrent_complete_verify_enabled = false;
    bool utp_enabled = true;

    double seed_ratio_limit = 2.0;
    std::uint32_t cache_size_mib = 4;
    std::uint32_t download_queue_size = 5;
    // Max torrents hashing (checking_files) at once, globally;
    // 0 = no global cap. The per-disk cap below is the default
    // constraint: hashing is disk-bound, so one check per physical
    // disk keeps a restore (or a batch of verifies) from starting
    // hundreds of checks on the same disk threads, while distinct
    // disks hash in parallel.
    std::uint32_t max_checking_torrents = 0;
    // Max torrents hashing at once per physical disk (identified
    // by st_dev of the save path); 0 = no per-disk cap.
    std::uint32_t max_checking_torrents_per_disk = 1;
    std::uint32_t peer_limit_global = 200;
    std::uint32_t peer_limit_per_torrent = 50;
    std::uint32_t queue_stalled_minutes = 30;
    std::uint32_t reqq = 2000;
    std::uint32_t seed_queue_size = 10;
    std::uint32_t speed_limit_down = 100; // KiB/s
    std::uint32_t speed_limit_up = 100; // KiB/s
    std::uint32_t upload_slots_per_torrent = 8;
    std::uint16_t idle_seeding_limit = 30; // minutes
    std::uint32_t sleep_per_seconds_during_verify = 100; // ms
    std::uint16_t peer_port = 51413;
    std::uint16_t peer_port_random_low = 49152;
    std::uint16_t peer_port_random_high = 65535;
    std::uint32_t peer_socket_diffserv = 0x04;
    std::uint32_t umask = 022;

    std::vector<std::string> preferred_transports = { "utp", "tcp" };
    std::vector<std::string> ip_endpoints_ipv4 = { "https://ip4.transmissionbt.com/" };
    std::vector<std::string> ip_endpoints_ipv6 = { "https://ip6.transmissionbt.com/" };

    std::optional<std::string> proxy_url; // absent = no proxy
    std::string announce_ip;
    std::string bind_address_ipv4;
    std::string bind_address_ipv6;
    std::string blocklist_url = "http://www.example.com/blocklist";
    std::string default_trackers;
    std::filesystem::path download_dir = default_download_dir(); // user's Downloads
    std::filesystem::path incomplete_dir = default_download_dir(); // same as download_dir
    std::string peer_congestion_algorithm;
    std::string script_torrent_added_filename;
    std::string script_torrent_done_filename;
    std::string script_torrent_done_seeding_filename;

    // Enum-like string settings, using Transmission's spellings.
    std::string encryption = "preferred"; // required|preferred|allowed|tolerated
    std::string preallocation = "sparse"; // sparse|full|none
    std::string torrent_added_verify_mode = "fast"; // fast|full
    std::string message_level = "info"; // off|critical|error|warn|info|debug|trace

    // --- alt-speed settings ---
    bool alt_speed_enabled = false;
    bool alt_speed_time_enabled = false;
    std::uint32_t alt_speed_down = 50; // KiB/s
    std::uint32_t alt_speed_up = 50; // KiB/s
    std::uint32_t alt_speed_time_begin = 540; // minutes past midnight (9:00)
    std::uint32_t alt_speed_time_end = 1020; // minutes past midnight (17:00)
    std::string alt_speed_time_day = "all"; // all|weekdays|weekends|...

    // --- RPC server settings ---
    bool rpc_enabled = false;
    bool rpc_authentication_required = false;
    bool anti_brute_force_enabled = false;
    bool rpc_host_whitelist_enabled = true;
    bool rpc_whitelist_enabled = true;
    std::uint32_t anti_brute_force_threshold = 100;
    std::string rpc_bind_address = "0.0.0.0";
    std::string rpc_host_whitelist;
    std::string rpc_password; // Transmission stores a salted hash here
    std::string rpc_url = "/transmission/rpc";
    std::string rpc_username;
    std::string rpc_whitelist = "127.0.0.1,::1";
    std::uint32_t rpc_socket_mode = 0750;
    std::uint16_t rpc_port = 9091;

    // Keys this build does not know, kept verbatim for save().
    nlohmann::json unknown = nlohmann::json::object();

    // Load from JSON text. Missing keys keep defaults; unknown keys go
    // to `unknown`. Throws nlohmann::json::parse_error on bad JSON.
    void load_from_json(nlohmann::json const& doc);

    // Serialize to JSON text (sorted keys, indent 4) like upstream.
    nlohmann::json to_json() const;

    // Load <config_dir>/settings.json if it exists; otherwise keep
    // defaults. Returns false when the file was absent.
    bool load_from_file(std::filesystem::path const& config_dir) const;

    // Write to <config_dir>/settings.json (creating the directory).
    void save_to_file(std::filesystem::path const& config_dir) const;

    // Default config directory for this platform (XDG / APPDATA /
    // Application Support), mirroring Transmission's layout.
    static std::filesystem::path default_config_dir();
};
