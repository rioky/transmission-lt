#include <cassert>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "engine.hpp"
#include "rpc_server.hpp"
#include "settings.hpp"
#include "torrent_store.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>
#endif

namespace
{

Settings quiet_settings()
{
    Settings s;
    s.dht_enabled = false;
    s.lpd_enabled = false;
    s.port_forwarding_enabled = false;
    s.peer_port_random_on_start = true;
    // Loopback only for the peer listener too (see engine_test).
    s.bind_address_ipv4 = "127.0.0.1";
    s.bind_address_ipv6 = "::1";
    s.rpc_port = 0; // ephemeral: the test reads actual_port()
    s.rpc_bind_address = "127.0.0.1";
    s.download_dir = std::filesystem::temp_directory_path() / "transmission-lt-rpc-test";
    return s;
}

struct RawResponse
{
    int status = 0;
    std::map<std::string, std::string> headers; // lower-case keys
    std::string body;
};

RawResponse http_post(int port, std::string const& session_id, nlohmann::json const& payload)
{
    std::string body = payload.dump();
    std::string request = "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    if (!session_id.empty())
    {
        request += "X-Transmission-Session-Id: " + session_id + "\r\n";
    }
    request += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size())
               + "\r\nConnection: close\r\n\r\n" + body;

#if defined(_WIN32)
    // Winsock is initialised once in main() (the server and the
    // libtorrent session keep it alive too).
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(sock != INVALID_SOCKET);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<unsigned short>(port));
    // Not inside assert(): NDEBUG drops it and the address would
    // stay 0.0.0.0, making every connect fail with 10049.
    int const pton_rc = inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    assert(pton_rc == 1);
    int timeout_ms = 5000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&timeout_ms), sizeof(timeout_ms));
    // Real statements, not inside assert(): NDEBUG drops them.
    auto const conn_rc = ::connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    assert(conn_rc == 0);
    auto const send_rc = ::send(sock, request.data(), static_cast<int>(request.size()), 0);
    assert(send_rc > 0);
    std::string raw;
    char buf[4096];
    int n = 0;
    while ((n = recv(sock, buf, sizeof(buf), 0)) > 0)
    {
        raw.append(buf, static_cast<std::size_t>(n));
    }
    closesocket(sock);
#else
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<unsigned short>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    // Real statements, not inside assert(): NDEBUG drops them.
    auto const conn_rc = connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    assert(conn_rc == 0);
    auto const send_rc = send(sock, request.data(), request.size(), 0);
    assert(send_rc > 0);
    std::string raw;
    char buf[4096];
    ssize_t n = 0;
    while ((n = recv(sock, buf, sizeof(buf), 0)) > 0)
    {
        raw.append(buf, static_cast<std::size_t>(n));
    }
    close(sock);
#endif

    auto const head_end = raw.find("\r\n\r\n");
    assert(head_end != std::string::npos);
    RawResponse out;
    auto const head = raw.substr(0, head_end);
    auto const first_line_end = head.find("\r\n");
    assert(first_line_end != std::string::npos);
    // "HTTP/1.1 409 Conflict"
    auto const status_pos = head.find(' ', first_line_end == std::string::npos ? 0 : 0);
    assert(status_pos != std::string::npos);
    out.status = std::stoi(head.substr(status_pos + 1, 3));
    std::size_t pos = first_line_end + 2;
    while (pos < head.size())
    {
        auto const eol = head.find("\r\n", pos);
        auto const line = head.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        auto const colon = line.find(':');
        if (colon != std::string::npos)
        {
            std::string key = line.substr(0, colon);
            for (auto& ch : key) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            std::string value = line.substr(colon + 1);
            while (!value.empty() && value.front() == ' ') value.erase(value.begin());
            out.headers[key] = value;
        }
        if (eol == std::string::npos) break;
        pos = eol + 2;
    }
    out.body = raw.substr(head_end + 4);
    return out;
}

void test_rpc_round_trip()
{
    auto const config_dir = std::filesystem::temp_directory_path() / "transmission-lt-rpc-cfg";
    std::filesystem::remove_all(config_dir);
    std::filesystem::remove_all(std::filesystem::temp_directory_path() / "transmission-lt-rpc-test");

    Settings settings = quiet_settings();
    Engine engine(settings);
    TorrentStore store(engine, settings);
    RpcServer server(engine, store, settings, config_dir);

    engine.start();
    server.start();
    assert(server.running());
    int const port = server.actual_port();
    assert(port > 0);

    // 1. No session id yet -> 409 + id header.
    auto resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
    assert(resp.status == 409);
    auto const id_it = resp.headers.find("x-transmission-session-id");
    assert(id_it != resp.headers.end());
    auto const session_id = id_it->second;
    assert(!session_id.empty());

    // 2. session-get with the id.
    resp = http_post(port, session_id, {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
    assert(resp.status == 200);
    auto doc = nlohmann::json::parse(resp.body);
    assert(doc["result"] == "success");
    assert(doc["arguments"]["rpc-version"] == 19);
    assert(doc["arguments"]["active-torrent-count"] == 0);

    // 3. Add a magnet, then read it back.
    auto const magnet = "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567"
                        "&dn=Test+Release&tr=udp%3A%2F%2Ftracker.example%3A1337%2Fannounce";
    resp = http_post(port, session_id, {{"method", "torrent-add"},
                                        {"arguments", {{"magnet-link", magnet}, {"paused", true}}}});
    assert(resp.status == 200);
    doc = nlohmann::json::parse(resp.body);
    assert(doc["arguments"]["torrent-added"] == true);

    resp = http_post(port, session_id, {{"method", "torrent-get"},
                                        {"arguments", {{"ids", "all"}, {"fields", nlohmann::json::array({"id", "name", "infoHash", "status"})}}}});
    assert(resp.status == 200);
    doc = nlohmann::json::parse(resp.body);
    assert(doc["arguments"]["torrents"].is_array());
    assert(doc["arguments"]["torrents"].size() == 1);
    assert(doc["arguments"]["torrents"][0]["id"] == 1);
    assert(doc["arguments"]["torrents"][0]["name"] == "Test Release");
    assert(doc["arguments"]["torrents"][0]["infoHash"] == "0123456789ABCDEF0123456789ABCDEF01234567");
    assert(doc["arguments"]["torrents"][0]["status"] == 0); // paused

    // 4. Remove it.
    resp = http_post(port, session_id, {{"method", "torrent-remove"},
                                        {"arguments", {{"ids", nlohmann::json::array({1})}}}});
    assert(resp.status == 200);
    resp = http_post(port, session_id, {{"method", "torrent-get"},
                                        {"arguments", {{"ids", "all"}, {"fields", nlohmann::json::array({"id"})}}}});
    doc = nlohmann::json::parse(resp.body);
    assert(doc["arguments"]["torrents"].empty());

    server.stop();
    engine.stop();
    std::filesystem::remove_all(config_dir);
    std::filesystem::remove_all(std::filesystem::temp_directory_path() / "transmission-lt-rpc-test");
    std::cout << "rpc round-trip OK\n";
}

} // namespace

int main()
{
#if defined(_WIN32)
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        std::cerr << "WSAStartup failed\n";
        return 1;
    }
#endif
    test_rpc_round_trip();
#if defined(_WIN32)
    WSACleanup();
#endif
    std::cout << "all rpc_server tests passed\n";
    return 0;
}
