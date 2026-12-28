#include <atomic>
#include <cassert>
#include <cstring>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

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
    // Both binds empty: enumeration (or the wildcard fallback)
    // decides the addresses, so only the port is stable here;
    // the per-family / `l` decisions are covered by the pure
    // choose_announcing_interfaces() tests below.
    auto const interfaces = build_listen_interfaces(s);
    assert(!interfaces.empty());
    assert(interfaces.find(":51413") != std::string::npos);

    s.peer_port_random_on_start = true;
    assert(build_listen_interfaces(s).find(":0") != std::string::npos);

    s.peer_port_random_on_start = false;
    s.bind_address_ipv4 = "192.0.2.10";
    s.peer_port = 12345;
    auto const bound = build_listen_interfaces(s);
    assert(bound.find("192.0.2.10:12345") != std::string::npos);
    // The unbound family stays wildcard.
    assert(bound.find("[::]:12345") != std::string::npos);

    s.bind_address_ipv4.clear();
    s.bind_address_ipv6 = "2001:db8::10";
    auto const bound_v6 = build_listen_interfaces(s);
    assert(bound_v6.find("0.0.0.0:12345") != std::string::npos);
    assert(bound_v6.find("[2001:db8::10]:12345") != std::string::npos);
    std::cout << "listen_interfaces OK\n";
}

void test_is_wildcard_bind()
{
    // Empty means wildcard for either family.
    assert(is_wildcard_bind("", false));
    assert(is_wildcard_bind("", true));
    assert(is_wildcard_bind("   ", false));
    assert(is_wildcard_bind("   ", true));
    // Wildcard spellings, whitespace-trimmed, for their own family.
    assert(is_wildcard_bind("0.0.0.0", false));
    assert(is_wildcard_bind(" 0.0.0.0 ", false));
    assert(is_wildcard_bind("::", true));
    assert(is_wildcard_bind(" :: ", true));
    // Specific addresses are not wildcards.
    assert(!is_wildcard_bind("192.168.1.3", false));
    assert(!is_wildcard_bind("2001:db8::1", true));
    // The other family's wildcard spelling is a specific address.
    assert(!is_wildcard_bind("0.0.0.0", true));
    assert(!is_wildcard_bind("::", false));
    std::cout << "is_wildcard_bind OK\n";
}

libtorrent::ip_interface make_test_interface(
    char const* address_text, char const* name,
    libtorrent::if_state state = libtorrent::if_state::up,
    bool preferred = true,
    libtorrent::interface_flags flags = libtorrent::if_flags::up)
{
    libtorrent::ip_interface iface;
    libtorrent::error_code ec;
    iface.interface_address = libtorrent::make_address(address_text, ec);
    assert(!ec);
    std::strncpy(iface.name, name, sizeof(iface.name) - 1);
    iface.name[sizeof(iface.name) - 1] = '\0';
    iface.state = state;
    iface.preferred = preferred;
    iface.flags = flags;
    return iface;
}

libtorrent::ip_route make_test_route(char const* destination_text, char const* name)
{
    libtorrent::ip_route route;
    libtorrent::error_code ec;
    route.destination = libtorrent::make_address(destination_text, ec);
    assert(!ec);
    std::strncpy(route.name, name, sizeof(route.name) - 1);
    route.name[sizeof(route.name) - 1] = '\0';
    return route;
}

void test_choose_announcing_interfaces_route_order()
{
    // Default route only via the second interface: the first is
    // `l`, the second announces. Down / non-preferred / flag-down
    // / duplicate / unspecified entries are dropped entirely.
    std::vector<libtorrent::ip_interface> ifs{
        make_test_interface("192.0.2.10", "eth0"),
        make_test_interface("192.0.2.11", "eth1"),
        make_test_interface("192.0.2.12", "eth2", libtorrent::if_state::down),
        make_test_interface("192.0.2.13", "eth3", libtorrent::if_state::up, false),
        make_test_interface("192.0.2.14", "eth4", libtorrent::if_state::up, true,
                            libtorrent::interface_flags{}),
        make_test_interface("192.0.2.11", "eth1-dup"),
        make_test_interface("0.0.0.0", "any"),
    };
    std::vector<libtorrent::ip_route> routes{
        make_test_route("0.0.0.0", "eth1"),
        make_test_route("0.0.0.0", "eth3"),
    };
    auto const chosen = choose_announcing_interfaces(ifs, routes);
    assert(chosen.size() == 2);
    assert(chosen[0].first == "192.0.2.10" && !chosen[0].second);
    assert(chosen[1].first == "192.0.2.11" && chosen[1].second);
    std::cout << "choose_announcing_interfaces route order OK\n";
}

void test_choose_announcing_interfaces_no_announcer()
{
    // Loopback + link-local only (default routes present, so the
    // exclusions come from loopback / link-local, not routing):
    // everything listens with `l`, nothing announces.
    std::vector<libtorrent::ip_interface> ifs{
        make_test_interface("127.0.0.1", "loopback"),
        make_test_interface("::1", "loopback"),
        make_test_interface("169.254.1.2", "ll-v4"),
        make_test_interface("fe80::1", "ll-v6"),
    };
    std::vector<libtorrent::ip_route> routes{
        make_test_route("0.0.0.0", "loopback"),
        make_test_route("0.0.0.0", "ll-v4"),
        make_test_route("::", "loopback"),
        make_test_route("::", "ll-v6"),
    };
    auto const chosen = choose_announcing_interfaces(ifs, routes);
    assert(chosen.size() == 4);
    for (auto const& [address, announce] : chosen)
    {
        assert(!address.empty());
        assert(!announce);
    }
    std::cout << "choose_announcing_interfaces no announcer OK\n";
}

void test_choose_announcing_interfaces_per_family()
{
    // One suitable IPv4 (plus a second suitable IPv4 that must
    // yield) and one suitable IPv6: exactly one announcer per
    // family.
    std::vector<libtorrent::ip_interface> ifs{
        make_test_interface("192.0.2.10", "eth0"),
        make_test_interface("192.0.2.11", "eth1"),
        make_test_interface("2001:db8::10", "eth6"),
    };
    std::vector<libtorrent::ip_route> routes{
        make_test_route("0.0.0.0", "eth0"),
        make_test_route("0.0.0.0", "eth1"),
        make_test_route("::", "eth6"),
    };
    auto const chosen = choose_announcing_interfaces(ifs, routes);
    assert(chosen.size() == 3);
    assert(chosen[0].first == "192.0.2.10" && chosen[0].second);
    assert(chosen[1].first == "192.0.2.11" && !chosen[1].second);
    assert(chosen[2].first == "2001:db8::10" && chosen[2].second);
    std::cout << "choose_announcing_interfaces per-family OK\n";
}

void test_choose_announcing_interfaces_ula_ipv6_listen_only()
{
    // ULA IPv6 address on a device with a global host route but no
    // ::/0 default route: has_internet_route() alone would pick it,
    // but announcing from a ULA socket is unreliable, so it listens
    // only (`l`) and nothing announces.
    std::vector<libtorrent::ip_interface> ifs{
        make_test_interface("fd8b::1", "tun0"),
    };
    std::vector<libtorrent::ip_route> routes{
        make_test_route("2001:db8::1", "tun0"),
    };
    auto const chosen = choose_announcing_interfaces(ifs, routes);
    assert(chosen.size() == 1);
    assert(chosen[0].first == "fd8b::1" && !chosen[0].second);
    std::cout << "choose_announcing_interfaces ULA IPv6 listen-only OK\n";
}

void test_choose_announcing_interfaces_global_ipv6_announces()
{
    // Global IPv6 address with a ::/0 default route on its device:
    // it announces.
    std::vector<libtorrent::ip_interface> ifs{
        make_test_interface("2001:db8::1", "eth6"),
    };
    std::vector<libtorrent::ip_route> routes{
        make_test_route("::", "eth6"),
    };
    auto const chosen = choose_announcing_interfaces(ifs, routes);
    assert(chosen.size() == 1);
    assert(chosen[0].first == "2001:db8::1" && chosen[0].second);
    std::cout << "choose_announcing_interfaces global IPv6 announces OK\n";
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
    test_is_wildcard_bind();
    test_choose_announcing_interfaces_route_order();
    test_choose_announcing_interfaces_no_announcer();
    test_choose_announcing_interfaces_per_family();
    test_choose_announcing_interfaces_ula_ipv6_listen_only();
    test_choose_announcing_interfaces_global_ipv6_announces();
    test_preallocation();
    test_engine_lifecycle();
    test_random_port_in_range();
    test_peer_congestion_algorithm();
    test_message_level_alert_mask();
    std::cout << "all engine tests passed\n";
    return 0;
}
