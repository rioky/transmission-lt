#include "rpc_server.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <limits>
#include <optional>
#include <random>
#include <set>
#include <unordered_map>
#include <utility>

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

bool get_bool_arg(nlohmann::json const& args, std::string const& key, bool fallback)
{
    if (auto const* value = arg_find(args, key); value != nullptr && value->is_boolean())
    {
        return value->get<bool>();
    }
    return fallback;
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
void apply_session_set(Settings& settings, nlohmann::json const& args)
{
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
    take_uint(args, "cache-size-mib", settings.cache_size_mib);
    take_uint(args, "cache-size-mb", settings.cache_size_mib); // GUI spelling alias
    take_uint(args, "download-queue-size", settings.download_queue_size);
    take_uint(args, "peer-limit-global", settings.peer_limit_global);
    take_uint(args, "peer-limit-per-torrent", settings.peer_limit_per_torrent);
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
        // sha1_hash::to_string() is the lowercase hex form.
        if (meta.has_info_hash && lowercased(meta.info_hash.to_string()) == wanted)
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
// "recently-active" is approximated as "all": this build keeps no
// recently-removed list yet. Unresolvable elements are skipped and
// duplicates are dropped.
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

// Best-effort port probe: a UDP socket bound to 0.0.0.0 (the peer
// port when bindable, otherwise an ephemeral port since the daemon
// usually holds peer_port itself), connected to 8.8.8.8:53, one
// byte sent, true if any reply arrives within 1 second. This is an
// outbound-reachability approximation, not a real NAT / router
// port-mapping check like upstream's echo service.
bool test_port(std::uint16_t peer_port)
{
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

    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET)
    {
        return false;
    }
    struct SocketGuard
    {
        SOCKET sock;
        ~SocketGuard() { closesocket(sock); }
    } socket_guard{sock};

    timeval timeout{1, 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout),
               sizeof(timeout));

    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(peer_port);
    if (peer_port != 0 && bind(sock, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr))
            == SOCKET_ERROR)
    {
        bind_addr.sin_port = 0; // peer_port held by the session: use ephemeral
        if (bind(sock, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) == SOCKET_ERROR)
        {
            return false;
        }
    }

    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(53);
    dest.sin_addr.s_addr = inet_addr("8.8.8.8");
    if (connect(sock, reinterpret_cast<sockaddr*>(&dest), sizeof(dest)) != 0)
    {
        return false;
    }
    if (send(sock, " ", 1, 0) != 1)
    {
        return false;
    }
    char buffer[64];
    return recv(sock, buffer, sizeof(buffer), 0) > 0;
#else
    int sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0)
    {
        return false;
    }
    struct SocketGuard
    {
        int sock;
        ~SocketGuard() { ::close(sock); }
    } socket_guard{sock};

    timeval timeout{1, 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(peer_port);
    if (peer_port != 0 && ::bind(sock, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) < 0)
    {
        bind_addr.sin_port = 0; // peer_port held by the session: use ephemeral
        if (::bind(sock, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) < 0)
        {
            return false;
        }
    }

    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(53);
    dest.sin_addr.s_addr = inet_addr("8.8.8.8");
    if (::connect(sock, reinterpret_cast<sockaddr*>(&dest), sizeof(dest)) != 0)
    {
        return false;
    }
    if (::send(sock, " ", 1, 0) != 1)
    {
        return false;
    }
    char buffer[64];
    return ::recv(sock, buffer, sizeof(buffer), 0) > 0;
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
    server_ = std::make_unique<HttpServer>(
        settings_.rpc_port, settings_.rpc_bind_address,
        [this](HttpRequest const& req) { return handle(req); });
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
    // Match only the RPC path; strip any query string.
    std::string const path = req.path.substr(0, req.path.find('?'));
    if (path != settings_.rpc_url)
    {
        HttpResponse response;
        response.status = 404;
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
    // configured. rpc_password is stored as-is in this build (not
    // hashed), so it is compared verbatim.
    if (settings_.rpc_authentication_required && !settings_.rpc_username.empty())
    {
        bool ok = false;
        if (auto const auth = get_header(req, "authorization"); auth.has_value()
            && auth->size() > 6 && lowercased(auth->substr(0, 6)) == "basic ")
        {
            std::string const credentials = decode_base64_string(auth->substr(6));
            if (auto const colon = credentials.find(':'); colon != std::string::npos)
            {
                ok = credentials.substr(0, colon) == settings_.rpc_username
                    && credentials.substr(colon + 1) == settings_.rpc_password;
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
        return session_get_json(settings_, engine_.session().status(),
                                store_.metas().size());
    }

    if (normalized == "session-set")
    {
        std::uint16_t const old_port = settings_.rpc_port;
        std::string const old_bind = settings_.rpc_bind_address;
        apply_session_set(settings_, arguments);
        store_.set_settings(settings_);
        engine_.apply_settings(settings_);
        settings_.save_to_file(config_dir_);
        // The HTTP server was created from the old port/bind;
        // restart it so a new one takes effect.
        if (running() && (old_port != settings_.rpc_port || old_bind != settings_.rpc_bind_address))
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
            torrents.push_back(torrent_get_json(*handle, *found->second, fields));
        }
        return nlohmann::json{{"torrents", torrents}};
    }

    if (normalized == "torrent-add")
    {
        std::vector<std::string> const labels = get_string_vector_arg(arguments, "labels");
        bool const paused = get_bool_arg(arguments, "paused", false);
        std::optional<std::filesystem::path> download_dir;
        if (auto const dir = get_string_arg(arguments, "download-dir"); dir.has_value())
        {
            download_dir = std::filesystem::path(*dir);
        }

        // Magnet wins if both metainfo and magnet-link are present.
        std::optional<int> added;
        if (auto const magnet = get_string_arg(arguments, "magnet-link");
            magnet.has_value() && !magnet->empty())
        {
            added = store_.add_magnet(*magnet, paused, download_dir);
        }
        else if (auto const metainfo = get_string_arg(arguments, "metainfo");
                 metainfo.has_value())
        {
            std::vector<char> bytes = decode_base64(*metainfo);
            if (!bytes.empty())
            {
                added = store_.add_metainfo(bytes, paused, download_dir);
            }
        }
        else if (auto const filename = get_string_arg(arguments, "filename");
                 filename.has_value() && filename->starts_with("magnet:"))
        {
            added = store_.add_magnet(*filename, paused, download_dir);
        }
        else
        {
            return nlohmann::json{{"torrent-added", false}};
        }
        if (!added.has_value())
        {
            return nlohmann::json{{"torrent-duplicate", true}};
        }
        if (!labels.empty())
        {
            store_.set_labels(*added, labels);
        }
        return nlohmann::json{{"torrent-added", true}};
    }

    if (normalized == "torrent-start" || normalized == "torrent-start-now")
    {
        // start-now is approximated as start: this build has no
        // separate queue-bypass state in the store contract.
        store_.start(resolve_ids(arguments, store_.metas()));
        return empty_arguments();
    }

    if (normalized == "torrent-stop" || normalized == "torrent-pause")
    {
        store_.pause(resolve_ids(arguments, store_.metas()));
        return empty_arguments();
    }

    if (normalized == "torrent-remove")
    {
        bool const delete_files = get_bool_arg(arguments, "delete-files", false);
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
        for (int const id : resolve_ids(arguments, store_.metas()))
        {
            if (auto const location = get_string_arg(arguments, "location");
                location.has_value())
            {
                store_.set_download_dir(id, std::filesystem::path(*location));
            }
            if (auto const* value = arg_find(arguments, "paused");
                value != nullptr && value->is_boolean())
            {
                store_.set_paused(id, value->get<bool>());
            }
            if (auto const peer_limit = get_int_arg(arguments, "peer-limit");
                peer_limit.has_value())
            {
                store_.set_peer_limit(id, *peer_limit);
            }
            if (auto const upload_slots = get_int_arg(arguments, "upload-slots");
                upload_slots.has_value())
            {
                store_.set_upload_slots(id, *upload_slots);
            }
            // Rate limits: if any of the four keys is present, one
            // set_rate_limits call carries them all. A limit present
            // without its enabled flag implies enabled; an enabled
            // flag present without its limit keeps the limit unknown
            // (nullopt, the store keeps the current value).
            bool const any_rate = arg_find(arguments, "download-limit") != nullptr
                || arg_find(arguments, "download-limit-enabled") != nullptr
                || arg_find(arguments, "upload-limit") != nullptr
                || arg_find(arguments, "upload-limit-enabled") != nullptr;
            if (any_rate)
            {
                std::optional<int> const download_limit = get_int_arg(arguments, "download-limit");
                std::optional<int> const upload_limit = get_int_arg(arguments, "upload-limit");
                bool const download_enabled = get_bool_arg(arguments, "download-limit-enabled",
                                                           download_limit.has_value());
                bool const upload_enabled = get_bool_arg(arguments, "upload-limit-enabled",
                                                          upload_limit.has_value());
                store_.set_rate_limits(id, download_limit, download_enabled,
                                       upload_limit, upload_enabled);
            }
            if (auto const* value = arg_find(arguments, "labels");
                value != nullptr && value->is_array())
            {
                store_.set_labels(id, get_string_vector_arg(arguments, "labels"));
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
        std::int64_t available = 0;
        std::int64_t total = 0;
        std::error_code ec;
        auto const info = std::filesystem::space(path, ec);
        if (!ec)
        {
            available = static_cast<std::int64_t>(info.available);
            total = static_cast<std::int64_t>(info.capacity);
        }
        return nlohmann::json{
            {"path", path.string()},
            {"size-bytes", available},
            {"total-size", total},
        };
    }

    if (normalized == "port-test")
    {
        return nlohmann::json{{"port-is-open", test_port(settings_.peer_port)}};
    }

    if (normalized == "blocklist-size" || normalized == "blocklist-update")
    {
        // Placeholder: no blocklist loading yet.
        return nlohmann::json{
            {"total-size", 0},
            {"last-updated-time", 0},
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
        // current / cumulative counters are own-state in upstream;
        // this build reports zeros (documented approximation).
        nlohmann::json const zero_stats = {
            {"uploaded_bytes", 0},
            {"downloaded_bytes", 0},
            {"files_added", 0},
            {"seconds_active", 0},
            {"session_count", 0},
        };
        return nlohmann::json{
            {"active_torrent_count", active},
            {"paused_torrent_count", paused_count},
            {"torrent_count", static_cast<std::int64_t>(store_.metas().size())},
            {"download_speed", status.download_rate},
            {"upload_speed", status.upload_rate},
            {"current_stats", zero_stats},
            {"cumulative_stats", zero_stats},
        };
    }

    if (normalized == "group-get")
    {
        // No bandwidth groups in this build.
        return nlohmann::json{{"group", nlohmann::json::array()}};
    }

    if (normalized == "group-set" || normalized == "session-close"
        || normalized == "torrent-reannounce" || normalized == "torrent-rename-path"
        || normalized == "queue-move-top" || normalized == "queue-move-up"
        || normalized == "queue-move-down" || normalized == "queue-move-bottom")
    {
        // No-op placeholders: queue order, groups, reannounce and
        // rename have no store support yet; session-close leaves
        // shutdown to the main loop.
        return empty_arguments();
    }

    // Unknown method: success with empty arguments, as upstream.
    return empty_arguments();
}
