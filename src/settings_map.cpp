#include "settings_map.hpp"

#include <libtorrent/alert.hpp>
#include <libtorrent/aux_/ip_helpers.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <ctime>
#include <cstdint>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace
{

// KiB/s (Settings) -> bytes/s (libtorrent), clamped to int range.
int kibs_to_bps(std::uint32_t kib_per_second)
{
    auto const value = static_cast<std::uint64_t>(kib_per_second) * 1024ULL;
    return value > static_cast<std::uint64_t>(std::numeric_limits<int>::max())
        ? std::numeric_limits<int>::max()
        : static_cast<int>(value);
}

int clamp_int(std::int64_t value)
{
    return static_cast<int>(std::clamp<std::int64_t>(
        value, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
}

// message-level -> alert_mask bitmask. Transmission levels map onto
// alert_category flags: critical = errors only; error adds
// performance warnings; warn adds the operational categories; info
// is everything except the *_log debug categories; trace is all.
// Unknown spellings fall back to "info".
std::uint32_t alert_mask_for_message_level(std::string const& level)
{
    using namespace libtorrent::alert_category;
    if (level == "off")
    {
        return 0;
    }
    if (level == "critical")
    {
        return static_cast<std::uint32_t>(error);
    }
    if (level == "error")
    {
        return static_cast<std::uint32_t>(error | performance_warning);
    }
    if (level == "warn")
    {
        return static_cast<std::uint32_t>(error | performance_warning | status | tracker
                                          // Qualified: enum_net.hpp pulls in
                                          // winsock2.h, whose ::connect also
                                          // shows up in ordinary lookup.
                                          | peer | libtorrent::alert_category::connect
                                          | storage | port_mapping
                                          | ip_block | dht | stats);
    }
    if (level == "trace")
    {
        return static_cast<std::uint32_t>(libtorrent::alert_category_t::all());
    }
    auto mask = libtorrent::alert_category_t::all();
    mask &= ~session_log;
    mask &= ~torrent_log;
    mask &= ~peer_log;
    mask &= ~dht_log;
    mask &= ~port_mapping_log;
    mask &= ~picker_log;
    return static_cast<std::uint32_t>(mask);
}

// Case-insensitive membership test for preferred_transports
// (values are spelled "utp" / "tcp").
bool contains_transport(std::vector<std::string> const& transports, char const* wanted)
{
    for (auto const& transport : transports)
    {
        bool equal = transport.size() == std::string_view(wanted).size();
        for (std::size_t i = 0; equal && i < transport.size(); ++i)
        {
            auto const a = static_cast<unsigned char>(transport[i]);
            auto const b = static_cast<unsigned char>(wanted[i]);
            equal = std::tolower(a) == std::tolower(b);
        }
        if (equal)
        {
            return true;
        }
    }
    return false;
}

std::string to_lower(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (auto const ch : text)
    {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

// peer-congestion-algorithm names a TCP congestion algorithm, but
// libtorrent leaves TCP to the OS; the closest knob is the uTP
// congestion-window gain. Aggressive algorithms (bbr, htcp) raise it,
// conservative ones (reno) lower it, cubic sets it explicitly to 3.
// Returns -1 for "" / unknown: leave the libtorrent default (3000)
// alone.
int utp_gain_factor_for(std::string const& algorithm)
{
    std::string const name = to_lower(algorithm);
    if (name == "cubic")
    {
        return 3;
    }
    if (name == "bbr" || name == "htcp" || name == "westwood")
    {
        return 4;
    }
    if (name == "reno" || name == "newreno")
    {
        return 2;
    }
    return -1;
}

int hex_value(char ch)
{
    if (ch >= '0' && ch <= '9')
    {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f')
    {
        return ch - 'a' + 10;
    }
    if (ch >= 'A' && ch <= 'F')
    {
        return ch - 'A' + 10;
    }
    return -1;
}

// Percent-decodes userinfo (e.g. "user%40name"). A '+' stays a
// literal '+' (this is userinfo, not form encoding) and a malformed
// '%' sequence is kept verbatim.
std::string percent_decode(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();)
    {
        if (text[i] == '%' && i + 2 < text.size() && hex_value(text[i + 1]) >= 0 && hex_value(text[i + 2]) >= 0)
        {
            out.push_back(static_cast<char>(hex_value(text[i + 1]) * 16 + hex_value(text[i + 2])));
            i += 3;
        }
        else
        {
            out.push_back(text[i]);
            ++i;
        }
    }
    return out;
}

bool parse_port(std::string_view text, int& port)
{
    if (text.empty())
    {
        return false;
    }
    for (auto const ch : text)
    {
        if (ch < '0' || ch > '9')
        {
            return false;
        }
    }
    int value = 0;
    auto const result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc() || result.ptr != text.data() + text.size() || value < 1 || value > 65535)
    {
        return false;
    }
    port = value;
    return true;
}

struct ParsedProxy
{
    int type = static_cast<int>(libtorrent::settings_pack::none);
    std::string host;
    int port = 0;
    std::string username;
    std::string password;
    bool hostnames_via_proxy = false;
};

// Parses "[user[:password]@]host[:port]" after a scheme. Returns
// false on a missing scheme/host or a bad port; the scheme decides
// proxy_type and the default port (http 80, https 443, socks 1080).
bool parse_proxy_url(std::string_view url, ParsedProxy& out)
{
    auto const scheme_end = url.find("://");
    if (scheme_end == std::string_view::npos)
    {
        return false;
    }
    auto const scheme = to_lower(url.substr(0, scheme_end));
    auto const rest = url.substr(scheme_end + 3);
    if (rest.empty())
    {
        return false;
    }

    // Authority ends at the first '/', '?' or '#'.
    auto const authority_end = rest.find_first_of("/?#");
    auto const authority = authority_end == std::string_view::npos ? rest : rest.substr(0, authority_end);
    if (authority.empty())
    {
        return false;
    }

    std::string_view hostport = authority;
    std::string username;
    std::string password;
    bool has_userinfo = false;
    if (auto const at = authority.rfind('@'); at != std::string_view::npos)
    {
        has_userinfo = true;
        auto const userinfo = authority.substr(0, at);
        hostport = authority.substr(at + 1);
        if (hostport.empty())
        {
            return false;
        }
        if (auto const colon = userinfo.find(':'); colon != std::string_view::npos)
        {
            username = percent_decode(userinfo.substr(0, colon));
            password = percent_decode(userinfo.substr(colon + 1));
        }
        else
        {
            username = percent_decode(userinfo);
        }
    }
    if (hostport.empty())
    {
        return false;
    }

    std::string host;
    int port = -1; // -1 = scheme default, filled in below
    if (hostport.front() == '[')
    {
        // Bracketed IPv6 literal: [::1] or [::1]:port
        auto const close = hostport.find(']');
        if (close == std::string_view::npos)
        {
            return false;
        }
        host = std::string(hostport.substr(1, close - 1));
        auto const remainder = hostport.substr(close + 1);
        if (!remainder.empty())
        {
            if (remainder.front() != ':' || !parse_port(remainder.substr(1), port))
            {
                return false;
            }
        }
    }
    else if (auto const colon = hostport.find(':'); colon != std::string_view::npos)
    {
        if (colon == hostport.rfind(':'))
        {
            // Exactly one colon: host:port (a bare port may be omitted).
            host = std::string(hostport.substr(0, colon));
            auto const port_text = hostport.substr(colon + 1);
            if (!port_text.empty() && !parse_port(port_text, port))
            {
                return false;
            }
        }
        else
        {
            // Multiple colons without brackets: a bare IPv6 literal.
            host = std::string(hostport);
        }
    }
    else
    {
        host = std::string(hostport);
    }
    if (host.empty())
    {
        return false;
    }

    int default_port = 0;
    if (scheme == "socks4" || scheme == "socks4a")
    {
        out.type = static_cast<int>(libtorrent::settings_pack::socks4);
        out.hostnames_via_proxy = false;
        default_port = 1080;
    }
    else if (scheme == "socks5" || scheme == "socks5h")
    {
        out.type = has_userinfo && !username.empty()
            ? static_cast<int>(libtorrent::settings_pack::socks5_pw)
            : static_cast<int>(libtorrent::settings_pack::socks5);
        // socks5 resolves hostnames locally; socks5h asks the proxy.
        out.hostnames_via_proxy = scheme == "socks5h";
        default_port = 1080;
    }
    else if (scheme == "http" || scheme == "https")
    {
        // libtorrent has no separate https proxy type; https is
        // treated as http and the default port is the only difference.
        out.type = has_userinfo && !username.empty()
            ? static_cast<int>(libtorrent::settings_pack::http_pw)
            : static_cast<int>(libtorrent::settings_pack::http);
        out.hostnames_via_proxy = true;
        default_port = scheme == "https" ? 443 : 80;
    }
    else
    {
        return false;
    }

    out.host = host;
    out.port = port == -1 ? default_port : port;
    out.username = std::move(username);
    out.password = std::move(password);
    return true;
}

std::string format_endpoint(std::string const& address, int port)
{
    // IPv6 literals (anything containing ':') need brackets in
    // listen_interfaces / outgoing_interfaces.
    if (address.find(':') != std::string::npos)
    {
        return "[" + address + "]:" + std::to_string(port);
    }
    return address + ":" + std::to_string(port);
}

// Alt-speed schedule, mirroring TorrentStore::alt_schedule_active:
// true when `now` (local time) is inside alt_speed_time_begin..end
// (wrapping past midnight) on a day allowed by
// alt_speed_time_day ("all", "weekdays", "weekends", or a
// comma-separated list of weekday names / 3-letter prefixes).
// False when the schedule is disabled.
bool alt_schedule_active(Settings const& settings, std::time_t now)
{
    if (!settings.alt_speed_time_enabled)
    {
        return false;
    }
    std::tm broken{};
#if defined(_WIN32)
    localtime_s(&broken, &now);
#else
    localtime_r(&now, &broken);
#endif
    std::int64_t const minutes = static_cast<std::int64_t>(broken.tm_hour) * 60 + broken.tm_min;
    bool const in_window = settings.alt_speed_time_begin <= settings.alt_speed_time_end
        ? (minutes >= settings.alt_speed_time_begin && minutes < settings.alt_speed_time_end)
        : (minutes >= settings.alt_speed_time_begin || minutes < settings.alt_speed_time_end);
    if (!in_window)
    {
        return false;
    }
    std::string day = settings.alt_speed_time_day;
    std::transform(day.begin(), day.end(), day.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (day == "all" || day.empty())
    {
        return true;
    }
    if (day == "weekdays")
    {
        return broken.tm_wday >= 1 && broken.tm_wday <= 5;
    }
    if (day == "weekends")
    {
        return broken.tm_wday == 0 || broken.tm_wday == 6;
    }
    static constexpr char const* kDays[] = {
        "sunday", "monday", "tuesday", "wednesday", "thursday", "friday", "saturday",
    };
    std::istringstream in(day);
    std::string token;
    while (std::getline(in, token, ','))
    {
        token.erase(token.begin(), std::find_if(token.begin(), token.end(),
                                                [](unsigned char c) { return !std::isspace(c); }));
        token.erase(std::find_if(token.rbegin(), token.rend(),
                                 [](unsigned char c) { return !std::isspace(c); }).base(),
                    token.end());
        if (token.size() < 3)
        {
            continue;
        }
        for (int wday = 0; wday < 7; ++wday)
        {
            std::string_view const full = kDays[wday];
            if (broken.tm_wday == wday && token == std::string(full.substr(0, token.size())))
            {
                return true;
            }
        }
    }
    return false;
}

} // namespace

std::vector<std::pair<std::string, bool>> choose_announcing_interfaces(
    std::vector<libtorrent::ip_interface> const& interfaces,
    std::vector<libtorrent::ip_route> const& routes)
{
    std::vector<std::pair<std::string, bool>> result;
    std::vector<libtorrent::address> seen;
    bool chosen_v4 = false;
    bool chosen_v6 = false;
    for (auto const& iface : interfaces)
    {
        auto const& addr = iface.interface_address;
        if (iface.state != libtorrent::if_state::up
            && iface.state != libtorrent::if_state::unknown)
        {
            continue;
        }
        if (!(iface.flags & libtorrent::if_flags::up) || !iface.preferred
            || addr.is_unspecified())
        {
            continue;
        }
        if (std::find(seen.begin(), seen.end(), addr) != seen.end())
        {
            continue;
        }
        seen.push_back(addr);

        // IPv6 additionally needs a global (2000::/3) address, not
        // just an internet route: has_internet_route() can be satisfied
        // by a host route to a global destination via a ULA socket,
        // which then fails to reach e.g. IPv4 trackers. IPv4 stays
        // route-only: private addresses like 192.168.x.x are not
        // "global" but announce fine via a default route.
        bool const suitable = !addr.is_loopback()
            && !libtorrent::aux::is_link_local(addr)
            && (addr.is_v4() || libtorrent::aux::is_global(addr))
            && libtorrent::has_internet_route(iface.name, libtorrent::family(addr), routes);
        bool const announce = suitable && (addr.is_v4() ? !chosen_v4 : !chosen_v6);
        if (announce)
        {
            if (addr.is_v4())
            {
                chosen_v4 = true;
            }
            else
            {
                chosen_v6 = true;
            }
        }
        result.emplace_back(addr.to_string(), announce);
    }
    return result;
}

bool is_wildcard_bind(const std::string& address, bool is_v6)
{
    auto const begin = static_cast<std::size_t>(
        std::distance(address.begin(), std::find_if(address.begin(), address.end(),
                                                    [](unsigned char c) { return !std::isspace(c); })));
    auto const end = static_cast<std::size_t>(
        std::distance(address.begin(), std::find_if(address.rbegin(), address.rend(),
                                                    [](unsigned char c) { return !std::isspace(c); }).base()));
    if (begin >= end)
    {
        return true;
    }
    std::string_view const trimmed(address.data() + begin, end - begin);
    return is_v6 ? trimmed == "::" : trimmed == "0.0.0.0";
}

std::string build_listen_interfaces(const Settings& settings)
{
    // 0 (OS-chosen) while peer_port_random_on_start is still set.
    // Engine picks a port from the random range first and clears
    // the flag for the pack build, keeping the picked port in
    // peer_port, so a picked port reaches here via peer_port.
    int const port = settings.peer_port_random_on_start ? 0 : static_cast<int>(settings.peer_port);
    // Any specific (non-wildcard) bind address wins for its family;
    // an empty or wildcard bind address ("0.0.0.0" / "::", upstream's
    // spelling of all interfaces) means "all interfaces" for that
    // family.
    bool const ipv4_wildcard = is_wildcard_bind(settings.bind_address_ipv4, false);
    bool const ipv6_wildcard = is_wildcard_bind(settings.bind_address_ipv6, true);
    if (!ipv4_wildcard || !ipv6_wildcard)
    {
        auto const ipv4 = ipv4_wildcard ? std::string("0.0.0.0") : settings.bind_address_ipv4;
        auto const ipv6 = ipv6_wildcard ? std::string("::") : settings.bind_address_ipv6;
        return format_endpoint(ipv4, port) + "," + format_endpoint(ipv6, port);
    }
    // Both binds empty-or-wildcard: listen on every kept interface, but let
    // only the first suitable one per family announce (the `l`
    // suffix) so trackers do not get one announce per socket.
    // Fall back to the wildcards when enumeration fails or finds
    // nothing usable -- libtorrent then expands them itself.
    {
        libtorrent::io_context ios;
        libtorrent::error_code ec;
        auto const interfaces = libtorrent::enum_net_interfaces(ios, ec);
        if (!ec && !interfaces.empty())
        {
            ec.clear();
            auto const routes = libtorrent::enum_routes(ios, ec);
            if (!ec && !routes.empty())
            {
                auto const chosen = choose_announcing_interfaces(interfaces, routes);
                if (!chosen.empty())
                {
                    std::string result;
                    for (auto const& [address, announce] : chosen)
                    {
                        if (!result.empty())
                        {
                            result += ',';
                        }
                        result += format_endpoint(address, port);
                        if (!announce)
                        {
                            result += 'l';
                        }
                    }
                    return result;
                }
            }
        }
    }
    return format_endpoint("0.0.0.0", port) + "," + format_endpoint("::", port);
}

bool should_allocate_all_files(const Settings& settings)
{
    return settings.preallocation == "full";
}

void apply_alt_speed(libtorrent::settings_pack& pack, const Settings& settings)
{
    // Schedule first: when alt_speed_time_enabled, the schedule
    // (not the manual alt_speed_enabled toggle) decides, exactly as
    // in TorrentStore::refresh_alt_speed. Using only the toggle here
    // reset a scheduled alt window to the normal limits on every
    // session-set, because Engine::apply_settings() rebuilds the pack.
    bool const alt_on = settings.alt_speed_time_enabled
        ? alt_schedule_active(settings, std::time(nullptr))
        : settings.alt_speed_enabled;
    int upload_bps = 0;
    int download_bps = 0;
    if (alt_on)
    {
        upload_bps = kibs_to_bps(settings.alt_speed_up);
        download_bps = kibs_to_bps(settings.alt_speed_down);
    }
    else
    {
        upload_bps = settings.speed_limit_up_enabled ? kibs_to_bps(settings.speed_limit_up) : 0;
        download_bps = settings.speed_limit_down_enabled ? kibs_to_bps(settings.speed_limit_down) : 0;
    }
    pack.set_int(libtorrent::settings_pack::upload_rate_limit, upload_bps);
    pack.set_int(libtorrent::settings_pack::download_rate_limit, download_bps);
}

void apply_settings_to_pack(libtorrent::settings_pack& pack, const Settings& settings)
{
    // --- listen / bind -------------------------------------------------
    // peer_port (or 0 for an OS-chosen port when random on start and
    // no port has been picked yet -- Engine clears the random flag
    // after picking, so the picked peer_port is used instead) and
    // bind_address_ipv4/ipv6, per family. listen_interfaces takes
    // effect when the pack is applied; changing it on a live session
    // re-opens the sockets.
    pack.set_str(libtorrent::settings_pack::listen_interfaces, build_listen_interfaces(settings));
    // Pin outgoing TCP connections to the same addresses. Only
    // specific (non-wildcard) binds pin anything: "0.0.0.0" / "::" are
    // upstream's spelling of "all interfaces", and pinning them made
    // libtorrent bind IPv4 peers to an IPv6 socket (and vice versa) on
    // every other attempt, which failed instantly. Empty leaves the
    // kernel route to pick the source address. Always set (empty
    // included) so un-setting both bind addresses clears a previous
    // pinning instead of leaving it.
    {
        std::string outgoing;
        for (auto const* address : { &settings.bind_address_ipv4, &settings.bind_address_ipv6 })
        {
            bool const wildcard = is_wildcard_bind(*address,
                address == &settings.bind_address_ipv6);
            if (!wildcard)
            {
                if (!outgoing.empty())
                {
                    outgoing += ',';
                }
                outgoing += *address;
            }
        }
        pack.set_str(libtorrent::settings_pack::outgoing_interfaces, outgoing);
    }

    // --- transports ------------------------------------------------------
    // utp_enabled / tcp_enabled, intersected with
    // preferred_transports (an empty list disables nothing).
    bool const want_utp = settings.utp_enabled
        && (settings.preferred_transports.empty() || contains_transport(settings.preferred_transports, "utp"));
    bool const want_tcp = settings.tcp_enabled
        && (settings.preferred_transports.empty() || contains_transport(settings.preferred_transports, "tcp"));
    pack.set_bool(libtorrent::settings_pack::enable_outgoing_utp, want_utp);
    pack.set_bool(libtorrent::settings_pack::enable_incoming_utp, want_utp);
    pack.set_bool(libtorrent::settings_pack::enable_outgoing_tcp, want_tcp);
    pack.set_bool(libtorrent::settings_pack::enable_incoming_tcp, want_tcp);
    if (int const gain = utp_gain_factor_for(settings.peer_congestion_algorithm); gain > 0)
    {
        pack.set_int(libtorrent::settings_pack::utp_gain_factor, gain);
    }

    // --- discovery / port forwarding ------------------------------------
    // port_forwarding_enabled is Transmission's combined UPnP+NAT-PMP.
    pack.set_bool(libtorrent::settings_pack::enable_dht, settings.dht_enabled);
    pack.set_bool(libtorrent::settings_pack::enable_lsd, settings.lpd_enabled);
    pack.set_bool(libtorrent::settings_pack::enable_upnp, settings.port_forwarding_enabled);
    pack.set_bool(libtorrent::settings_pack::enable_natpmp, settings.port_forwarding_enabled);

    // --- announce_ip -----------------------------------------------------
    // Only meaningful when enabled; clear it otherwise so re-applying
    // a pack does not leave a stale value behind.
    if (settings.announce_ip_enabled && !settings.announce_ip.empty())
    {
        pack.set_str(libtorrent::settings_pack::announce_ip, settings.announce_ip);
    }
    else
    {
        pack.set_str(libtorrent::settings_pack::announce_ip, std::string{});
    }

    // --- encryption --------------------------------------------------------
    // required: encrypted only. preferred: encrypted first, plain
    // fallback. tolerated / allowed: plain outgoing, encrypted
    // incoming accepted. Unknown spellings fall back to "preferred".
    if (settings.encryption == "required")
    {
        pack.set_int(libtorrent::settings_pack::out_enc_policy, static_cast<int>(libtorrent::settings_pack::pe_forced));
        pack.set_int(libtorrent::settings_pack::in_enc_policy, static_cast<int>(libtorrent::settings_pack::pe_forced));
    }
    else if (settings.encryption == "allowed")
    {
        // Plain first, encrypted fallback (both directions accepted);
        // distinct from "tolerated", which is plain-only outgoing.
        pack.set_int(libtorrent::settings_pack::out_enc_policy, static_cast<int>(libtorrent::settings_pack::pe_enabled));
        pack.set_int(libtorrent::settings_pack::in_enc_policy, static_cast<int>(libtorrent::settings_pack::pe_enabled));
    }
    else if (settings.encryption == "tolerated")
    {
        pack.set_int(libtorrent::settings_pack::out_enc_policy, static_cast<int>(libtorrent::settings_pack::pe_disabled));
        pack.set_int(libtorrent::settings_pack::in_enc_policy, static_cast<int>(libtorrent::settings_pack::pe_enabled));
    }
    else
    {
        pack.set_int(libtorrent::settings_pack::out_enc_policy, static_cast<int>(libtorrent::settings_pack::pe_enabled));
        pack.set_int(libtorrent::settings_pack::in_enc_policy, static_cast<int>(libtorrent::settings_pack::pe_enabled));
    }
    pack.set_int(libtorrent::settings_pack::allowed_enc_level, static_cast<int>(libtorrent::settings_pack::pe_both));
    pack.set_bool(libtorrent::settings_pack::announce_crypto_support, true);

    // --- peer limits -------------------------------------------------------
    // Session-wide cap only; per-torrent caps are set per torrent.
    pack.set_int(libtorrent::settings_pack::connections_limit, clamp_int(static_cast<std::int64_t>(settings.peer_limit_global)));
    pack.set_int(libtorrent::settings_pack::max_out_request_queue, clamp_int(static_cast<std::int64_t>(settings.reqq)));
    pack.set_int(libtorrent::settings_pack::max_allowed_in_request_queue, clamp_int(static_cast<std::int64_t>(settings.reqq)));
    pack.set_int(libtorrent::settings_pack::peer_dscp, clamp_int(static_cast<std::int64_t>(settings.peer_socket_diffserv)));

    // --- seed ratio ---------------------------------------------------------
    // share_ratio_limit is a percentage (200 == ratio 2.0); -1 is the
    // libtorrent convention for "no limit".
    if (settings.ratio_limit_enabled)
    {
        pack.set_int(libtorrent::settings_pack::share_ratio_limit,
            clamp_int(static_cast<std::int64_t>(std::lround(std::max(0.0, settings.seed_ratio_limit) * 100.0))));
    }
    else
    {
        pack.set_int(libtorrent::settings_pack::share_ratio_limit, -1);
    }

    // --- disk cache -----------------------------------------------------------
    // cache_size is in 16 KiB blocks, and only exists under the
    // default (ABI 1) build; newer ABIs auto-size the cache and the
    // enum is a deprecated placeholder there. 1 MiB == 64 blocks.
#if defined(TORRENT_ABI_VERSION) && (TORRENT_ABI_VERSION == 1)
    // Always set (0 included) so a lowered value clears a stale one.
    pack.set_int(libtorrent::settings_pack::cache_size,
        clamp_int(static_cast<std::int64_t>(settings.cache_size_mib) * 64));
#endif

    // --- verify pacing -----------------------------------------------------
    // sleep_per_seconds_during_verify is already in milliseconds, the
    // unit of file_checks_delay_per_block. The enum only exists under
    // the default (ABI 1) build, like cache_size above; newer ABIs use
    // a deprecated placeholder instead.
#if defined(TORRENT_ABI_VERSION) && (TORRENT_ABI_VERSION == 1)
    pack.set_int(libtorrent::settings_pack::file_checks_delay_per_block,
        clamp_int(static_cast<std::int64_t>(settings.sleep_per_seconds_during_verify)));
#endif

    // --- log verbosity ---------------------------------------------------
    // No clamp: the full 32-bit mask (trace == all bits) must survive;
    // clamp_int would cut 0xFFFFFFFF down to INT_MAX.
    pack.set_int(libtorrent::settings_pack::alert_mask,
                 static_cast<int>(alert_mask_for_message_level(settings.message_level)));

    // --- sequential download ---------------------------------------------------
    // Approximation only: auto_sequential downloads sequentially
    // only for torrents with very high piece availability. The
    // authoritative per-torrent flag is torrent_flags::sequential_download.
    pack.set_bool(libtorrent::settings_pack::auto_sequential, settings.sequential_download);

    // --- proxy ------------------------------------------------------------------
    if (settings.proxy_url.has_value() && !settings.proxy_url->empty())
    {
        ParsedProxy parsed;
        if (parse_proxy_url(*settings.proxy_url, parsed))
        {
            pack.set_str(libtorrent::settings_pack::proxy_hostname, parsed.host);
            pack.set_str(libtorrent::settings_pack::proxy_username, parsed.username);
            pack.set_str(libtorrent::settings_pack::proxy_password, parsed.password);
            pack.set_int(libtorrent::settings_pack::proxy_type, parsed.type);
            pack.set_int(libtorrent::settings_pack::proxy_port, parsed.port);
            pack.set_bool(libtorrent::settings_pack::proxy_hostnames, parsed.hostnames_via_proxy);
            pack.set_bool(libtorrent::settings_pack::proxy_peer_connections, true);
            pack.set_bool(libtorrent::settings_pack::proxy_tracker_connections, true);
        }
        else
        {
            // Malformed URL: fall through to "no proxy" below rather
            // than leaving a previous proxy in place.
            pack.set_int(libtorrent::settings_pack::proxy_type, static_cast<int>(libtorrent::settings_pack::none));
            pack.set_int(libtorrent::settings_pack::proxy_port, 0);
            pack.set_str(libtorrent::settings_pack::proxy_hostname, std::string{});
            pack.set_str(libtorrent::settings_pack::proxy_username, std::string{});
            pack.set_str(libtorrent::settings_pack::proxy_password, std::string{});
            pack.set_bool(libtorrent::settings_pack::proxy_hostnames, false);
            pack.set_bool(libtorrent::settings_pack::proxy_peer_connections, false);
            pack.set_bool(libtorrent::settings_pack::proxy_tracker_connections, false);
        }
    }
    else
    {
        pack.set_int(libtorrent::settings_pack::proxy_type, static_cast<int>(libtorrent::settings_pack::none));
        pack.set_int(libtorrent::settings_pack::proxy_port, 0);
        pack.set_str(libtorrent::settings_pack::proxy_hostname, std::string{});
        pack.set_str(libtorrent::settings_pack::proxy_username, std::string{});
        pack.set_str(libtorrent::settings_pack::proxy_password, std::string{});
        pack.set_bool(libtorrent::settings_pack::proxy_hostnames, false);
        pack.set_bool(libtorrent::settings_pack::proxy_peer_connections, false);
        pack.set_bool(libtorrent::settings_pack::proxy_tracker_connections, false);
    }

    // --- rate limits (normal or alt, per apply_alt_speed) ----------------------
    apply_alt_speed(pack, settings);
}

libtorrent::settings_pack make_settings_pack(const Settings& settings)
{
    libtorrent::settings_pack pack;
    apply_settings_to_pack(pack, settings);
    return pack;
}
