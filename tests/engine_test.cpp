#include <atomic>
#include <cassert>
#include <iostream>
#include <string>

#include "engine.hpp"
#include "settings.hpp"
#include "settings_map.hpp"

namespace
{

// No network activity: discovery / port forwarding off, OS picks
// the listen port. Everything else stays at upstream defaults.
Settings quiet_settings()
{
    Settings s;
    s.dht_enabled = false;
    s.lpd_enabled = false;
    s.port_forwarding_enabled = false;
    s.peer_port_random_on_start = true;
    // Loopback only: a 0.0.0.0 listen makes Windows Firewall / PortMaster
    // prompt for every new exe path (build-lt\engine_test.exe, ...).
    s.bind_address_ipv4 = "127.0.0.1";
    s.bind_address_ipv6 = "::1";
    return s;
}

void test_listen_interfaces()
{
    Settings s;
    auto const interfaces = build_listen_interfaces(s);
    assert(interfaces.find("0.0.0.0:51413") != std::string::npos);
    assert(interfaces.find("[::]:51413") != std::string::npos);

    s.peer_port_random_on_start = true;
    assert(build_listen_interfaces(s).find(":0") != std::string::npos);

    s.peer_port_random_on_start = false;
    s.bind_address_ipv4 = "192.0.2.10";
    s.peer_port = 12345;
    auto const bound = build_listen_interfaces(s);
    assert(bound.find("192.0.2.10:12345") != std::string::npos);
    std::cout << "listen_interfaces OK\n";
}

void test_preallocation()
{
    Settings s;
    s.preallocation = "full";
    assert(should_allocate_all_files(s));
    s.preallocation = "sparse";
    assert(!should_allocate_all_files(s));
    s.preallocation = "none";
    assert(!should_allocate_all_files(s));
    std::cout << "preallocation OK\n";
}

void test_engine_lifecycle()
{
    Engine engine(quiet_settings());
    assert(!engine.running());

    engine.start();
    assert(engine.running());
    engine.start(); // no-op while running
    assert(engine.running());

    // Handler must be installable and replaced without a crash;
    // no alert count is asserted (nothing to announce yet).
    std::atomic<int> seen{0};
    engine.set_alert_handler([&seen](libtorrent::alert const*) { ++seen; });
    engine.set_alert_handler(nullptr);

    // Re-applying settings on a live session must not stop it.
    auto updated = quiet_settings();
    updated.speed_limit_down_enabled = true;
    updated.speed_limit_down = 100;
    engine.apply_settings(updated);
    assert(engine.running());

    engine.stop();
    assert(!engine.running());
    engine.stop(); // idempotent
    assert(!engine.running());
    std::cout << "engine lifecycle OK\n";
}

void test_random_port_in_range()
{
    Settings s = quiet_settings();
    s.peer_port_random_low = 49152;
    s.peer_port_random_high = 49160;
    Engine engine(s);
    assert(engine.peer_port() >= 49152 && engine.peer_port() <= 49160);
    engine.stop();
    // Invalid range falls back to an OS-chosen port (0 in the pack).
    s.peer_port_random_low = 60000;
    s.peer_port_random_high = 50000;
    Engine fallback(s);
    assert(fallback.peer_port() == 51413);
    fallback.stop();
    std::cout << "random port in range OK\n";
}

void test_peer_congestion_algorithm()
{
    Settings s;
    auto gain = [&] {
        return make_settings_pack(s).get_int(libtorrent::settings_pack::utp_gain_factor);
    };
    // No algorithm: libtorrent default (3), set explicitly for cubic.
    assert(gain() == 3);
    s.peer_congestion_algorithm = "cubic";
    assert(gain() == 3);
    s.peer_congestion_algorithm = "bbr";
    assert(gain() == 4);
    s.peer_congestion_algorithm = "htcp";
    assert(gain() == 4);
    s.peer_congestion_algorithm = "reno";
    assert(gain() == 2);
    s.peer_congestion_algorithm = "unknown";
    assert(gain() == 3);
    std::cout << "peer-congestion-algorithm utp_gain_factor OK\n";
}

void test_message_level_alert_mask()
{
    Settings s;
    s.message_level = "off";
    assert(make_settings_pack(s).get_int(libtorrent::settings_pack::alert_mask) == 0);
    s.message_level = "critical";
    assert(make_settings_pack(s).get_int(libtorrent::settings_pack::alert_mask)
           == static_cast<int>(libtorrent::alert_category::error));
    s.message_level = "trace";
    assert(make_settings_pack(s).get_int(libtorrent::settings_pack::alert_mask)
           == static_cast<int>(libtorrent::alert_category_t::all()));
    std::cout << "message-level alert_mask OK\n";
}

} // namespace

int main()
{
    test_listen_interfaces();
    test_preallocation();
    test_engine_lifecycle();
    test_random_port_in_range();
    test_peer_congestion_algorithm();
    test_message_level_alert_mask();
    std::cout << "all engine tests passed\n";
    return 0;
}
