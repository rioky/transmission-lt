#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>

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

} // namespace

int main()
{
    test_defaults();
    test_load_and_round_trip();
    test_missing_keys_keep_defaults_and_bad_types_ignored();
    test_file_round_trip();
    test_cache_size_alias();
    std::cout << "all settings tests passed\n";
    return 0;
}
