#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>

#include "settings.hpp"

namespace
{

void test_defaults()
{
    Settings s;
    assert(s.download_queue_size == 5);
    assert(s.peer_limit_global == 200);
    assert(s.peer_limit_per_torrent == 50);
    assert(s.peer_port == 51413);
    assert(s.rpc_port == 9091);
    assert(s.rpc_enabled == false);
    assert(s.dht_enabled == true);
    assert(s.encryption == "preferred");
    assert(s.preallocation == "sparse");
    assert((s.preferred_transports == std::vector<std::string>{ "utp", "tcp" }));
    assert(s.alt_speed_time_begin == 540);
    assert(s.alt_speed_time_end == 1020);
    assert(s.proxy_url == std::nullopt);
    std::cout << "defaults OK\n";
}

void test_load_and_round_trip()
{
    Settings s;
    s.load_from_json(nlohmann::json::parse(R"({
        "download-dir": "/srv/torrents",
        "rpc-port": 9092,
        "rpc-enabled": true,
        "rpc-username": "reki",
        "speed-limit-down": 500,
        "speed-limit-down-enabled": true,
        "seed-ratio-limit": 3.5,
        "seed-ratio-limited": true,
        "proxy-url": "http://proxy.example:8080",
        "preferred-transports": ["tcp"],
        "some-future-key": {"nested": 42}
    })"));
    assert(s.download_dir == "/srv/torrents");
    assert(s.rpc_port == 9092);
    assert(s.rpc_enabled == true);
    assert(s.rpc_username == "reki");
    assert(s.speed_limit_down == 500);
    assert(s.speed_limit_down_enabled == true);
    assert(s.seed_ratio_limit == 3.5);
    assert(s.ratio_limit_enabled == true);
    assert(s.proxy_url == "http://proxy.example:8080");
    assert(s.preferred_transports == std::vector<std::string>{ "tcp" });
    // Defaults for keys not present.
    assert(s.peer_port == 51413);
    assert(s.dht_enabled == true);

    auto dumped = s.to_json();
    assert(dumped["download-dir"] == "/srv/torrents");
    assert(dumped["rpc-port"] == 9092);
    assert(dumped["some-future-key"]["nested"] == 42); // unknown key survives

    Settings reloaded;
    reloaded.load_from_json(dumped);
    assert(reloaded.download_dir == "/srv/torrents");
    assert(reloaded.rpc_port == 9092);
    assert(reloaded.to_json().dump() == dumped.dump()); // stable round-trip
    std::cout << "load + round-trip OK\n";
}

void test_missing_keys_keep_defaults_and_bad_types_ignored()
{
    Settings s;
    s.load_from_json(nlohmann::json::parse(R"({
        "rpc-port": "not-a-number",
        "dht-enabled": 1,
        "download-dir": 42,
        "preferred-transports": "utp"
    })"));
    assert(s.rpc_port == 9091);
    assert(s.dht_enabled == true);
    assert(s.download_dir != "");
    assert((s.preferred_transports == std::vector<std::string>{ "utp", "tcp" }));
    std::cout << "bad types OK\n";
}

void test_file_round_trip()
{
    auto const dir = std::filesystem::temp_directory_path() / "transmission-lt-test";
    std::filesystem::remove_all(dir);

    Settings s;
    s.rpc_port = 9093;
    s.download_dir = "/data/downloads";
    s.save_to_file(dir);
    assert(std::filesystem::exists(dir / "settings.json"));

    Settings loaded;
    assert(loaded.load_from_file(dir));
    assert(loaded.rpc_port == 9093);
    assert(loaded.download_dir == "/data/downloads");
    assert(!Settings().load_from_file(dir / "does-not-exist"));
    std::filesystem::remove_all(dir);
    std::cout << "file round-trip OK\n";
}

void test_cache_size_alias()
{
    // "cache-size-mb" (upstream / GUI spelling) is the effective
    // cache size; "cache-size-mib" is only a fallback.
    Settings s;
    s.load_from_json(nlohmann::json::parse(R"({"cache-size-mb": 3072, "cache-size-mib": 4})"));
    assert(s.cache_size_mib == 3072);
    auto const dumped = s.to_json();
    assert(dumped["cache-size-mb"] == 3072);
    assert(dumped["cache-size-mib"] == 3072);
    Settings mib_only;
    mib_only.load_from_json(nlohmann::json::parse(R"({"cache-size-mib": 16})"));
    assert(mib_only.cache_size_mib == 16);
    std::cout << "cache-size alias OK\n";
}

void test_upstream_forms()
{
    // Tr5 style: snake_case keys, int enum forms (upstream's
    // current default file style).
    Settings s;
    s.load_from_json(nlohmann::json::parse(R"({
        "message_level": 3,
        "preallocation": 2,
        "encryption": 0,
        "alt_speed_time_day": 62,
        "preferred_transports": [1],
        "peer_socket_diffserv": "ef",
        "rpc_socket_mode": "0750",
        "proxy_url": "socks5://proxy.example:1080",
        "sequential_download": true,
        "seed_ratio_limit": 2.5,
        "seed_ratio_limited": true,
        "cache_size_mb": 64,
        "umask": "022"
    })"));
    assert(s.message_level == "warn");
    assert(s.preallocation == "full");
    assert(s.encryption == "allowed");
    assert(s.alt_speed_time_day == "weekdays");
    assert((s.preferred_transports == std::vector<std::string>{ "tcp" }));
    assert(s.peer_socket_diffserv == 0xb8);
    assert(s.rpc_socket_mode == 0750);
    assert(s.proxy_url == "socks5://proxy.example:1080");
    assert(s.sequential_download == true);
    assert(s.seed_ratio_limit == 2.5);
    assert(s.ratio_limit_enabled == true);
    assert(s.cache_size_mib == 64);
    assert(s.umask == 022);

    // Tr4 legacy names.
    Settings legacy;
    legacy.load_from_json(nlohmann::json::parse(
        R"({"ratio-limit": 1.5, "ratio-limit-enabled": true, "peer-socket-tos": "cs5"})"));
    assert(legacy.seed_ratio_limit == 1.5);
    assert(legacy.ratio_limit_enabled == true);
    assert(legacy.peer_socket_diffserv == 0xa0);

    // What lt writes reads back unchanged (int forms, both keys).
    auto const dumped = s.to_json();
    assert(dumped["message-level"] == 3);
    assert(dumped["preallocation"] == 2);
    assert(dumped["alt-speed-time-day"] == 62);
    assert(dumped["preferred_transports"] == nlohmann::json::array({ 1 }));
    Settings reloaded;
    reloaded.load_from_json(dumped);
    assert(reloaded.to_json().dump() == dumped.dump());
    std::cout << "upstream forms OK\n";
}

void test_unknown_keys_preserved()
{
    // Unknown keys (scalar, array and object values) are kept verbatim
    // in `unknown` and written back by to_json(), alongside known keys.
    Settings s;
    s.load_from_json(nlohmann::json::parse(R"({
        "rpc-port": 9099,
        "some-future-key": 42,
        "another": "x",
        "future-array": [1, "two", false],
        "future-object": {"nested": [true, null]}
    })"));
    assert(s.rpc_port == 9099);

    auto const dumped = s.to_json();
    assert(dumped["some-future-key"] == 42);
    assert(dumped["another"] == "x");
    assert(dumped["future-array"] == nlohmann::json::parse(R"([1, "two", false])"));
    assert(dumped["future-object"]["nested"][0] == true);
    assert(dumped["future-object"]["nested"][1].is_null());

    // Reloading the dump (and dumping again) is stable, twice over.
    Settings reloaded;
    reloaded.load_from_json(dumped);
    assert(reloaded.rpc_port == 9099);
    assert(reloaded.to_json().dump() == dumped.dump());
    Settings third;
    third.load_from_json(reloaded.to_json());
    assert(third.to_json().dump() == dumped.dump());
    std::cout << "unknown keys preserved OK\n";
}

void test_round_trip_idempotent()
{
    // Build a Settings directly with a broad set of non-default values
    // (every field below differs from its default), then
    // to_json -> load into a fresh Settings -> to_json again must
    // produce byte-identical dumps.
    Settings s;
    s.announce_ip_enabled = true;
    s.announce_ip = "203.0.113.10";
    s.bind_address_ipv4 = "10.0.0.5";
    s.bind_address_ipv6 = "fd00::1";
    s.blocklist_enabled = true;
    s.blocklist_url = "https://example.invalid/blocklist";
    s.cache_size_mib = 128;
    s.default_trackers = "https://tracker.example/announce";
    s.dht_enabled = false;
    s.download_dir = "/data/downloads";
    s.download_queue_enabled = false;
    s.download_queue_size = 2;
    s.idle_seeding_limit = 15;
    s.idle_seeding_limit_enabled = true;
    s.incomplete_dir = "/data/incomplete";
    s.incomplete_dir_enabled = true;
    s.ip_endpoints_ipv4 = { "https://ip4.example.invalid/" };
    s.ip_endpoints_ipv6 = { "https://ip6.example.invalid/" };
    s.lpd_enabled = false;
    s.peer_congestion_algorithm = "bbr";
    s.peer_limit_global = 100;
    s.peer_limit_per_torrent = 20;
    s.peer_port = 49152;
    s.peer_port_random_high = 40100;
    s.peer_port_random_low = 40000;
    s.peer_port_random_on_start = true;
    s.peer_socket_diffserv = 0xb8;
    s.pex_enabled = false;
    s.port_forwarding_enabled = false;
    s.preferred_transports = { "tcp" };
    s.proxy_url = std::string("http://proxy.example:3128");
    s.queue_stalled_enabled = false;
    s.queue_stalled_minutes = 10;
    s.ratio_limit_enabled = true;
    s.seed_ratio_limit = 3.25;
    s.rename_partial_files = false;
    s.reqq = 1024;
    s.scrape_paused_torrents_enabled = false;
    s.script_torrent_added_enabled = true;
    s.script_torrent_added_filename = "/usr/local/bin/added.sh";
    s.script_torrent_done_enabled = true;
    s.script_torrent_done_filename = "/usr/local/bin/done.sh";
    s.script_torrent_done_seeding_enabled = true;
    s.script_torrent_done_seeding_filename = "/usr/local/bin/done-seeding.sh";
    s.seed_queue_enabled = true;
    s.seed_queue_size = 3;
    s.sequential_download = true;
    s.sleep_per_seconds_during_verify = 50;
    s.speed_limit_down = 1024;
    s.speed_limit_down_enabled = true;
    s.speed_limit_up = 256;
    s.speed_limit_up_enabled = true;
    s.start_added_torrents = false;
    s.tcp_enabled = false;
    s.utp_enabled = false;
    s.torrent_added_verify_mode = "full";
    s.torrent_complete_verify_enabled = true;
    s.trash_original_torrent_files = true;
    s.umask = 0027;
    s.upload_slots_per_torrent = 4;
    s.encryption = "required";
    s.preallocation = "full";
    s.message_level = "debug";

    s.alt_speed_enabled = true;
    s.alt_speed_down = 200;
    s.alt_speed_up = 100;
    s.alt_speed_time_enabled = true;
    s.alt_speed_time_begin = 360;
    s.alt_speed_time_end = 480;
    s.alt_speed_time_day = "weekdays";

    s.rpc_enabled = true;
    s.rpc_authentication_required = true;
    s.anti_brute_force_enabled = true;
    s.anti_brute_force_threshold = 5;
    s.rpc_bind_address = "192.168.1.2";
    s.rpc_host_whitelist = "192.168.1.*";
    s.rpc_host_whitelist_enabled = false;
    s.rpc_port = 9092;
    s.rpc_password = "secret-hash";
    s.rpc_socket_mode = 0640;
    s.rpc_url = "/custom/rpc";
    s.rpc_username = "reki";
    s.rpc_whitelist = "10.0.0.0/24";
    s.rpc_whitelist_enabled = false;

    // Unknown keys set directly also survive the round trip.
    s.unknown["some-future-key"] = 99;
    s.unknown["another-future"] = "keep-me";

    auto const dumped = s.to_json();
    Settings reloaded;
    reloaded.load_from_json(dumped);
    // Spot-check that the non-defaults actually came back (dump
    // equality alone could hide both sides falling back together).
    assert(reloaded.rpc_port == 9092);
    assert(reloaded.encryption == "required");
    assert(reloaded.preallocation == "full");
    assert(reloaded.message_level == "debug");
    assert(reloaded.alt_speed_time_day == "weekdays");
    assert(reloaded.alt_speed_time_begin == 360);
    assert(reloaded.alt_speed_time_end == 480);
    assert(reloaded.preferred_transports == std::vector<std::string>{ "tcp" });
    assert(reloaded.proxy_url == "http://proxy.example:3128");
    assert(reloaded.peer_port_random_low == 40000);
    assert(reloaded.peer_port_random_high == 40100);
    assert(reloaded.cache_size_mib == 128);
    assert(reloaded.seed_ratio_limit == 3.25);
    assert(reloaded.bind_address_ipv4 == "10.0.0.5");
    assert(reloaded.bind_address_ipv6 == "fd00::1");
    assert(reloaded.torrent_added_verify_mode == "full");
    assert(reloaded.download_dir == "/data/downloads");
    assert(reloaded.incomplete_dir == "/data/incomplete");
    assert(reloaded.to_json().dump() == dumped.dump());
    std::cout << "round-trip idempotent OK\n";
}

void test_int_enum_forms()
{
    // message-level: every int <-> string pair, both load directions.
    const std::pair<int, char const*> kMessageLevels[] = {
        { 0, "off" }, { 1, "critical" }, { 2, "error" }, { 3, "warn" },
        { 4, "info" }, { 5, "debug" }, { 6, "trace" },
    };
    for (auto const& [code, name] : kMessageLevels)
    {
        Settings by_int;
        nlohmann::json doc;
        doc["message-level"] = code;
        by_int.load_from_json(doc);
        assert(by_int.message_level == name);

        Settings by_string;
        doc = nlohmann::json::object();
        doc["message-level"] = name;
        by_string.load_from_json(doc);
        assert(by_string.message_level == name);
        assert(by_string.to_json()["message-level"] == code);
    }

    // preallocation: 0=none, 1=sparse, 2=full.
    const std::pair<int, char const*> kPreallocations[] = {
        { 0, "none" }, { 1, "sparse" }, { 2, "full" },
    };
    for (auto const& [code, name] : kPreallocations)
    {
        Settings by_int;
        nlohmann::json doc;
        doc["preallocation"] = code;
        by_int.load_from_json(doc);
        assert(by_int.preallocation == name);

        Settings by_string;
        doc = nlohmann::json::object();
        doc["preallocation"] = name;
        by_string.load_from_json(doc);
        assert(by_string.preallocation == name);
        assert(by_string.to_json()["preallocation"] == code);
    }

    // encryption: 0=allowed, 1=preferred, 2=required on load; to_json()
    // writes the string form back (unlike the other enums, which are
    // written as ints), so the string round-trips unchanged.
    const std::pair<int, char const*> kEncryptions[] = {
        { 0, "allowed" }, { 1, "preferred" }, { 2, "required" },
    };
    for (auto const& [code, name] : kEncryptions)
    {
        Settings by_int;
        nlohmann::json doc;
        doc["encryption"] = code;
        by_int.load_from_json(doc);
        assert(by_int.encryption == name);

        Settings by_string;
        doc = nlohmann::json::object();
        doc["encryption"] = name;
        by_string.load_from_json(doc);
        assert(by_string.encryption == name);
        assert(by_string.to_json()["encryption"] == name);
    }

    // alt-speed-time-day: int mask <-> string, for the named schedules
    // plus single days (whose full names map back to the same mask).
    // Mask 0 is "none" (not "": "" would mask back to 127/"all").
    const std::pair<int, char const*> kSchedDays[] = {
        { 127, "all" }, { 62, "weekdays" }, { 65, "weekends" }, { 0, "none" },
        { 1, "sunday" }, { 2, "monday" }, { 64, "saturday" },
    };
    for (auto const& [mask, name] : kSchedDays)
    {
        Settings by_int;
        nlohmann::json doc;
        doc["alt-speed-time-day"] = mask;
        by_int.load_from_json(doc);
        assert(by_int.alt_speed_time_day == name);

        Settings by_string;
        doc = nlohmann::json::object();
        doc["alt-speed-time-day"] = name;
        by_string.load_from_json(doc);
        assert(by_string.alt_speed_time_day == name);
        assert(by_string.to_json()["alt-speed-time-day"] == mask);
        assert(by_string.to_json()["alt_speed_time_day"] == mask);
    }

    // Snake_case int forms normalize the same way.
    Settings snake;
    snake.load_from_json(nlohmann::json::parse(
        R"({"message_level": 6, "alt_speed_time_day": 65})"));
    assert(snake.message_level == "trace");
    assert(snake.alt_speed_time_day == "weekends");
    std::cout << "int enum forms OK\n";
}

void test_bad_values_ignored()
{
    // take_uint() only accepts integers >= 0, take_bool() only booleans,
    // take_string()/take_path() only strings, take_double() only
    // numbers, and the int-enum tables only in-range values: everything
    // else keeps the default.
    Settings s;
    auto const default_download_dir = s.download_dir;
    auto const default_incomplete_dir = s.incomplete_dir;
    // Out-of-range uint16 ports keep the default instead of wrapping.
    s.load_from_json(nlohmann::json::parse(R"({"peer-port": 70000})"));
    assert(s.peer_port == 51413);
    s.load_from_json(nlohmann::json::parse(R"({
        "peer-port": "51413",
        "rpc-port": -1,
        "download-queue-size": -1,
        "seed-queue-size": -1,
        "peer-limit-global": "200",
        "peer-limit-per-torrent": 1.5,
        "speed-limit-down": -10,
        "speed-limit-up": "fast",
        "alt-speed-down": -1,
        "alt-speed-time-begin": "09:00",
        "alt-speed-time-end": -1,
        "peer-port-random-low": -1,
        "peer-port-random-high": "65535",
        "cache-size-mb": -5,
        "seed-ratio-limit": "2.0",
        "rpc-enabled": 1,
        "dht-enabled": "false",
        "download-queue-enabled": 0,
        "encryption": 3,
        "preallocation": 3,
        "message-level": 7,
        "download-dir": 42,
        "incomplete-dir": true,
        "proxy-url": 8080,
        "preferred-transports": ["utp", true],
        "ip-endpoints-ipv4": "https://ip4.transmissionbt.com/",
        "umask": "888",
        "rpc-socket-mode": -1,
        "queue-stalled-minutes": -1,
        "reqq": "2000",
        "upload-slots-per-torrent": -1,
        "idle-seeding-limit": -1,
        "sleep-per-seconds-during-verify": -1
    })"));
    assert(s.peer_port == 51413);
    assert(s.rpc_port == 9091);
    assert(s.download_queue_size == 5);
    assert(s.seed_queue_size == 10);
    assert(s.peer_limit_global == 200);
    assert(s.peer_limit_per_torrent == 50);
    assert(s.speed_limit_down == 100);
    assert(s.speed_limit_up == 100);
    assert(s.alt_speed_down == 50);
    assert(s.alt_speed_time_begin == 540);
    assert(s.alt_speed_time_end == 1020);
    assert(s.peer_port_random_low == 49152);
    assert(s.peer_port_random_high == 65535);
    assert(s.cache_size_mib == 4);
    assert(s.seed_ratio_limit == 2.0);
    assert(s.rpc_enabled == false);
    assert(s.dht_enabled == true);
    assert(s.download_queue_enabled == true);
    assert(s.encryption == "preferred");
    assert(s.preallocation == "sparse");
    assert(s.message_level == "info");
    assert(s.download_dir == default_download_dir);
    assert(s.incomplete_dir == default_incomplete_dir);
    assert(s.proxy_url == std::nullopt);
    assert((s.preferred_transports == std::vector<std::string>{ "utp", "tcp" }));
    assert((s.ip_endpoints_ipv4 == std::vector<std::string>{ "https://ip4.transmissionbt.com/" }));
    assert(s.umask == 022);
    assert(s.rpc_socket_mode == 0750);
    assert(s.queue_stalled_minutes == 30);
    assert(s.reqq == 2000);
    assert(s.upload_slots_per_torrent == 8);
    assert(s.idle_seeding_limit == 30);
    assert(s.sleep_per_seconds_during_verify == 100);

    // Negative int enum forms fall through the same way.
    Settings negative_enums;
    negative_enums.load_from_json(nlohmann::json::parse(
        R"({"message-level": -1, "preallocation": -1, "encryption": -1})"));
    assert(negative_enums.message_level == "info");
    assert(negative_enums.preallocation == "sparse");
    assert(negative_enums.encryption == "preferred");

    // Zero is accepted: take_uint() guards only >= 0 (no lower bound
    // or port-validity check), and so does the cache-size guard.
    Settings zeros;
    zeros.load_from_json(nlohmann::json::parse(
        R"({"rpc-port": 0, "peer-port": 0, "download-queue-size": 0, "cache-size-mb": 0})"));
    assert(zeros.rpc_port == 0);
    assert(zeros.peer_port == 0);
    assert(zeros.download_queue_size == 0);
    assert(zeros.cache_size_mib == 0);
    std::cout << "bad values ignored OK\n";
}

} // namespace

int main()
{
    test_defaults();
    test_load_and_round_trip();
    test_missing_keys_keep_defaults_and_bad_types_ignored();
    test_file_round_trip();
    test_cache_size_alias();
    test_upstream_forms();
    test_unknown_keys_preserved();
    test_round_trip_idempotent();
    test_int_enum_forms();
    test_bad_values_ignored();
    std::cout << "all settings tests passed\n";
    return 0;
}
