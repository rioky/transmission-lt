#include <atomic>
#include <cassert>
#include <cstring>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include <libtorrent/alert.hpp>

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

// Base for make_settings_pack tests: specific (non-wildcard) binds
// and a fixed peer port, so build_listen_interfaces() never needs
// interface enumeration (except where a test clears the binds on
// purpose). Everything else stays at upstream defaults unless a
// test overrides it.
Settings settings_pack_base()
{
    Settings s;
    s.bind_address_ipv4 = "127.0.0.1";
    s.bind_address_ipv6 = "::1";
    s.peer_port_random_on_start = false;
    s.peer_port = 51413;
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
    // No algorithm: libtorrent default (3000 bytes/RTT) is left
    // untouched; cubic sets the explicit gain instead.
    assert(gain() == 3000);
    s.peer_congestion_algorithm = "cubic";
    assert(gain() == 3);
    s.peer_congestion_algorithm = "bbr";
    assert(gain() == 4);
    s.peer_congestion_algorithm = "htcp";
    assert(gain() == 4);
    s.peer_congestion_algorithm = "reno";
    assert(gain() == 2);
    s.peer_congestion_algorithm = "unknown";
    assert(gain() == 3000);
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

void test_settings_pack_encryption()
{
    auto check = [](std::string encryption, int expected_out, int expected_in) {
        Settings s = settings_pack_base();
        s.encryption = std::move(encryption);
        auto const pack = make_settings_pack(s);
        assert(pack.get_int(libtorrent::settings_pack::out_enc_policy) == expected_out);
        assert(pack.get_int(libtorrent::settings_pack::in_enc_policy) == expected_in);
        assert(pack.get_int(libtorrent::settings_pack::allowed_enc_level)
               == static_cast<int>(libtorrent::settings_pack::pe_both));
    };
    check("required", static_cast<int>(libtorrent::settings_pack::pe_forced),
          static_cast<int>(libtorrent::settings_pack::pe_forced));
    check("tolerated", static_cast<int>(libtorrent::settings_pack::pe_disabled),
          static_cast<int>(libtorrent::settings_pack::pe_enabled));
    check("allowed", static_cast<int>(libtorrent::settings_pack::pe_enabled),
          static_cast<int>(libtorrent::settings_pack::pe_enabled));
    // Default ("preferred") and unknown spellings both fall back
    // to pe_enabled in both directions.
    check("preferred", static_cast<int>(libtorrent::settings_pack::pe_enabled),
          static_cast<int>(libtorrent::settings_pack::pe_enabled));
    check("bogus", static_cast<int>(libtorrent::settings_pack::pe_enabled),
          static_cast<int>(libtorrent::settings_pack::pe_enabled));
    std::cout << "settings-pack encryption OK\n";
}

void test_settings_pack_transports_and_discovery()
{
    // preferred_transports={"tcp"} disables uTP, enables TCP.
    {
        Settings s = settings_pack_base();
        s.preferred_transports = { "tcp" };
        auto const pack = make_settings_pack(s);
        assert(!pack.get_bool(libtorrent::settings_pack::enable_outgoing_utp));
        assert(!pack.get_bool(libtorrent::settings_pack::enable_incoming_utp));
        assert(pack.get_bool(libtorrent::settings_pack::enable_outgoing_tcp));
        assert(pack.get_bool(libtorrent::settings_pack::enable_incoming_tcp));
    }
    // utp_enabled=false disables uTP even with an empty
    // preferred_transports (which disables nothing on its own);
    // TCP stays enabled.
    {
        Settings s = settings_pack_base();
        s.utp_enabled = false;
        s.preferred_transports.clear();
        auto const pack = make_settings_pack(s);
        assert(!pack.get_bool(libtorrent::settings_pack::enable_outgoing_utp));
        assert(!pack.get_bool(libtorrent::settings_pack::enable_incoming_utp));
        assert(pack.get_bool(libtorrent::settings_pack::enable_outgoing_tcp));
        assert(pack.get_bool(libtorrent::settings_pack::enable_incoming_tcp));
    }
    // Discovery / port forwarding map directly; port_forwarding is
    // the combined UPnP + NAT-PMP switch.
    {
        Settings s = settings_pack_base();
        s.dht_enabled = true;
        s.lpd_enabled = false;
        s.port_forwarding_enabled = true;
        auto const pack = make_settings_pack(s);
        assert(pack.get_bool(libtorrent::settings_pack::enable_dht));
        assert(!pack.get_bool(libtorrent::settings_pack::enable_lsd));
        assert(pack.get_bool(libtorrent::settings_pack::enable_upnp));
        assert(pack.get_bool(libtorrent::settings_pack::enable_natpmp));
    }
    {
        Settings s = settings_pack_base();
        s.dht_enabled = false;
        s.lpd_enabled = false;
        s.port_forwarding_enabled = false;
        auto const pack = make_settings_pack(s);
        assert(!pack.get_bool(libtorrent::settings_pack::enable_dht));
        assert(!pack.get_bool(libtorrent::settings_pack::enable_lsd));
        assert(!pack.get_bool(libtorrent::settings_pack::enable_upnp));
        assert(!pack.get_bool(libtorrent::settings_pack::enable_natpmp));
    }
    std::cout << "settings-pack transports and discovery OK\n";
}

void test_settings_pack_limits()
{
    Settings s = settings_pack_base();
    s.peer_limit_global = 123;
    s.reqq = 4567;
    s.peer_socket_diffserv = 0x20;
    s.ratio_limit_enabled = true;
    s.seed_ratio_limit = 2.0;
    s.cache_size_mib = 16;
    s.sleep_per_seconds_during_verify = 250;
    auto const pack = make_settings_pack(s);
    assert(pack.get_int(libtorrent::settings_pack::connections_limit) == 123);
    assert(pack.get_int(libtorrent::settings_pack::max_out_request_queue) == 4567);
    assert(pack.get_int(libtorrent::settings_pack::max_allowed_in_request_queue) == 4567);
    assert(pack.get_int(libtorrent::settings_pack::peer_dscp) == 0x20);
    // Ratio is a percentage: 2.0 -> 200.
    assert(pack.get_int(libtorrent::settings_pack::share_ratio_limit) == 200);
#if defined(TORRENT_ABI_VERSION) && (TORRENT_ABI_VERSION == 1)
    // cache_size is in 16 KiB blocks: 16 MiB * 64 == 1024.
    assert(pack.get_int(libtorrent::settings_pack::cache_size) == 1024);
    assert(pack.get_int(libtorrent::settings_pack::file_checks_delay_per_block) == 250);
#endif

    // Disabled ratio limit: libtorrent's -1 "no limit" convention.
    s.ratio_limit_enabled = false;
    assert(make_settings_pack(s).get_int(libtorrent::settings_pack::share_ratio_limit) == -1);
    std::cout << "settings-pack limits OK\n";
}

void test_settings_pack_proxy()
{
    using sp = libtorrent::settings_pack;
    // socks5 with userinfo: proxy_type is the authenticated variant.
    {
        Settings s = settings_pack_base();
        s.proxy_url = "socks5://user:pass@proxy.example:1080";
        auto const pack = make_settings_pack(s);
        assert(pack.get_str(sp::proxy_hostname) == "proxy.example");
        assert(pack.get_str(sp::proxy_username) == "user");
        assert(pack.get_str(sp::proxy_password) == "pass");
        assert(pack.get_int(sp::proxy_port) == 1080);
        assert(pack.get_int(sp::proxy_type) == static_cast<int>(sp::socks5_pw));
        assert(!pack.get_bool(sp::proxy_hostnames));
    }
    // socks5h resolves hostnames via the proxy; default port 1080.
    {
        Settings s = settings_pack_base();
        s.proxy_url = "socks5h://proxy.example";
        auto const pack = make_settings_pack(s);
        assert(pack.get_str(sp::proxy_hostname) == "proxy.example");
        assert(pack.get_int(sp::proxy_port) == 1080);
        assert(pack.get_int(sp::proxy_type) == static_cast<int>(sp::socks5));
        assert(pack.get_bool(sp::proxy_hostnames));
    }
    // Plain http proxy: default port 80.
    {
        Settings s = settings_pack_base();
        s.proxy_url = "http://proxy.example";
        auto const pack = make_settings_pack(s);
        assert(pack.get_str(sp::proxy_hostname) == "proxy.example");
        assert(pack.get_int(sp::proxy_port) == 80);
        assert(pack.get_int(sp::proxy_type) == static_cast<int>(sp::http));
    }
    // No proxy (proxy_url unset): none / 0 / empty hostname.
    {
        Settings s = settings_pack_base();
        auto const pack = make_settings_pack(s);
        assert(pack.get_int(sp::proxy_type) == static_cast<int>(sp::none));
        assert(pack.get_int(sp::proxy_port) == 0);
        assert(pack.get_str(sp::proxy_hostname).empty());
        assert(pack.get_str(sp::proxy_username).empty());
        assert(pack.get_str(sp::proxy_password).empty());
    }
    std::cout << "settings-pack proxy OK\n";
}

void test_settings_pack_rate_limits()
{
    // Normal limits: KiB/s -> bytes/s (*1024), via make_settings_pack
    // (which applies them through apply_alt_speed).
    {
        Settings s = settings_pack_base();
        s.speed_limit_up_enabled = true;
        s.speed_limit_up = 100;
        s.speed_limit_down_enabled = true;
        s.speed_limit_down = 200;
        auto const pack = make_settings_pack(s);
        assert(pack.get_int(libtorrent::settings_pack::upload_rate_limit) == 102400);
        assert(pack.get_int(libtorrent::settings_pack::download_rate_limit) == 204800);
    }
    // Disabled normal limits: 0 (unlimited), values ignored.
    {
        Settings s = settings_pack_base();
        s.speed_limit_up_enabled = false;
        s.speed_limit_up = 100;
        s.speed_limit_down_enabled = false;
        s.speed_limit_down = 200;
        auto const pack = make_settings_pack(s);
        assert(pack.get_int(libtorrent::settings_pack::upload_rate_limit) == 0);
        assert(pack.get_int(libtorrent::settings_pack::download_rate_limit) == 0);
    }
    // Alt-speed enabled, schedule off (alt_speed_time_enabled stays
    // false): alt values win over the normal limits.
    {
        Settings s = settings_pack_base();
        s.speed_limit_up_enabled = true;
        s.speed_limit_up = 100;
        s.speed_limit_down_enabled = true;
        s.speed_limit_down = 200;
        s.alt_speed_enabled = true;
        s.alt_speed_time_enabled = false;
        s.alt_speed_up = 10;
        s.alt_speed_down = 20;
        auto const pack = make_settings_pack(s);
        assert(pack.get_int(libtorrent::settings_pack::upload_rate_limit) == 10240);
        assert(pack.get_int(libtorrent::settings_pack::download_rate_limit) == 20480);
    }
    std::cout << "settings-pack rate limits OK\n";
}

void test_settings_pack_announce_ip_and_outgoing()
{
    // announce_ip is forwarded only when enabled and non-empty.
    {
        Settings s = settings_pack_base();
        s.announce_ip_enabled = true;
        s.announce_ip = "203.0.113.9";
        assert(make_settings_pack(s).get_str(libtorrent::settings_pack::announce_ip)
               == "203.0.113.9");
    }
    {
        Settings s = settings_pack_base();
        s.announce_ip_enabled = false;
        s.announce_ip = "203.0.113.9";
        assert(make_settings_pack(s).get_str(libtorrent::settings_pack::announce_ip).empty());
    }
    // Base binds pin outgoing_interfaces in IPv4,IPv6 order.
    {
        Settings s = settings_pack_base();
        assert(make_settings_pack(s).get_str(libtorrent::settings_pack::outgoing_interfaces)
               == "127.0.0.1,::1");
    }
    // Empty binds: no pinning (listen_interfaces enumeration is
    // the only place that touches the network interfaces here).
    {
        Settings s = settings_pack_base();
        s.bind_address_ipv4.clear();
        s.bind_address_ipv6.clear();
        assert(make_settings_pack(s).get_str(libtorrent::settings_pack::outgoing_interfaces).empty());
    }
    // Wildcard binds ("0.0.0.0" / "::", upstream's all-interfaces
    // spelling) pin nothing either: pinning them made every other
    // outgoing attempt bind to the wrong address family.
    {
        Settings s = settings_pack_base();
        s.bind_address_ipv4 = "0.0.0.0";
        s.bind_address_ipv6 = "::";
        assert(make_settings_pack(s).get_str(libtorrent::settings_pack::outgoing_interfaces).empty());
    }
    std::cout << "settings-pack announce_ip and outgoing OK\n";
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
    test_settings_pack_encryption();
    test_settings_pack_transports_and_discovery();
    test_settings_pack_limits();
    test_settings_pack_proxy();
    test_settings_pack_rate_limits();
    test_settings_pack_announce_ip_and_outgoing();
    std::cout << "all engine tests passed\n";
    return 0;
}
