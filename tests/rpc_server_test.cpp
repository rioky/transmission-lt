#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include <libtorrent/address.hpp>
#include <libtorrent/create_torrent.hpp>
#include <libtorrent/error_code.hpp>
#include <libtorrent/file_storage.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/settings_pack.hpp>
#include <libtorrent/torrent_flags.hpp>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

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
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netdb.h>
#include <sys/time.h>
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

RawResponse http_post(int port, std::string const& session_id, nlohmann::json const& payload,
                      std::string const& authorization = "")
{
    std::string body = payload.dump();
    std::string request = "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    if (!session_id.empty())
    {
        request += "X-Transmission-Session-Id: " + session_id + "\r\n";
    }
    if (!authorization.empty())
    {
        request += "Authorization: " + authorization + "\r\n";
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
    // stay 0.0.0.0, making every connect fail with 10049.
    int const pton_rc = inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    assert(pton_rc == 1);
    int timeout_ms = 5000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&timeout_ms), sizeof(timeout_ms));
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

// --- M3 helpers -----------------------------------------------------------

nlohmann::json rpc_call(int port, std::string const& session_id,
                        std::string const& method, nlohmann::json const& arguments)
{
    auto resp = http_post(port, session_id, {{"method", method}, {"arguments", arguments}});
    assert(resp.status == 200);
    auto doc = nlohmann::json::parse(resp.body);
    assert(doc["result"] == "success");
    return doc["arguments"];
}

nlohmann::json get_torrent(int port, std::string const& session_id, int id,
                           std::vector<std::string> const& fields)
{
    auto args = rpc_call(port, session_id, "torrent-get",
                         {{"ids", nlohmann::json::array({id})},
                          {"fields", nlohmann::json(fields)}});
    assert(args["torrents"].is_array());
    assert(args["torrents"].size() == 1);
    return args["torrents"][0];
}

nlohmann::json get_all_torrents(int port, std::string const& session_id,
                                std::vector<std::string> const& fields)
{
    auto args = rpc_call(port, session_id, "torrent-get",
                         {{"ids", "all"}, {"fields", nlohmann::json(fields)}});
    assert(args["torrents"].is_array());
    return args["torrents"];
}

nlohmann::json find_torrent_by_name(nlohmann::json const& torrents, std::string const& name)
{
    for (auto const& torrent : torrents)
    {
        if (torrent.value("name", std::string{}) == name)
        {
            return torrent;
        }
    }
    std::cerr << "torrent not found: " << name << "\n";
    std::exit(1);
}

std::string encode_base64(std::string_view bytes)
{
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < bytes.size(); i += 3)
    {
        int const remaining = static_cast<int>(std::min<std::size_t>(3, bytes.size() - i));
        std::uint32_t const triple = (static_cast<std::uint32_t>(
                                          static_cast<unsigned char>(bytes[i])) << 16)
            | (remaining > 1 ? static_cast<std::uint32_t>(
                                   static_cast<unsigned char>(bytes[i + 1])) << 8
                             : 0)
            | (remaining > 2 ? static_cast<std::uint32_t>(
                                   static_cast<unsigned char>(bytes[i + 2]))
                             : 0);
        out.push_back(alphabet[(triple >> 18) & 0x3f]);
        out.push_back(alphabet[(triple >> 12) & 0x3f]);
        out.push_back(remaining > 1 ? alphabet[(triple >> 6) & 0x3f] : '=');
        out.push_back(remaining > 2 ? alphabet[triple & 0x3f] : '=');
    }
    return out;
}

std::vector<char> make_two_file_metainfo()
{
    auto const source_dir = std::filesystem::temp_directory_path() / "m3-source";
    std::filesystem::remove_all(source_dir);
    std::filesystem::create_directories(source_dir);
    for (auto const& [name, size] : {std::pair<std::string, std::size_t>{"file1.bin", 20000},
                                     std::pair<std::string, std::size_t>{"file2.bin", 30000}})
    {
        std::ofstream out(source_dir / name, std::ios::binary);
        assert(out);
        std::string data(size, '\0');
        for (std::size_t i = 0; i < data.size(); ++i)
        {
            data[i] = static_cast<char>('A' + (i % 26));
        }
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    libtorrent::file_storage fs;
    libtorrent::add_files(fs, source_dir.string(), libtorrent::create_torrent::v1_only);
    assert(fs.num_files() == 2);
    libtorrent::create_torrent torrent(fs, 16384, libtorrent::create_torrent::v1_only);
    torrent.add_tracker("udp://tracker.example:1337/announce", 0);
    torrent.add_tracker("http://backup.example/announce", 1);
    torrent.set_creator("transmission-lt test");
    libtorrent::error_code ec;
    libtorrent::set_piece_hashes(torrent, std::filesystem::temp_directory_path().string(), ec);
    assert(!ec);
    auto buf = torrent.generate_buf();
    assert(!buf.empty());
    std::filesystem::remove_all(source_dir);
    return buf;
}

int add_magnet_paused(int port, std::string const& session_id, std::string const& hash_hex,
                      std::string const& display_name)
{
    // display_name uses '+' for spaces in the magnet dn=; the
    // decoded torrent name uses real spaces.
    std::string const decoded_name = [&] {
        std::string out;
        for (char c : display_name)
        {
            out.push_back(c == '+' ? ' ' : c);
        }
        return out;
    }();
    auto const magnet = "magnet:?xt=urn:btih:" + hash_hex + "&dn=" + display_name
                        + "&tr=udp%3A%2F%2Ftracker.example%3A1337%2Fannounce";
    auto args = rpc_call(port, session_id, "torrent-add",
                         {{"magnet-link", magnet}, {"paused", true}});
    assert(args["torrent-added"].is_object());
    assert(args["torrent-added"]["id"].get<int>() > 0);
    // hashString is upper-case hex from libtorrent; compare loosely.
    auto const lower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    };
    assert(lower(args["torrent-added"]["hashString"].get<std::string>()) == lower(hash_hex));
    assert(args["torrent-added"]["name"].get<std::string>() == decoded_name);
    auto const torrents = get_all_torrents(port, session_id, {"id", "name"});
    auto const found = find_torrent_by_name(torrents, decoded_name);
    return found["id"].get<int>();
}

void test_is_local_only_address()
{
    auto check = [](char const* ip, bool expected) {
        libtorrent::error_code ec;
        auto const addr = libtorrent::make_address(ip, ec);
        assert(!ec);
        assert(is_local_only_address(addr) == expected);
    };
    // Loopback, link-local (v4 + v6) and 172.16.0.0/12 are local-only.
    check("127.0.0.1", true);
    check("::1", true);
    check("169.254.1.2", true);
    check("fe80::1", true);
    check("172.17.0.1", true);
    check("172.16.0.1", true);
    check("172.31.255.254", true);
    // Just outside 172.16.0.0/12, unspecified, and ordinary
    // LAN / public addresses are real outcomes.
    check("172.15.255.255", false);
    check("172.32.0.1", false);
    check("0.0.0.0", false);
    check("::", false);
    check("192.168.1.10", false);
    check("10.0.0.1", false);
    check("8.8.8.8", false);
    check("2001:4860:4860::8888", false);
    std::cout << "is_local_only_address OK\n";
}

void test_announce_aggregation()
{
    // Error then reply: the error only pends; the reply supersedes it.
    {
        TrackerTimes t;
        apply_announce_error(t, 100, "Network is unreachable");
        assert(t.announce_pending_result == "Network is unreachable");
        assert(t.announce_pending_time == 100);
        assert(t.announce_last == 0);
        assert(!t.announce_succeeded);
        assert(t.announce_result.empty());

        apply_announce_reply(t, 200, 19);
        assert(t.announce_result == "Success");
        assert(t.announce_succeeded);
        assert(t.announce_peer_count == 19);
        assert(t.announce_pending_result.empty());
        assert(t.announce_pending_time == 0);
        assert(t.announce_last == 200);
    }
    // Error then next round: the start flushes the pending error,
    // keeping its time as announce_last while starting a new round.
    {
        TrackerTimes t;
        apply_announce_error(t, 100, "boom");
        apply_announce_start(t, 300);
        assert(t.announce_result == "boom");
        assert(!t.announce_succeeded);
        assert(t.announce_last == 100);
        assert(t.announce_start == 300);
        assert(t.announce_pending_result.empty());
        assert(t.announce_pending_time == 0);
    }
    // Empty error result is ignored.
    {
        TrackerTimes t;
        apply_announce_error(t, 100, "");
        assert(t.announce_pending_result.empty());
        assert(t.announce_pending_time == 0);
        assert(t.announce_last == 0);
        assert(t.announce_result.empty());
    }
    // Reply then error: the error only pends; the Success outcome
    // stands until the next announce_start flushes it.
    {
        TrackerTimes t;
        apply_announce_reply(t, 200, 5);
        assert(t.announce_result == "Success");
        assert(t.announce_succeeded);

        apply_announce_error(t, 250, "later boom");
        assert(t.announce_pending_result == "later boom");
        assert(t.announce_pending_time == 250);
        assert(t.announce_last == 200);
        assert(t.announce_succeeded);
        assert(t.announce_result == "Success");

        apply_announce_start(t, 300);
        assert(t.announce_result == "later boom");
        assert(!t.announce_succeeded);
        assert(t.announce_last == 250);
        assert(t.announce_start == 300);
        assert(t.announce_pending_result.empty());
        assert(t.announce_pending_time == 0);
    }
    // Announce start with no pending error just sets start/last.
    {
        TrackerTimes t;
        apply_announce_start(t, 400);
        assert(t.announce_start == 400);
        assert(t.announce_last == 400);
        assert(!t.announce_succeeded);
        assert(t.announce_result.empty());
        assert(t.announce_pending_result.empty());
        assert(t.announce_pending_time == 0);
    }
    std::cout << "announce_aggregation OK\n";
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
    assert(doc["arguments"]["torrent-added"].is_object());
    assert(doc["arguments"]["torrent-added"]["id"] == 1);
    assert(doc["arguments"]["torrent-added"]["hashString"]
           == "0123456789ABCDEF0123456789ABCDEF01234567");
    assert(doc["arguments"]["torrent-added"]["name"] == "Test Release");

    // Same magnet again -> torrent-duplicate with the same id.
    resp = http_post(port, session_id, {{"method", "torrent-add"},
                                        {"arguments", {{"magnet-link", magnet}, {"paused", true}}}});
    assert(resp.status == 200);
    doc = nlohmann::json::parse(resp.body);
    assert(doc["arguments"]["torrent-duplicate"].is_object());
    assert(doc["arguments"]["torrent-duplicate"]["id"] == 1);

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

void test_m3()
{
    auto const config_dir = std::filesystem::temp_directory_path() / "transmission-lt-m3-cfg";
    auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m3-test";
    std::filesystem::remove_all(config_dir);
    std::filesystem::remove_all(download_dir);
    Settings settings = quiet_settings();
    settings.download_dir = download_dir;
    Engine engine(settings);
    TorrentStore store(engine, settings);
    RpcServer server(engine, store, settings, config_dir);
    engine.start();
    server.start();
    assert(server.running());
    int const port = server.actual_port();
    assert(port > 0);
    auto const session_id = [&] {
        auto resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
        assert(resp.status == 409);
        return resp.headers.at("x-transmission-session-id");
    }();

    // --- magnet: nested fields exist, trackers from tr= --------------
    int const magnet_id = add_magnet_paused(
        port, session_id, "1111111111111111111111111111111111111111", "M3+Magnet");
    auto torrent = get_torrent(port, session_id, magnet_id,
                               {"peers", "trackers", "tracker_stats", "tracker_list", "files",
                                "file_stats", "priorities", "wanted", "bytes_completed",
                                "file_count", "peers_from"});
    assert(torrent["peers"].is_array());
    assert(torrent["files"].is_array());
    assert(torrent["file_stats"].is_array());
    assert(torrent["priorities"].is_array());
    assert(torrent["wanted"].is_array());
    assert(torrent["bytes_completed"].is_array());
    assert(torrent["trackers"].is_array());
    assert(!torrent["trackers"].empty());
    assert(torrent["trackers"][0]["announce"] == "udp://tracker.example:1337/announce");
    assert(torrent["trackers"][0].contains("id"));
    assert(torrent["trackers"][0].contains("tier"));
    assert(torrent["trackers"][0].contains("scrape"));
    assert(torrent["trackers"][0].contains("sitename"));
    assert(torrent["tracker_stats"].is_array());
    assert(!torrent["tracker_stats"].empty());
    assert(torrent["tracker_stats"][0]["announce"] == "udp://tracker.example:1337/announce");
    assert(torrent["tracker_stats"][0].contains("announce_state"));
    assert(torrent["tracker_stats"][0].contains("next_announce_time"));
    assert(torrent["tracker_stats"][0].contains("seeder_count"));
    // Legacy upstream spellings (lastAnnounce*/lastScrape*) must be
    // present alongside announce_last_* / scrape_last_*.
    assert(torrent["tracker_stats"][0].contains("lastAnnounceSucceeded"));
    assert(torrent["tracker_stats"][0].contains("lastAnnounceTime"));
    assert(torrent["tracker_stats"][0].contains("lastScrapeSucceeded"));
    assert(torrent["tracker_list"].is_string());
    assert(torrent["tracker_list"].get<std::string>().find("udp://tracker.example:1337/announce")
           != std::string::npos);
    assert(torrent["peers_from"].is_object());
    assert(torrent["peers_from"].contains("from_tracker"));

    // --- real metainfo: files / priorities / torrent-set round trip --
    auto const metainfo = make_two_file_metainfo();
    std::string const encoded = encode_base64(
        std::string_view(reinterpret_cast<char const*>(metainfo.data()), metainfo.size()));
    auto added = rpc_call(port, session_id, "torrent-add",
                          {{"metainfo", encoded}, {"paused", true}});
    assert(added["torrent-added"].is_object());
    assert(added["torrent-added"]["name"] == "m3-source");
    auto const torrents = get_all_torrents(port, session_id, {"id", "name"});
    auto const found = find_torrent_by_name(torrents, "m3-source");
    int const real_id = found["id"].get<int>();

    torrent = get_torrent(port, session_id, real_id,
                          {"files", "file_stats", "priorities", "wanted", "bytes_completed",
                           "file_count", "trackers", "tracker_stats", "tracker_list"});
    assert(torrent["file_count"] == 2);
    assert(torrent["files"].is_array());
    assert(torrent["files"].size() == 2);
    // File order comes from add_files() directory iteration, which
    // is not guaranteed: match by name, not by index.
    auto const by_name = [&](std::string const& needle) {
        for (auto const& f : torrent["files"])
        {
            if (f["name"].get<std::string>().find(needle) != std::string::npos)
            {
                return &f;
            }
        }
        return static_cast<nlohmann::json const*>(nullptr);
    };
    assert(by_name("file1.bin") != nullptr);
    assert(by_name("file2.bin") != nullptr);
    assert(by_name("file1.bin")->at("length") == 20000);
    assert(by_name("file2.bin")->at("length") == 30000);
    assert(torrent["files"][0].contains("begin_piece"));
    assert(torrent["files"][0].contains("end_piece"));
    assert(torrent["files"][0]["begin_piece"] <= torrent["files"][0]["end_piece"]);
    assert(torrent["file_stats"].size() == 2);
    assert(torrent["file_stats"][0].contains("wanted"));
    assert(torrent["file_stats"][0].contains("priority"));
    assert(torrent["file_stats"][0].contains("bytes_completed"));
    assert(torrent["priorities"].is_array());
    assert(torrent["priorities"].size() == 2);
    assert(torrent["wanted"].size() == 2);
    assert(torrent["bytes_completed"].size() == 2);
    assert(torrent["trackers"].size() == 2);
    assert(torrent["tracker_stats"].size() == 2);
    assert(torrent["tracker_stats"][0]["announce"] == "udp://tracker.example:1337/announce");
    assert(torrent["tracker_stats"][1]["tier"] == 1);

    rpc_call(port, session_id, "torrent-set",
             {{"ids", nlohmann::json::array({real_id})},
              {"download-limit", 100}, {"download-limited", true},
              {"upload-limit", 200}, {"upload-limited", true},
              {"peer-limit", 7}, {"bandwidth_priority", 1},
              {"honors-session-limits", false},
              {"seed-ratio-limit", 3.5}, {"seed-ratio-mode", 2},
              {"seed-idle-limit", 45}, {"seed-idle-mode", 2},
              {"group", "test-group"}, {"labels", nlohmann::json::array({"m3"})},
              {"sequential-download", true}});
    torrent = get_torrent(port, session_id, real_id,
                          {"download_limit", "download_limited", "upload_limit",
                           "upload_limited", "peer_limit", "bandwidth_priority",
                           "honors_session_limits", "seed_ratio_limit",
                           "seed_ratio_mode", "seed_idle_limit", "seed_idle_mode",
                           "group", "labels", "sequential_download"});
    assert(torrent["download_limit"] == 100);
    assert(torrent["download_limited"] == true);
    assert(torrent["upload_limit"] == 200);
    assert(torrent["upload_limited"] == true);
    assert(torrent["peer_limit"] == 7);
    assert(torrent["bandwidth_priority"] == 1);
    assert(torrent["honors_session_limits"] == false);
    assert(torrent["seed_ratio_limit"] == 3.5);
    assert(torrent["seed_ratio_mode"] == 2);
    assert(torrent["seed_idle_limit"] == 45);
    assert(torrent["seed_idle_mode"] == 2);
    assert(torrent["group"] == "test-group");
    assert(torrent["labels"] == nlohmann::json::array({"m3"}));
    assert(torrent["sequential_download"] == true);
    // The GUI sends camelCase bandwidthPriority (upstream spelling).
    rpc_call(port, session_id, "torrent-set",
             {{"ids", nlohmann::json::array({real_id})},
              {"bandwidthPriority", -1}});
    torrent = get_torrent(port, session_id, real_id, {"bandwidthPriority"});
    assert(torrent["bandwidthPriority"] == -1);

    // File priorities / wanted via array forms.
    rpc_call(port, session_id, "torrent-set",
             {{"ids", nlohmann::json::array({real_id})},
              {"priority-high", nlohmann::json::array({0})},
              {"priority-low", nlohmann::json::array({1})}});
    torrent = get_torrent(port, session_id, real_id, {"priorities", "wanted"});
    assert(torrent["priorities"] == nlohmann::json::array({1, -1}));
    assert(torrent["wanted"] == nlohmann::json::array({true, true}));
    rpc_call(port, session_id, "torrent-set",
             {{"ids", nlohmann::json::array({real_id})},
              {"files-unwanted", nlohmann::json::array({1})}});
    torrent = get_torrent(port, session_id, real_id, {"priorities", "wanted", "file_stats"});
    assert(torrent["wanted"] == nlohmann::json::array({true, false}));
    assert(torrent["file_stats"][1]["wanted"] == false);
    rpc_call(port, session_id, "torrent-set",
             {{"ids", nlohmann::json::array({real_id})},
              {"files-wanted", nlohmann::json::array({1})},
              {"priority-normal", nlohmann::json::array({0})}});
    torrent = get_torrent(port, session_id, real_id, {"priorities", "wanted"});
    assert(torrent["wanted"] == nlohmann::json::array({true, true}));
    assert(torrent["priorities"][0] == 0);
    // Legacy maps.
    rpc_call(port, session_id, "torrent-set",
             {{"ids", nlohmann::json::array({real_id})},
              {"priority", nlohmann::json{{"0", 1}}},
              {"wanted", nlohmann::json{{"0", false}}}});
    torrent = get_torrent(port, session_id, real_id, {"priorities", "wanted"});
    // Priority is applied after wanted (one libtorrent value holds
    // both), so priority 1 wins and the file is wanted again.
    assert(torrent["priorities"][0] == 1);
    assert(torrent["wanted"][0] == true);

    // Trackers: tiered list, then add / replace / remove.
    rpc_call(port, session_id, "torrent-set",
             {{"ids", nlohmann::json::array({real_id})},
              {"tracker-list", "udp://tier0.example/announce\n\nhttp://tier1.example/announce\n"}});
    torrent = get_torrent(port, session_id, real_id, {"trackers", "tracker_list"});
    assert(torrent["trackers"].size() == 2);
    assert(torrent["trackers"][0]["announce"] == "udp://tier0.example/announce");
    assert(torrent["trackers"][1]["tier"] == 1);
    assert(torrent["tracker_list"].get<std::string>().find("\n\n") != std::string::npos);
    rpc_call(port, session_id, "torrent-set",
             {{"ids", nlohmann::json::array({real_id})},
              {"tracker-add", "http://added.example/announce"}});
    torrent = get_torrent(port, session_id, real_id, {"trackers"});
    bool const has_added = std::any_of(
        torrent["trackers"].begin(), torrent["trackers"].end(), [](auto const& t) {
            return t.value("announce", std::string{}) == "http://added.example/announce";
        });
    assert(has_added);
    rpc_call(port, session_id, "torrent-set",
             {{"ids", nlohmann::json::array({real_id})},
              {"tracker-remove", "http://added.example/announce"}});
    torrent = get_torrent(port, session_id, real_id, {"trackers"});
    bool const still_added = std::any_of(
        torrent["trackers"].begin(), torrent["trackers"].end(), [](auto const& t) {
            return t.value("announce", std::string{}) == "http://added.example/announce";
        });
    assert(!still_added);
    rpc_call(port, session_id, "torrent-set",
             {{"ids", nlohmann::json::array({real_id})},
              {"tracker-replace", nlohmann::json::array(
                  {"udp://tier0.example/announce", "udp://replaced.example/announce"})}});
    torrent = get_torrent(port, session_id, real_id, {"trackers"});
    bool const has_replaced = std::any_of(
        torrent["trackers"].begin(), torrent["trackers"].end(), [](auto const& t) {
            return t.value("announce", std::string{}) == "udp://replaced.example/announce";
        });
    assert(has_replaced);

    // Reannounce and rename (fire-and-forget).
    rpc_call(port, session_id, "torrent-reannounce",
             {{"ids", nlohmann::json::array({real_id})}});
    torrent = get_torrent(port, session_id, real_id, {"files"});
    assert(!torrent["files"].empty());
    auto const file_path = torrent["files"][0]["name"].get<std::string>();
    auto renamed = rpc_call(port, session_id, "torrent-rename-path",
                            {{"ids", nlohmann::json::array({real_id})},
                             {"path", file_path}, {"name", "renamed.bin"}});
    assert(renamed["id"] == real_id);
    assert(renamed["path"] == file_path);
    assert(renamed["name"] == "renamed.bin");

    // --- queues -------------------------------------------------------
    int const q1 = add_magnet_paused(port, session_id,
        "2222222222222222222222222222222222222222", "Queue+One");
    int const q2 = add_magnet_paused(port, session_id,
        "3333333333333333333333333333333333333333", "Queue+Two");
    int const q3 = add_magnet_paused(port, session_id,
        "4444444444444444444444444444444444444444", "Queue+Three");
    rpc_call(port, session_id, "torrent-start",
             {{"ids", nlohmann::json::array({q1, q2, q3})}});
    auto queue_position = [&](int id) {
        return get_torrent(port, session_id, id, {"queue_position", "status"})["queue_position"]
            .get<int>();
    };
    assert(queue_position(q1) == 0);
    assert(queue_position(q2) == 1);
    assert(queue_position(q3) == 2);
    assert(get_torrent(port, session_id, q1, {"status"})["status"] == 4);
    rpc_call(port, session_id, "queue-move-up",
             {{"ids", nlohmann::json::array({q3})}});
    assert(queue_position(q1) == 0);
    assert(queue_position(q3) == 1);
    assert(queue_position(q2) == 2);
    rpc_call(port, session_id, "queue-move-down",
             {{"ids", nlohmann::json::array({q1})}});
    assert(queue_position(q3) == 0);
    assert(queue_position(q1) == 1);
    assert(queue_position(q2) == 2);
    rpc_call(port, session_id, "queue-move-top",
             {{"ids", nlohmann::json::array({q2})}});
    assert(queue_position(q2) == 0);
    assert(queue_position(q3) == 1);
    assert(queue_position(q1) == 2);
    rpc_call(port, session_id, "queue-move-bottom",
             {{"ids", nlohmann::json::array({q2})}});
    assert(queue_position(q3) == 0);
    assert(queue_position(q1) == 1);
    assert(queue_position(q2) == 2);
    rpc_call(port, session_id, "torrent-start-now",
             {{"ids", nlohmann::json::array({q2})}});
    assert(queue_position(q2) == 0);
    assert(queue_position(q3) == 1);
    assert(queue_position(q1) == 2);
    // With a queue size of 1, only the front is active.
    rpc_call(port, session_id, "session-set",
             {{"download-queue-enabled", true}, {"download-queue-size", 1}});
    assert(get_torrent(port, session_id, q2, {"status"})["status"] == 4);
    assert(get_torrent(port, session_id, q3, {"status"})["status"] == 3);
    rpc_call(port, session_id, "session-set",
             {{"download-queue-size", 5}});
    rpc_call(port, session_id, "torrent-stop",
             {{"ids", nlohmann::json::array({q2})}});
    assert(get_torrent(port, session_id, q2, {"status"})["status"] == 0);

    // --- session-stats --------------------------------------------------
    auto stats = rpc_call(port, session_id, "session-stats", nlohmann::json::object());
    assert(stats["torrent_count"].get<std::int64_t>() >= 5);
    assert(stats["current_stats"]["files_added"].get<std::int64_t>() >= 5);
    assert(stats["current_stats"]["session_count"] == 1);
    assert(stats["current_stats"].contains("seconds_active"));
    assert(stats["cumulative_stats"]["files_added"]
           == stats["current_stats"]["files_added"]);
    // Legacy (hyphenated) and camelCase spellings alongside snake_case:
    // older clients read "current-stats", newer ones "current_stats".
    assert(stats.contains("current-stats"));
    assert(stats.contains("cumulative-stats"));
    assert(stats["current-stats"]["filesAdded"] == stats["current_stats"]["files_added"]);
    assert(stats["current-stats"]["uploadedBytes"] == stats["current_stats"]["uploaded_bytes"]);
    assert(stats.contains("active-torrent-count"));
    assert(stats.contains("torrentCount"));

    server.stop();
    engine.stop();
    std::filesystem::remove_all(config_dir);
    std::filesystem::remove_all(download_dir);
    std::cout << "m3 OK\n";
}

void test_m4()
{
    auto const resume_dir = std::filesystem::temp_directory_path() / "transmission-lt-m4-resume";
    auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m4-test";
    std::error_code ec;
    std::filesystem::remove_all(resume_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    Settings settings = quiet_settings();
    settings.download_dir = download_dir;

    // --- resume: add a paused magnet with own state, save, restore ---
    {
        Engine engine(settings);
        TorrentStore store(engine, settings, resume_dir);
        engine.start();
        auto outcome = store.add_magnet(
            "magnet:?xt=urn:btih:5555555555555555555555555555555555555555"
            "&dn=M4+Resume+Test&tr=udp%3A%2F%2Ftracker.example%3A1337%2Fannounce",
            /*paused=*/true, std::nullopt);
        assert(outcome.id.has_value() && !outcome.duplicate);
        store.set_labels(*outcome.id, {"m4", "resume"});
        store.set_seed_ratio(*outcome.id, 3.5, 2);
        store.set_group(*outcome.id, "test-group");
        store.save_resume_all();
        // A *.resume file and the sidecar must exist.
        bool have_resume = false;
        for (auto const& entry : std::filesystem::directory_iterator(resume_dir))
        {
            if (entry.path().extension() == ".resume")
            {
                have_resume = true;
            }
        }
        assert(have_resume);
        assert(std::filesystem::exists(resume_dir / "torrents.json"));
        engine.stop();
    }
    {
        Engine engine(settings);
        TorrentStore store(engine, settings, resume_dir);
        engine.start();
        store.restore_resume();
        auto const metas = store.metas();
        assert(metas.size() == 1);
        assert(metas[0].name == "M4 Resume Test");
        assert((metas[0].labels == std::vector<std::string>{"m4", "resume"}));
        assert(metas[0].seed_ratio_limit == 3.5);
        assert(metas[0].seed_ratio_mode == 2);
        assert(metas[0].group == "test-group");
        auto const found = store.handle(metas[0].id);
        assert(found.has_value());
        assert(bool(found->status().flags & libtorrent::torrent_flags::paused));
        // remove() drops the resume file too, or the next restore
        // would resurrect the torrent.
        store.remove({metas[0].id}, false);
        bool have_resume = false;
        for (auto const& entry : std::filesystem::directory_iterator(resume_dir))
        {
            if (entry.path().extension() == ".resume")
            {
                have_resume = true;
            }
        }
        assert(!have_resume);
        engine.stop();
    }

    // --- blocklist: parse a text file, count ranges ---
    {
        auto const blocklist_path = resume_dir / "blocklist.txt";
        {
            std::ofstream out(blocklist_path);
            out << "3\n10.0.0.0-10.0.0.255\n192.168.1.10-192.168.1.20\n"
                   "::1-::ffff\n";
        }
        Engine engine(settings);
        TorrentStore store(engine, settings, resume_dir);
        engine.start();
        assert(store.load_blocklist_file(blocklist_path) == 3);
        assert(store.blocklist_size() == 3);
        assert(store.blocklist_updated() > 0);
        // The session filter actually blocks 10.0.0.42.
        assert(engine.session().get_ip_filter().access(
                   libtorrent::make_address_v4("10.0.0.42")) == libtorrent::ip_filter::blocked);
        engine.stop();
    }

    // --- enforce_limits: idle seeding pauses after the limit ---
    {
        Engine engine(settings);
        TorrentStore store(engine, settings, resume_dir);
        engine.start();
        // A started (non-paused) magnet is not seeding, so the idle
        // branch is exercised via a seeding torrent only; here we
        // assert the sweep is a no-op for a downloading torrent and
        // does not pause it.
        auto outcome = store.add_magnet(
            "magnet:?xt=urn:btih:6666666666666666666666666666666666666666&dn=M4+Sweep",
            /*paused=*/false, std::nullopt);
        assert(outcome.id.has_value());
        store.set_seed_idle(*outcome.id, 1, 2); // 1 minute, per-torrent
        store.enforce_limits();
        auto const found = store.handle(*outcome.id);
        assert(found.has_value());
        assert(!bool(found->status().flags & libtorrent::torrent_flags::paused));
        engine.stop();
    }

    std::filesystem::remove_all(resume_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    std::cout << "m4 OK\n";
}

int queue_position_helper(int port, std::string const& session_id, int id);

void test_m5()
{
    auto const config_dir = std::filesystem::temp_directory_path() / "transmission-lt-m5-cfg";
    auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m5-test";
    std::error_code ec;
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    Settings settings = quiet_settings();
    settings.download_dir = download_dir;
    settings.download_queue_enabled = true;
    settings.download_queue_size = 1;
    Engine engine(settings);
    TorrentStore store(engine, settings);
    RpcServer server(engine, store, settings, config_dir);
    engine.start();
    server.start();
    assert(server.running());
    int const port = server.actual_port();
    auto const session_id = [&] {
        auto resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
        assert(resp.status == 409);
        return resp.headers.at("x-transmission-session-id");
    }();
    int const first = add_magnet_paused(port, session_id,
        "7777777777777777777777777777777777777777", "M5+First");
    int const second = add_magnet_paused(port, session_id,
        "8888888888888888888888888888888888888888", "M5+Second");
    rpc_call(port, session_id, "torrent-start",
             {{"ids", nlohmann::json::array({first, second})}});
    // Only the front torrent is active; the second is paused by the
    // queue (status 3 = download wait via the queued flag, or 0 if
    // the paused flag wins -- assert the queue position and that
    // only one handle is resumed).
    assert(queue_position_helper(port, session_id, first) == 0);
    assert(queue_position_helper(port, session_id, second) == 1);
    auto first_status = get_torrent(port, session_id, first, {"status", "isStalled"});
    auto second_status = get_torrent(port, session_id, second, {"status", "isStalled"});
    std::cout << "m5 statuses: first=" << first_status["status"]
              << " second=" << second_status["status"] << '\n';
    assert(first_status["status"] == 4);
    assert(second_status["status"] == 3); // queue wait, not stopped
    // Promote: start-now on the second makes it the active one.
    rpc_call(port, session_id, "torrent-start-now",
             {{"ids", nlohmann::json::array({second})}});
    assert(queue_position_helper(port, session_id, second) == 0);
    assert(get_torrent(port, session_id, second, {"status"})["status"] == 4);
    // Tracker times: the announce has started (announce_last_time
    // set from tracker_announce_alert) but no scrape has answered,
    // so next_scrape_time falls back to next_announce_time.
    // Poll: the alert is dispatched asynchronously.
    nlohmann::json tracker;
    for (int attempt = 0; attempt < 40; ++attempt)
    {
        tracker = get_torrent(port, session_id, first,
                              {"tracker_stats", "trackers"});
        if (tracker["tracker_stats"].is_array() && !tracker["tracker_stats"].empty()
            && tracker["tracker_stats"][0]["announce_last_time"].get<std::int64_t>() != 0)
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    assert(tracker["tracker_stats"].is_array());
    assert(!tracker["tracker_stats"].empty());
    assert(tracker["tracker_stats"][0]["announce_last_time"].get<std::int64_t>() != 0);
    assert(tracker["tracker_stats"][0]["next_scrape_time"]
           == tracker["tracker_stats"][0]["next_announce_time"]);
    server.stop();
    engine.stop();
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    std::cout << "m5 OK\n";
}

// --- M6 helpers: one-shot HTTP(S) blocklist server ------------------------

void write_self_signed_cert(std::filesystem::path const& cert_pem,
                            std::filesystem::path const& key_pem)
{
    EVP_PKEY* pkey = EVP_PKEY_Q_keygen(nullptr, nullptr, "RSA", 2048);
    assert(pkey != nullptr);
    X509* x = X509_new();
    assert(x != nullptr);
    ASN1_INTEGER_set(X509_get_serialNumber(x), 1);
    X509_gmtime_adj(X509_getm_notBefore(x), 0);
    X509_gmtime_adj(X509_getm_notAfter(x), 365 * 24 * 3600);
    assert(X509_set_pubkey(x, pkey) == 1);
    X509_NAME* name = const_cast<X509_NAME*>(X509_get_subject_name(x));
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                reinterpret_cast<unsigned char const*>("127.0.0.1"), -1, -1, 0);
    X509_set_issuer_name(x, name);
    X509_EXTENSION* san = X509V3_EXT_conf_nid(nullptr, nullptr, NID_subject_alt_name,
                                              "IP:127.0.0.1,DNS:localhost");
    assert(san != nullptr);
    assert(X509_add_ext(x, san, -1) == 1);
    X509_EXTENSION_free(san);
    assert(X509_sign(x, pkey, EVP_sha256()) > 0);
    std::FILE* cf = std::fopen(cert_pem.string().c_str(), "wb");
    assert(cf != nullptr);
    PEM_write_X509(cf, x);
    std::fclose(cf);
    std::FILE* kf = std::fopen(key_pem.string().c_str(), "wb");
    assert(kf != nullptr);
    PEM_write_PrivateKey(kf, pkey, nullptr, nullptr, 0, nullptr, nullptr);
    std::fclose(kf);
    EVP_PKEY_free(pkey);
    X509_free(x);
}

struct OneShotServer
{
    int port = 0;
    std::filesystem::path cert_pem; // set only for TLS servers
    std::unique_ptr<std::thread> thread;
    OneShotServer() = default;
    OneShotServer(OneShotServer const&) = delete;
    OneShotServer& operator=(OneShotServer const&) = delete;
    OneShotServer(OneShotServer&&) = default;
    OneShotServer& operator=(OneShotServer&&) = default;
    ~OneShotServer()
    {
        if (thread && thread->joinable())
        {
            thread->join();
        }
    }
};

OneShotServer start_blocklist_server(std::string body, bool tls,
                                     std::filesystem::path cert_dir)
{
#if defined(_WIN32)
    using sock_t = SOCKET;
    constexpr sock_t kBadSock = INVALID_SOCKET;
#else
    using sock_t = int;
    constexpr sock_t kBadSock = -1;
#endif
    sock_t listener = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(listener != kBadSock);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    assert(::listen(listener, 1) == 0);
    sockaddr_in bound{};
    socklen_t bound_len = sizeof(bound);
    assert(::getsockname(listener, reinterpret_cast<sockaddr*>(&bound), &bound_len) == 0);

    OneShotServer server;
    server.port = ntohs(bound.sin_port);
    std::filesystem::path cert_pem, key_pem;
    if (tls)
    {
        std::filesystem::create_directories(cert_dir);
        cert_pem = cert_dir / "server-cert.pem";
        key_pem = cert_dir / "server-key.pem";
        write_self_signed_cert(cert_pem, key_pem);
        server.cert_pem = cert_pem;
    }
    server.thread = std::make_unique<std::thread>([=, body = std::move(body)] {
        sock_t conn = ::accept(listener, nullptr, nullptr);
        if (conn == kBadSock)
        {
#if defined(_WIN32)
            ::closesocket(listener);
#else
            ::close(listener);
#endif
            return;
        }
        SSL* ssl = nullptr;
        SSL_CTX* ctx = nullptr;
        if (tls)
        {
            ctx = SSL_CTX_new(TLS_server_method());
            assert(ctx != nullptr);
            assert(SSL_CTX_use_certificate_file(ctx, cert_pem.string().c_str(),
                                                SSL_FILETYPE_PEM) == 1);
            assert(SSL_CTX_use_PrivateKey_file(ctx, key_pem.string().c_str(),
                                               SSL_FILETYPE_PEM) == 1);
            ssl = SSL_new(ctx);
            assert(ssl != nullptr);
            SSL_set_fd(ssl, static_cast<int>(conn));
            assert(SSL_accept(ssl) == 1);
        }
        auto const read_some = [&](char* buf, std::size_t cap) -> int {
            return ssl != nullptr ? SSL_read(ssl, buf, static_cast<int>(cap))
                                   : ::recv(conn, buf, cap, 0);
        };
        auto const write_all = [&](std::string const& data) -> bool {
            std::size_t sent_total = 0;
            while (sent_total < data.size())
            {
                int const n = ssl != nullptr
                    ? SSL_write(ssl, data.data() + sent_total,
                                static_cast<int>(data.size() - sent_total))
                    : ::send(conn, data.data() + sent_total,
                             static_cast<int>(data.size() - sent_total), 0);
                if (n <= 0)
                {
                    return false;
                }
                sent_total += static_cast<std::size_t>(n);
            }
            return true;
        };
        // Drain the request headers, then answer once.
        std::string request;
        char buf[4096];
        while (request.find("\r\n\r\n") == std::string::npos)
        {
            int const n = read_some(buf, sizeof(buf));
            if (n <= 0)
            {
                break;
            }
            request.append(buf, static_cast<std::size_t>(n));
        }
        std::string const response = "HTTP/1.0 200 OK\r\nContent-Length: "
                                     + std::to_string(body.size())
                                     + "\r\nConnection: close\r\n\r\n" + body;
        write_all(response);
        if (ssl != nullptr)
        {
            SSL_shutdown(ssl);
            SSL_free(ssl);
            SSL_CTX_free(ctx);
        }
#if defined(_WIN32)
        ::closesocket(conn);
        ::closesocket(listener);
#else
        ::close(conn);
        ::close(listener);
#endif
    });
    return server;
}

void test_m6()
{
    // --- stats base: folds across restarts via stats.json ---
    {
        auto const resume_dir = std::filesystem::temp_directory_path() / "transmission-lt-m6-resume";
        auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m6-test";
        std::error_code ec;
        std::filesystem::remove_all(resume_dir, ec);
        std::filesystem::remove_all(download_dir, ec);
        Settings settings = quiet_settings();
        settings.download_dir = download_dir;
        {
            Engine engine(settings);
            TorrentStore store(engine, settings, resume_dir);
            engine.start();
            auto const outcome = store.add_magnet(
                "magnet:?xt=urn:btih:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                "&dn=M6+Stats",
                /*paused=*/true, std::nullopt);
            assert(outcome.id.has_value());
            store.save_resume_all();
            assert(std::filesystem::exists(resume_dir / "stats.json"));
            engine.stop();
        }
        {
            Engine engine(settings);
            TorrentStore store(engine, settings, resume_dir);
            auto const base = store.stats_base();
            assert(base.files_added == 1);
            assert(base.session_count == 1);
            engine.start();
            store.restore_resume();
            store.save_resume_all();
            engine.stop();
        }
        {
            Engine engine(settings);
            TorrentStore store(engine, settings, resume_dir);
            auto const base = store.stats_base();
            assert(base.session_count == 2);
            assert(base.files_added == 1); // restore does not re-count
            engine.stop();
        }
        std::filesystem::remove_all(resume_dir, ec);
        std::filesystem::remove_all(download_dir, ec);
    }

    // --- session-stats: cumulative = current + seeded base ---
    {
        auto const config_dir = std::filesystem::temp_directory_path() / "transmission-lt-m6-cfg";
        auto const resume_dir = std::filesystem::temp_directory_path() / "transmission-lt-m6-rpc-resume";
        auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m6-rpc-test";
        std::error_code ec;
        std::filesystem::remove_all(config_dir, ec);
        std::filesystem::remove_all(resume_dir, ec);
        std::filesystem::remove_all(download_dir, ec);
        std::filesystem::create_directories(resume_dir);
        {
            std::ofstream out(resume_dir / "stats.json");
            out << R"({"uploaded_bytes":1000,"downloaded_bytes":2000,"files_added":5,"seconds_active":42,"session_count":3})";
        }
        Settings settings = quiet_settings();
        settings.download_dir = download_dir;
        Engine engine(settings);
        TorrentStore store(engine, settings, resume_dir); // loads the base
        RpcServer server(engine, store, settings, config_dir);
        engine.start();
        server.start();
        assert(server.running());
        int const port = server.actual_port();
        auto const session_id = [&] {
            auto resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
            assert(resp.status == 409);
            return resp.headers.at("x-transmission-session-id");
        }();
        auto const stats = rpc_call(port, session_id, "session-stats", nlohmann::json::object());
        assert(stats["current_stats"]["session_count"] == 1);
        assert(stats["cumulative_stats"]["session_count"] == 4);
        assert(stats["cumulative_stats"]["uploaded_bytes"].get<std::int64_t>() >= 1000);
        assert(stats["cumulative_stats"]["downloaded_bytes"].get<std::int64_t>() >= 2000);
        assert(stats["cumulative_stats"]["files_added"].get<std::int64_t>() >= 5);
        assert(stats["cumulative_stats"]["seconds_active"].get<std::int64_t>() >= 42);
        server.stop();
        engine.stop();
        std::filesystem::remove_all(config_dir, ec);
        std::filesystem::remove_all(resume_dir, ec);
        std::filesystem::remove_all(download_dir, ec);
    }

    // --- blocklist over local http:// and https:// servers ---
    {
        auto const resume_dir = std::filesystem::temp_directory_path() / "transmission-lt-m6-bl-resume";
        auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m6-bl-test";
        std::error_code ec;
        std::filesystem::remove_all(resume_dir, ec);
        std::filesystem::remove_all(download_dir, ec);
        Settings settings = quiet_settings();
        settings.download_dir = download_dir;
        Engine engine(settings);
        TorrentStore store(engine, settings, resume_dir);
        engine.start();
        std::string const body = "1\n10.1.2.0-10.1.2.255\n";
        {
            OneShotServer http_server = start_blocklist_server(body, false, {});
            Settings http_settings = settings;
            http_settings.blocklist_enabled = true;
            http_settings.blocklist_url = "http://127.0.0.1:" + std::to_string(http_server.port) + "/blocklist";
            assert(store.update_blocklist(http_settings));
            assert(store.blocklist_size() == 1);
        }
        {
            OneShotServer https_server = start_blocklist_server(
                body, true, std::filesystem::temp_directory_path() / "transmission-lt-m6-cert");
            auto const fetched = store.fetch_url(
                "https://127.0.0.1:" + std::to_string(https_server.port) + "/blocklist",
                https_server.cert_pem.string());
            assert(fetched.has_value());
            assert(fetched->find("10.1.2.0-10.1.2.255") != std::string::npos);
            // Without the CA the self-signed cert does not verify.
            assert(!store.fetch_url("https://127.0.0.1:" + std::to_string(https_server.port)
                                    + "/blocklist").has_value());
        }
        engine.stop();
        std::filesystem::remove_all(resume_dir, ec);
        std::filesystem::remove_all(download_dir, ec);
    }
    std::cout << "m6 OK\n";
}

void test_m7()
{
    auto const config_dir = std::filesystem::temp_directory_path() / "transmission-lt-m7-cfg";
    auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m7-test";
    std::error_code ec;
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    Settings settings = quiet_settings();
    settings.download_dir = download_dir;
    Engine engine(settings);
    TorrentStore store(engine, settings);
    RpcServer server(engine, store, settings, config_dir);
    engine.start();
    server.start();
    assert(server.running());
    int const port = server.actual_port();
    auto const session_id = [&] {
        auto resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
        assert(resp.status == 409);
        return resp.headers.at("x-transmission-session-id");
    }();

    // JSON-RPC 2.0: result is the arguments object itself, id echoed.
    {
        auto resp = http_post(port, session_id,
            {{"jsonrpc", "2.0"}, {"method", "session-get"},
             {"params", {{"fields", nlohmann::json::array({"version", "rpc-version"})}}}, {"id", 42}});
        assert(resp.status == 200);
        auto doc = nlohmann::json::parse(resp.body);
        assert(doc["jsonrpc"] == "2.0");
        assert(doc["id"] == 42);
        assert(doc["result"].contains("version"));
        assert(doc["result"].contains("rpc-version"));
        assert(!doc["result"].contains("arguments"));
    }
    // JSON-RPC notification (no id) -> HTTP 204.
    {
        auto resp = http_post(port, session_id,
            {{"jsonrpc", "2.0"}, {"method", "session-get"}, {"params", nlohmann::json::object()}});
        assert(resp.status == 204);
    }
    // Batch: array of requests -> array of responses.
    {
        auto resp = http_post(port, session_id,
            nlohmann::json::array({
                {{"method", "session-get"}, {"arguments", nlohmann::json::object()}},
                {{"jsonrpc", "2.0"}, {"method", "session-stats"},
                 {"params", nlohmann::json::object()}, {"id", "stats"}},
            }));
        assert(resp.status == 200);
        auto doc = nlohmann::json::parse(resp.body);
        assert(doc.is_array() && doc.size() == 2);
        assert(doc[0]["result"] == "success");
        assert(doc[1]["id"] == "stats");
        assert(doc[1]["result"].contains("current_stats"));
    }
    // session-get field filter + getter-only fields.
    {
        auto resp = rpc_call(port, session_id, "session-get",
            {{"fields", nlohmann::json::array({"config-dir", "session-id", "units", "active-torrent-count"})}});
        assert(resp.contains("config-dir"));
        assert(resp["session-id"] == session_id);
        assert(resp["units"]["speed_bytes"] == 1000);
        assert(resp["units"]["size_bytes"] == 1024);
        assert(!resp.contains("version")); // filtered out
    }
    // torrent-get format:"table": header row + value rows.
    {
        int const tid = add_magnet_paused(port, session_id,
            "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", "M7+Table");
        auto resp = rpc_call(port, session_id, "torrent-get",
            {{"ids", nlohmann::json::array({tid})},
             {"fields", nlohmann::json::array({"id", "name", "status"})},
             {"format", "table"}});
        assert(resp["torrents"].is_array() && resp["torrents"].size() == 2);
        assert(resp["torrents"][0] == nlohmann::json::array({"id", "name", "status"}));
        assert(resp["torrents"][1][0] == tid);
        assert(resp["torrents"][1][1] == "M7 Table");
    }
    server.stop();
    engine.stop();
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    std::cout << "m7 OK\n";
}

void test_m8()
{
    auto const config_dir = std::filesystem::temp_directory_path() / "transmission-lt-m8-cfg";
    auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m8-test";
    std::error_code ec;
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    Settings settings = quiet_settings();
    settings.download_dir = download_dir;
    settings.default_trackers = "udp://default.example:1337/announce";
    settings.start_added_torrents = false;
    Engine engine(settings);
    TorrentStore store(engine, settings);
    RpcServer server(engine, store, settings, config_dir);
    engine.start();
    server.start();
    assert(server.running());
    int const port = server.actual_port();
    auto const session_id = [&] {
        auto resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
        assert(resp.status == 409);
        return resp.headers.at("x-transmission-session-id");
    }();

    // Default trackers are appended; start_added_torrents=false
    // pauses an add without an explicit `paused`.
    auto add = rpc_call(port, session_id, "torrent-add",
        {{"filename", "magnet:?xt=urn:btih:cccccccccccccccccccccccccccccccccccccccc&dn=M8+Default"},
         {"peer-limit", 9}, {"bandwidth-priority", 1},
         {"sequential-download-from-piece", 5}});
    int const tid = add["torrent-added"]["id"].get<int>();
    auto got = get_torrent(port, session_id, tid,
        {"status", "peerLimit", "bandwidthPriority", "sequentialDownloadFromPiece",
         "trackers", "source", "editDate", "pieces"});
    assert(got["status"] == 0);
    assert(got["peerLimit"] == 9);
    assert(got["bandwidthPriority"] == 1);
    assert(got["sequentialDownloadFromPiece"] == 5);
    assert(got["source"] == "magnet");
    assert(got["editDate"].get<std::int64_t>() > 0);
    assert(got["pieces"].is_string());
    bool has_default = false;
    for (auto const& tracker : got["trackers"])
    {
        if (tracker.value("announce", std::string{}) == "udp://default.example:1337/announce")
        {
            has_default = true;
        }
    }
    assert(has_default);

    // torrent-set queue-position moves within the queue.
    int const second = add_magnet_paused(port, session_id,
        "dddddddddddddddddddddddddddddddddddddddd", "M8+Second");
    rpc_call(port, session_id, "torrent-start",
             {{"ids", nlohmann::json::array({tid, second})}});
    assert(get_torrent(port, session_id, tid, {"queuePosition"})["queuePosition"] == 0);
    assert(get_torrent(port, session_id, second, {"queuePosition"})["queuePosition"] == 1);
    rpc_call(port, session_id, "torrent-set",
             {{"ids", nlohmann::json::array({second})}, {"queue-position", 0}});
    assert(get_torrent(port, session_id, second, {"queuePosition"})["queuePosition"] == 0);
    assert(get_torrent(port, session_id, tid, {"queuePosition"})["queuePosition"] == 1);

    server.stop();
    engine.stop();

    // script-torrent-added runs on add (async alert; poll briefly).
    {
        auto const resume_dir = std::filesystem::temp_directory_path() / "transmission-lt-m8-resume";
        std::filesystem::remove_all(resume_dir, ec);
        auto const out_file = resume_dir / "script-out.txt";
        auto const script_file = resume_dir / "added-script.bat";
        std::filesystem::create_directories(resume_dir);
        {
            std::ofstream out(script_file);
#if defined(_WIN32)
            out << "@echo %TR_TORRENT_ID% > \"" << out_file.string() << "\"\n";
#else
            out << "#!/bin/sh\necho \"$TR_TORRENT_ID\" > \"" << out_file.string() << "\"\n";
#endif
        }
        std::error_code perm_ec;
        std::filesystem::permissions(script_file,
            std::filesystem::perms::owner_all | std::filesystem::perms::group_read
                | std::filesystem::perms::others_read,
            std::filesystem::perm_options::replace, perm_ec);
        Settings script_settings = quiet_settings();
        script_settings.download_dir = download_dir;
        script_settings.script_torrent_added_enabled = true;
        script_settings.script_torrent_added_filename = script_file.string();
        Engine script_engine(script_settings);
        TorrentStore script_store(script_engine, script_settings, resume_dir);
        script_engine.start();
        auto const outcome = script_store.add_magnet(
            "magnet:?xt=urn:btih:eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee&dn=M8+Script",
            /*paused=*/true, std::nullopt);
        assert(outcome.id.has_value());
        bool ran = false;
        for (int i = 0; i < 40 && !ran; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
            ran = std::filesystem::exists(out_file);
        }
        assert(ran);
        script_engine.stop();
        std::filesystem::remove_all(resume_dir, ec);
    }
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    std::cout << "m8 OK\n";
}

void test_m9()
{
    auto const config_dir = std::filesystem::temp_directory_path() / "transmission-lt-m9-cfg";
    auto const resume_dir = std::filesystem::temp_directory_path() / "transmission-lt-m9-resume";
    auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m9-test";
    std::error_code ec;
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(resume_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    Settings settings = quiet_settings();
    settings.download_dir = download_dir;
    Engine engine(settings);
    TorrentStore store(engine, settings, resume_dir);
    RpcServer server(engine, store, settings, config_dir);
    engine.start();
    server.start();
    assert(server.running());
    int const port = server.actual_port();
    auto const session_id = [&] {
        auto resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
        assert(resp.status == 409);
        return resp.headers.at("x-transmission-session-id");
    }();

    // group-set / group-get round trip.
    rpc_call(port, session_id, "group-set",
             {{"name", "limited"}, {"speed-limit-down", 100},
              {"speed-limit-down-enabled", true}, {"speed-limit-up", 50},
              {"speed-limit-up-enabled", true}});
    auto groups = rpc_call(port, session_id, "group-get", nlohmann::json::object());
    assert(groups["group"].is_array() && groups["group"].size() == 1);
    assert(groups["group"][0]["name"] == "limited");
    assert(groups["group"][0]["speed-limit-down"] == 100);
    assert(groups["group"][0]["speed-limit-down-enabled"] == true);
    auto by_name = rpc_call(port, session_id, "group-get", {{"name", "missing"}});
    assert(by_name["group"].empty());
    server.stop();
    engine.stop();

    // Groups persist in groups.json.
    {
        Engine engine2(settings);
        TorrentStore store2(engine2, settings, resume_dir);
        assert(store2.groups({}).size() == 1);
        assert(store2.groups({"limited"}).size() == 1);
        assert(store2.groups({"limited"})[0].speed_limit_up == 50);
        engine2.stop();
    }

    // Alt-speed schedule: window 00:00-23:59 covers now, so the
    // session limit becomes the alt one; disabling the schedule
    // restores the normal limit.
    {
        Settings alt_settings = quiet_settings();
        alt_settings.download_dir = download_dir;
        alt_settings.alt_speed_time_enabled = true;
        alt_settings.alt_speed_time_begin = 0;
        alt_settings.alt_speed_time_end = 1439;
        alt_settings.alt_speed_time_day = "all";
        alt_settings.alt_speed_down = 10;
        alt_settings.speed_limit_down = 99;
        alt_settings.speed_limit_down_enabled = true;
        Engine alt_engine(alt_settings);
        TorrentStore alt_store(alt_engine, alt_settings);
        alt_engine.start();
        alt_store.refresh_alt_speed();
        assert(alt_engine.session().get_settings().get_int(
                   libtorrent::settings_pack::download_rate_limit) == 10 * 1024);
        alt_store.set_settings([&] {
            Settings s = alt_settings;
            s.alt_speed_time_enabled = false;
            return s;
        }());
        assert(alt_engine.session().get_settings().get_int(
                   libtorrent::settings_pack::download_rate_limit) == 99 * 1024);
        alt_engine.stop();
    }
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(resume_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    std::cout << "m9 OK\n";
}

void test_m16()
{
    auto const config_dir = std::filesystem::temp_directory_path() / "transmission-lt-m16-cfg";
    auto const resume_dir = std::filesystem::temp_directory_path() / "transmission-lt-m16-resume";
    auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m16-test";
    std::error_code ec;
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(resume_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    Settings settings = quiet_settings();
    settings.download_dir = download_dir;
    settings.rpc_host_whitelist_enabled = true;
    settings.rpc_host_whitelist = "10.0.0.0/8\n192.168.1.1";
    settings.rpc_authentication_required = true;
    settings.rpc_username = "user";
    settings.rpc_password = "secret";
    settings.anti_brute_force_enabled = true;
    settings.anti_brute_force_threshold = 2;
    Engine engine(settings);
    TorrentStore store(engine, settings, resume_dir);
    RpcServer server(engine, store, settings, config_dir);
    engine.start();
    server.start();
    assert(server.running());
    int const port = server.actual_port();

    // Loopback is outside the whitelist: rejected before the 409.
    auto resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
    assert(resp.status == 403);
    // Allow loopback via CIDR: the handshake runs again.
    settings.rpc_host_whitelist = "127.0.0.0/8\n::1";
    resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
    assert(resp.status == 409);
    std::string const session_id = resp.headers.at("x-transmission-session-id");

    auto const basic = [](std::string const& user_pass) {
        return "Basic " + encode_base64(user_pass);
    };
    // Two wrong passwords engage the pause; correct credentials are
    // still rejected while paused.
    for (int i = 0; i < 2; ++i)
    {
        resp = http_post(port, session_id, {{"method", "session-get"}, {"arguments", nlohmann::json::object()}},
                         basic("user:wrong"));
        assert(resp.status == 401);
    }
    resp = http_post(port, session_id, {{"method", "session-get"}, {"arguments", nlohmann::json::object()}},
                     basic("user:secret"));
    assert(resp.status == 401);

    // torrent-add by http:// URL.
    auto const metainfo = make_two_file_metainfo();
    OneShotServer file_server = start_blocklist_server(
        std::string(metainfo.data(), metainfo.size()), false, {});
    settings.anti_brute_force_enabled = false;
    settings.rpc_host_whitelist = "";
    resp = http_post(port, session_id,
                     {{"method", "torrent-add"},
                      {"arguments", {{"filename", "http://127.0.0.1:" + std::to_string(file_server.port)
                                          + "/file.torrent"},
                                     {"paused", true}}}},
                     basic("user:secret"));
    assert(resp.status == 200);
    auto const added = nlohmann::json::parse(resp.body)["arguments"];
    assert(added["torrent-added"].is_object());
    assert(added["torrent-added"]["name"] == "m3-source");

    server.stop();
    engine.stop();
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(resume_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    std::cout << "m16 OK\n";
}

void test_m17()
{
    auto const config_dir = std::filesystem::temp_directory_path() / "transmission-lt-m17-cfg";
    auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m17-test";
    std::error_code ec;
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    Settings settings = quiet_settings();
    settings.download_dir = download_dir;
    Engine engine(settings);
    TorrentStore store(engine, settings);
    RpcServer server(engine, store, settings, config_dir);
    engine.start();
    server.start();
    assert(server.running());
    int const port = server.actual_port();
    assert(port > 0);
    auto const session_id = [&] {
        auto resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
        assert(resp.status == 409);
        return resp.headers.at("x-transmission-session-id");
    }();

    // Two paused magnets; removing the first must surface its hash
    // via ids="recently-active", and only there.
    std::string const first_hash = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
    std::string const second_hash = "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB";
    int const first_id = add_magnet_paused(port, session_id, first_hash, "M17+First");
    int const second_id = add_magnet_paused(port, session_id, second_hash, "M17+Second");
    rpc_call(port, session_id, "torrent-remove",
             {{"ids", nlohmann::json::array({first_id})}});

    // Plain "all" returns the survivor and no "removed" key, and
    // must not drain the list.
    auto all = rpc_call(port, session_id, "torrent-get",
                        {{"ids", "all"},
                         {"fields", nlohmann::json::array({"id", "hashString"})}});
    assert(all["torrents"].is_array() && all["torrents"].size() == 1);
    assert(all["torrents"][0]["id"] == second_id);
    assert(!all.contains("removed"));

    auto recent = rpc_call(port, session_id, "torrent-get",
                           {{"ids", "recently-active"},
                            {"fields", nlohmann::json::array({"id", "hashString"})}});
    assert(recent["torrents"].is_array() && recent["torrents"].size() == 1);
    assert(recent["torrents"][0]["id"] == second_id);
    assert(recent["torrents"][0]["hashString"] == second_hash);
    assert(recent["removed"].is_array() && recent["removed"].size() == 1);
    assert(recent["removed"][0] == first_hash);

    // The first call drained the list: the survivor only, removed empty.
    recent = rpc_call(port, session_id, "torrent-get",
                      {{"ids", "recently-active"},
                       {"fields", nlohmann::json::array({"id", "hashString"})}});
    assert(recent["torrents"].is_array() && recent["torrents"].size() == 1);
    assert(recent["torrents"][0]["id"] == second_id);
    assert(recent["removed"].is_array() && recent["removed"].empty());

    server.stop();
    engine.stop();
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    std::cout << "m17 OK\n";
}

void test_m25()
{
    auto const config_dir = std::filesystem::temp_directory_path() / "transmission-lt-m25-cfg";
    auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m25-test";
    std::error_code ec;
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    Settings settings = quiet_settings();
    settings.download_dir = download_dir;
    Engine engine(settings);
    TorrentStore store(engine, settings);
    RpcServer server(engine, store, settings, config_dir);
    engine.start();
    server.start();
    assert(server.running());
    int const port = server.actual_port();
    assert(port > 0);
    auto const session_id = [&] {
        auto resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
        assert(resp.status == 409);
        return resp.headers.at("x-transmission-session-id");
    }();

    // session-get reports preferred-transports as a flat int array
    // and alt-speed-time-day as a TR_SCHED_* bitmask.
    auto got = rpc_call(port, session_id, "session-get",
                        {{"fields", nlohmann::json::array(
                            {"preferred-transports", "alt-speed-time-day", "seed-ratio-limit"})}});
    assert(got["preferred-transports"] == nlohmann::json::array({0, 1}));
    assert(got["alt-speed-time-day"] == 127);
    assert(got["seed-ratio-limit"] == 2.0);

    // session-set accepts camelCase / snake_case and int forms.
    rpc_call(port, session_id, "session-set",
             {{"seedRatioLimit", 2.5},
              {"alt_speed_time_day", 62},
              {"preferred_transports", nlohmann::json::array({1})}});
    got = rpc_call(port, session_id, "session-get",
                   {{"fields", nlohmann::json::array(
                       {"preferred-transports", "alt-speed-time-day", "seed-ratio-limit"})}});
    assert(got["preferred-transports"] == nlohmann::json::array({1}));
    assert(got["alt-speed-time-day"] == 62);
    assert(got["seed-ratio-limit"] == 2.5);

    server.stop();
    engine.stop();
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    std::cout << "m25 OK\n";
}

// Minimal UDP tracker (BEP 15) answering scrape requests
// (complete=3, incomplete=2, downloaded=1 per hash) and announces
// (interval 1800, no peers). Counts requests so tests can see when
// scrape_paused_torrents() actually fires, and announce_requests so
// they can see a started torrent announce successfully.
struct UdpScrapeServer
{
    std::atomic<int> requests{0};
    std::atomic<int> announce_requests{0};
    std::atomic<bool> running{false};
    std::thread thread;
    int port = 0;

    void start()
    {
        running.store(true);
        thread = std::thread([this] {
#if defined(_WIN32)
            SOCKET sock = socket(AF_INET, SOCK_DGRAM, 0);
            assert(sock != INVALID_SOCKET);
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            assert(bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
            sockaddr_in bound{};
            int bound_len = sizeof(bound);
            assert(getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &bound_len) == 0);
            port = ntohs(bound.sin_port);
            timeval tv{};
            tv.tv_usec = 100000;
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&tv), sizeof(tv));
#else
            int sock = socket(AF_INET, SOCK_DGRAM, 0);
            assert(sock >= 0);
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            assert(bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
            sockaddr_in bound{};
            socklen_t bound_len = sizeof(bound);
            assert(getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &bound_len) == 0);
            port = ntohs(bound.sin_port);
            timeval tv{};
            tv.tv_usec = 100000;
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&tv), sizeof(tv));
#endif
            while (running.load())
            {
                char buf[2048];
                sockaddr_in from{};
#if defined(_WIN32)
                int from_len = sizeof(from);
#else
                socklen_t from_len = sizeof(from);
#endif
                int const n = recvfrom(sock, buf, sizeof(buf), 0,
                                       reinterpret_cast<sockaddr*>(&from), &from_len);
                if (n <= 0)
                {
                    continue;
                }
                auto read32 = [&](std::size_t offset) -> std::uint32_t {
                    return (static_cast<std::uint32_t>(static_cast<unsigned char>(buf[offset])) << 24)
                         | (static_cast<std::uint32_t>(static_cast<unsigned char>(buf[offset + 1])) << 16)
                         | (static_cast<std::uint32_t>(static_cast<unsigned char>(buf[offset + 2])) << 8)
                         | static_cast<std::uint32_t>(static_cast<unsigned char>(buf[offset + 3]));
                };
                if (n < 16)
                {
                    continue;
                }
                auto put32 = [](std::string& reply, std::uint32_t value) {
                    reply.push_back(static_cast<char>((value >> 24) & 0xff));
                    reply.push_back(static_cast<char>((value >> 16) & 0xff));
                    reply.push_back(static_cast<char>((value >> 8) & 0xff));
                    reply.push_back(static_cast<char>(value & 0xff));
                };
                if (n == 16) // action 0, 16 bytes: connect request
                {
                    // Request layout: [connection_id 8][action 4]
                    // [transaction_id 4]. Reply layout: [action]
                    // [transaction_id][connection_id as int64].
                    std::string reply;
                    put32(reply, 0); // action
                    reply.append(buf + 12, 4); // transaction_id
                    put32(reply, 0); // connection_id high half
                    put32(reply, 0x417a2c0a); // connection_id low half
                    sendto(sock, reply.data(), static_cast<int>(reply.size()), 0,
                           reinterpret_cast<sockaddr*>(&from), from_len);
                    continue;
                }
                if (read32(8) == 1) // action 1 = announce (BEP15): no peers
                {
                    announce_requests.fetch_add(1);
                    std::string reply;
                    put32(reply, 1); // action
                    reply.append(buf + 12, 4); // transaction_id
                    put32(reply, 1800); // interval
                    put32(reply, 0); // leechers (incomplete)
                    put32(reply, 0); // seeders (complete)
                    sendto(sock, reply.data(), static_cast<int>(reply.size()), 0,
                           reinterpret_cast<sockaddr*>(&from), from_len);
                    continue;
                }
                if (read32(8) != 2) // action 2 = scrape
                {
                    continue;
                }
                requests.fetch_add(1);
                // libtorrent scrapes one hash per request (36-byte
                // packet: conn_id, action, tid, hash) -- answer with
                // a single triple. Scrape replies have no interval
                // field, and the triple order is complete,
                // downloaded, incomplete (udp_tracker_protocol.rst).
                std::string reply;
                put32(reply, 2); // action
                reply.append(buf + 12, 4); // transaction_id
                put32(reply, 3); // complete
                put32(reply, 1); // downloaded
                put32(reply, 2); // incomplete
                sendto(sock, reply.data(), static_cast<int>(reply.size()), 0,
                       reinterpret_cast<sockaddr*>(&from), from_len);
            }
#if defined(_WIN32)
            closesocket(sock);
#else
            close(sock);
#endif
        });
        for (int i = 0; i < 100 && port == 0; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        assert(port > 0);
    }

    void stop()
    {
        running.store(false);
        if (thread.joinable())
        {
            thread.join();
        }
    }
};

void test_m26()
{
    auto const config_dir = std::filesystem::temp_directory_path() / "transmission-lt-m26-cfg";
    auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m26-test";
    std::error_code ec;
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    Settings settings = quiet_settings();
    settings.download_dir = download_dir;
    UdpScrapeServer scrape_server;
    scrape_server.start();
    Engine engine(settings);
    TorrentStore store(engine, settings);
    RpcServer server(engine, store, settings, config_dir);
    engine.start();
    server.start();
    assert(server.running());
    int const port = server.actual_port();
    assert(port > 0);
    auto const session_id = [&] {
        auto resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
        assert(resp.status == 409);
        return resp.headers.at("x-transmission-session-id");
    }();

    // default_trackers are re-applied to torrents added before the
    // session-set, not only at add time.
    auto const metainfo = make_two_file_metainfo();
    auto args = rpc_call(port, session_id, "torrent-add",
                         {{"metainfo", encode_base64(std::string_view(
                              reinterpret_cast<char const*>(metainfo.data()), metainfo.size()))},
                          {"paused", true}});
    int const torrent_id = args["torrent-added"]["id"].get<int>();
    auto has_tracker = [&](std::string const& url) {
        auto const trackers = get_torrent(port, session_id, torrent_id, {"trackers"})["trackers"];
        for (auto const& tracker : trackers)
        {
            if (tracker.value("announce", std::string{}) == url)
            {
                return true;
            }
        }
        return false;
    };
    assert(has_tracker("udp://tracker.example:1337/announce"));
    assert(!has_tracker("http://default.example/announce"));
    rpc_call(port, session_id, "session-set",
             {{"default-trackers",
               "http://default.example/announce\n\nudp://tier2.example:1337/announce"}});
    assert(has_tracker("http://default.example/announce"));
    assert(has_tracker("udp://tier2.example:1337/announce"));
    assert(has_tracker("udp://tracker.example:1337/announce"));

    // scrape-paused-torrents-enabled drives paused scrapes.
    std::string const hash = "CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC";
    std::string const tracker_url = "udp://127.0.0.1:" + std::to_string(scrape_server.port) + "/announce";
    std::string const magnet = "magnet:?xt=urn:btih:" + hash + "&dn=M26+Scrape&tr=udp%3A%2F%2F127.0.0.1%3A"
        + std::to_string(scrape_server.port) + "%2Fannounce";
    args = rpc_call(port, session_id, "torrent-add",
                    {{"magnet-link", magnet}, {"paused", true}});
    int const magnet_id = args["torrent-added"]["id"].get<int>();
    auto const now = std::chrono::steady_clock::now();
    store.scrape_all_torrents(now);
    bool scraped = false;
    for (int i = 0; i < 300 && !scraped; ++i)
    {
        auto const times = store.tracker_times();
        auto const it = times.find({magnet_id, tracker_url});
        scraped = it != times.end() && it->second.scrape_last > 0
            && it->second.scrape_peer_count == 5;
        if (!scraped)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
    }
    assert(scraped);
    int const after_first = scrape_server.requests.load();
    assert(after_first >= 1);
    // Interval gate: an immediate re-drive sends nothing.
    store.scrape_all_torrents(now);
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    assert(scrape_server.requests.load() == after_first);
    // Disabled: no scrape even past the interval.
    settings.scrape_paused_torrents_enabled = false;
    store.set_settings(settings);
    store.scrape_all_torrents(now + std::chrono::hours{1});
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    assert(scrape_server.requests.load() == after_first);
    // Re-enabled and past the interval: scrapes again.
    settings.scrape_paused_torrents_enabled = true;
    store.set_settings(settings);
    store.scrape_all_torrents(now + std::chrono::hours{1});
    for (int i = 0; i < 40 && scrape_server.requests.load() <= after_first; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    assert(scrape_server.requests.load() > after_first);

    // Running torrents scrape even when scrape-paused-torrents-enabled
    // is off (the flag gates paused torrents only).
    settings.scrape_paused_torrents_enabled = false;
    store.set_settings(settings);
    std::string const running_hash = "DDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDD";
    auto const running_magnet = "magnet:?xt=urn:btih:" + running_hash
        + "&dn=M26+Running&tr=udp%3A%2F%2F127.0.0.1%3A"
        + std::to_string(scrape_server.port) + "%2Fannounce";
    args = rpc_call(port, session_id, "torrent-add",
                    {{"magnet-link", running_magnet}, {"paused", false}});
    int const running_id = args["torrent-added"]["id"].get<int>();
    auto const before_running = scrape_server.requests.load();
    store.scrape_all_torrents(now);
    bool running_scraped = false;
    for (int i = 0; i < 100 && !running_scraped; ++i)
    {
        auto const times = store.tracker_times();
        auto const it = times.find({running_id, tracker_url});
        running_scraped = it != times.end() && it->second.scrape_last > 0
            && it->second.scrape_peer_count == 5;
        if (!running_scraped)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
    }
    assert(running_scraped);
    assert(scrape_server.requests.load() > before_running);
    settings.scrape_paused_torrents_enabled = true;
    store.set_settings(settings);

    // announce_last_result comes from the alert log, not the live
    // announce_entry: starting the magnet makes the local UDP
    // tracker answer (tracker_reply_alert), so the result must be
    // "Success" -- never the per-socket "skipping tracker announce
    // (unreachable)" a skipped local socket leaves in the live entry
    // after a successful announce on another socket.
    rpc_call(port, session_id, "torrent-start",
             {{"ids", nlohmann::json::array({magnet_id})}});
    bool announced = false;
    for (int i = 0; i < 100 && !announced; ++i)
    {
        auto const times = store.tracker_times();
        auto const it = times.find({magnet_id, tracker_url});
        announced = it != times.end() && it->second.announce_succeeded
            && it->second.announce_result == "Success";
        if (!announced)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
    }
    assert(announced);
    assert(scrape_server.announce_requests.load() >= 1);
    auto const tracker = get_torrent(port, session_id, magnet_id, {"tracker_stats"});
    assert(!tracker["tracker_stats"].empty());
    auto const stats = tracker["tracker_stats"][0];
    assert(stats.value("announce", std::string{}) == tracker_url);
    assert(stats["announce_last_succeeded"] == true);
    assert(stats["announce_last_result"] == "Success");
    assert(stats["lastAnnounceResult"] == "Success");
    assert(stats["announce_last_result"].get<std::string>()
           != "skipping tracker announce (unreachable)");

    scrape_server.stop();
    server.stop();
    engine.stop();
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    std::cout << "m26 OK\n";
}

void test_m27()
{
    auto const config_dir = std::filesystem::temp_directory_path() / "transmission-lt-m27-cfg";
    auto const resume_dir = std::filesystem::temp_directory_path() / "transmission-lt-m27-resume";
    auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m27-test";
    std::error_code ec;
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(resume_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    Settings settings = quiet_settings();
    settings.download_dir = download_dir;
    Engine engine(settings);
    TorrentStore store(engine, settings, resume_dir);
    RpcServer server(engine, store, settings, config_dir);
    engine.start();
    server.start();
    assert(server.running());
    int const port = server.actual_port();
    assert(port > 0);
    auto const session_id = [&] {
        auto resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
        assert(resp.status == 409);
        return resp.headers.at("x-transmission-session-id");
    }();

    // Paused metainfo: no hash failures yet, and paused torrents are
    // never stalled, whatever the payload rates say.
    auto const metainfo = make_two_file_metainfo();
    auto added = rpc_call(port, session_id, "torrent-add",
                          {{"metainfo", encode_base64(std::string_view(
                               reinterpret_cast<char const*>(metainfo.data()), metainfo.size()))},
                           {"paused", true}});
    assert(added["torrent-added"].is_object());
    int const metainfo_id = added["torrent-added"]["id"].get<int>();
    auto torrent = get_torrent(port, session_id, metainfo_id,
                               {"corrupt_ever", "is_stalled", "error", "status", "info_hash"});
    assert(torrent["corrupt_ever"] == 0);
    assert(torrent["is_stalled"] == false);
    assert(torrent["error"] == 0);
    assert(torrent["status"] == 0);
    std::string const info_hash = torrent["info_hash"].get<std::string>();
    assert(!info_hash.empty());
    auto const meta = store.meta(metainfo_id);
    assert(meta.has_value() && meta->corrupt_ever == 0);

    // format:"table" renders the same three fields in header/row form.
    auto table_args = rpc_call(port, session_id, "torrent-get",
                               {{"ids", nlohmann::json::array({metainfo_id})},
                                {"fields", nlohmann::json::array({"corrupt_ever", "is_stalled", "error"})},
                                {"format", "table"}});
    assert(table_args["torrents"].is_array() && table_args["torrents"].size() == 2);
    assert(table_args["torrents"][0] == nlohmann::json::array({"corrupt_ever", "is_stalled", "error"}));
    assert(table_args["torrents"][1] == nlohmann::json::array({0, false, 0}));

    // A started magnet has no peers, so both payload rates are 0 and
    // it is downloading_metadata: with queue_stalled_enabled (the
    // default) it is not stalled until the idle gate elapses, and
    // disabling the gate falls back to the rates-only rule.
    int const magnet_id = add_magnet_paused(port, session_id,
        "DDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDD", "M27+Magnet");
    rpc_call(port, session_id, "torrent-start",
             {{"ids", nlohmann::json::array({magnet_id})}});
    torrent = get_torrent(port, session_id, magnet_id, {"is_stalled", "corrupt_ever", "error"});
    assert(torrent["is_stalled"] == false);
    assert(torrent["corrupt_ever"] == 0);
    assert(torrent["error"] == 0);
    rpc_call(port, session_id, "session-set", {{"queue-stalled-enabled", false}});
    torrent = get_torrent(port, session_id, magnet_id, {"is_stalled"});
    assert(torrent["is_stalled"] == true);
    rpc_call(port, session_id, "torrent-remove",
             {{"ids", nlohmann::json::array({magnet_id})}});

    // corrupt_ever is persisted in the torrents.json sidecar.
    store.save_resume_all();
    {
        std::ifstream in(resume_dir / "torrents.json");
        assert(in);
        auto saved = nlohmann::json::parse(in);
        assert(saved.is_array());
        bool found = false;
        for (auto const& entry : saved)
        {
            if (entry.value("hash", std::string{}) == info_hash)
            {
                assert(entry.value("corrupt_ever", std::int64_t{-1}) == 0);
                found = true;
            }
        }
        assert(found);
    }

    server.stop();
    engine.stop();

    // ... and restored by the next store over the same resume dir.
    {
        Engine engine2(settings);
        TorrentStore store2(engine2, settings, resume_dir);
        engine2.start();
        store2.restore_resume();
        auto const metas = store2.metas();
        assert(metas.size() == 1);
        assert(metas[0].corrupt_ever == 0);
        auto const found = store2.handle(metas[0].id);
        assert(found.has_value());
        assert(bool(found->status().flags & libtorrent::torrent_flags::paused));
        engine2.stop();
    }

    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(resume_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    std::cout << "m27 OK\n";
}

void test_m28()
{
    auto const config_dir = std::filesystem::temp_directory_path() / "transmission-lt-m28-cfg";
    auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m28-test";
    std::error_code ec;
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    Settings settings = quiet_settings();
    settings.download_dir = download_dir;
    settings.download_queue_enabled = true;
    settings.download_queue_size = 1;
    Engine engine(settings);
    TorrentStore store(engine, settings);
    RpcServer server(engine, store, settings, config_dir);
    engine.start();
    server.start();
    assert(server.running());
    int const port = server.actual_port();
    auto const session_id = [&] {
        auto resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
        assert(resp.status == 409);
        return resp.headers.at("x-transmission-session-id");
    }();
    int const first = add_magnet_paused(port, session_id,
        std::string(40, '9'), "M28+First");
    int const second = add_magnet_paused(port, session_id,
        std::string(40, 'E'), "M28+Second");
    // A paused magnet has no listen-socket endpoints yet, so there is
    // no live announce entry: announce_state stays 0 (inactive).
    // Once started, endpoints appear and the state is 1 (waiting),
    // 2 (queued) or 3 (active) -- never 0. (The old mapping returned
    // 1/2/3 for updating/verified/fails, i.e. it called an announce
    // in flight "waiting" and a failed one "error".)
    auto tracker = get_torrent(port, session_id, first, {"tracker_stats"});
    assert(tracker["tracker_stats"].is_array());
    assert(!tracker["tracker_stats"].empty());
    std::cout << "m28 paused announce_state=" << tracker["tracker_stats"][0]["announce_state"]
              << " next_announce_time=" << tracker["tracker_stats"][0]["next_announce_time"]
              << " announce_last_result=" << tracker["tracker_stats"][0]["announce_last_result"]
              << " announce_last_succeeded=" << tracker["tracker_stats"][0]["announce_last_succeeded"]
              << " has_announced=" << tracker["tracker_stats"][0]["has_announced"] << '\n';
    assert(tracker["tracker_stats"][0]["announce_state"] == 0);
    // Report status + queue_position for both torrents (asserts are
    // no-ops in the Release build, so the print is the evidence there).
    auto check_queue = [&](char const* stage, int active, int waiting) {
        auto const active_status = get_torrent(port, session_id, active, {"status"})["status"];
        auto const waiting_status = get_torrent(port, session_id, waiting, {"status"})["status"];
        std::cout << "m28 " << stage << ": active status=" << active_status
                  << " queue_position=" << queue_position_helper(port, session_id, active)
                  << " waiting status=" << waiting_status
                  << " queue_position=" << queue_position_helper(port, session_id, waiting) << '\n';
        assert(active_status == 4);
        assert(waiting_status == 3);
        assert(queue_position_helper(port, session_id, active) == 0);
        assert(queue_position_helper(port, session_id, waiting) == 1);
    };
    rpc_call(port, session_id, "torrent-start",
             {{"ids", nlohmann::json::array({first, second})}});
    // Only the front torrent is active; the second waits in the
    // download queue (status 3, queue_position 1).
    check_queue("after start", first, second);
    // The active torrent now has a live announce entry: state is
    // waiting / queued / active (1-3), timing-dependent which.
    tracker = get_torrent(port, session_id, first, {"tracker_stats"});
    assert(!tracker["tracker_stats"].empty());
    std::cout << "m28 started announce_state=" << tracker["tracker_stats"][0]["announce_state"]
              << " next_announce_time=" << tracker["tracker_stats"][0]["next_announce_time"]
              << " announce_last_result=" << tracker["tracker_stats"][0]["announce_last_result"]
              << " announce_last_succeeded=" << tracker["tracker_stats"][0]["announce_last_succeeded"] << '\n';
    auto const started_state = tracker["tracker_stats"][0]["announce_state"].get<int>();
    assert(started_state >= 1 && started_state <= 3);
    // Re-starting the queued torrent keeps its place (upstream parity):
    // it does not jump the queue.
    rpc_call(port, session_id, "torrent-start",
             {{"ids", nlohmann::json::array({second})}});
    check_queue("after re-start of queued", first, second);
    // torrent-start-now promotes the second and demotes the first.
    rpc_call(port, session_id, "torrent-start-now",
             {{"ids", nlohmann::json::array({second})}});
    check_queue("after start-now", second, first);
    server.stop();
    engine.stop();
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    std::cout << "m28 OK\n";
}

int queue_position_helper(int port, std::string const& session_id, int id)
{
    return get_torrent(port, session_id, id, {"queue_position"})["queue_position"].get<int>();
}

void test_m29()
{
    // The methods no earlier test named directly: free-space,
    // port-test, blocklist-size / blocklist-update, torrent-verify,
    // torrent-pause, torrent-set-location and session-close.
    auto const config_dir = std::filesystem::temp_directory_path() / "transmission-lt-m29-cfg";
    auto const download_dir = std::filesystem::temp_directory_path() / "transmission-lt-m29-test";
    auto const relocated_dir = std::filesystem::temp_directory_path() / "transmission-lt-m29-relocated";
    std::error_code ec;
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    std::filesystem::remove_all(relocated_dir, ec);
    std::filesystem::create_directories(download_dir);
    std::filesystem::create_directories(relocated_dir);
    Settings settings = quiet_settings();
    settings.download_dir = download_dir;
    Engine engine(settings);
    TorrentStore store(engine, settings);
    RpcServer server(engine, store, settings, config_dir);
    engine.start();
    server.start();
    assert(server.running());
    int const port = server.actual_port();
    assert(port > 0);
    auto const session_id = [&] {
        auto resp = http_post(port, "", {{"method", "session-get"}, {"arguments", nlohmann::json::object()}});
        assert(resp.status == 409);
        return resp.headers.at("x-transmission-session-id");
    }();

    // free-space: real directory reports capacity; missing one -1/-1.
    // Every key in all three spellings.
    auto space = rpc_call(port, session_id, "free-space",
                          {{"path", download_dir.string()}});
    assert(space["path"] == download_dir.string());
    assert(space["size-bytes"].get<std::int64_t>() > 0);
    assert(space["total-size"].get<std::int64_t>() > 0);
    assert(space["size_bytes"] == space["size-bytes"]);
    assert(space["total_size"] == space["total-size"]);
    assert(space["totalSize"] == space["total-size"]);
    auto missing = rpc_call(port, session_id, "free-space",
                            {{"path", (download_dir / "does-not-exist").string()}});
    assert(missing["size-bytes"] == -1);
    assert(missing["total-size"] == -1);

    // port-test echoes a valid ip-protocol and reports a bool; the
    // value itself depends on NAT, so only its type is asserted.
    auto probe = rpc_call(port, session_id, "port-test", {{"ip-protocol", "ipv4"}});
    assert(probe["port-is-open"].is_boolean());
    assert(probe["port_is_open"] == probe["port-is-open"]);
    assert(probe["ip-protocol"] == "ipv4");
    assert(probe["ip_protocol"] == "ipv4");

    // No blocklist configured yet: size 0, both spellings.
    auto size = rpc_call(port, session_id, "blocklist-size", nlohmann::json::object());
    assert(size["total-size"] == 0);
    assert(size["total_size"] == 0);
    assert(size.contains("last-updated-time"));
    assert(size.contains("last_updated_time"));
    auto updated = rpc_call(port, session_id, "blocklist-update", nlohmann::json::object());
    assert(updated["blocklist-size"] == 0);
    assert(updated["blocklist_size"] == 0);

    // torrent-verify on a paused magnet: succeeds, stays paused.
    int const verified = add_magnet_paused(
        port, session_id, "9999999999999999999999999999999999999999", "M29+Verify");
    rpc_call(port, session_id, "torrent-verify",
             {{"ids", nlohmann::json::array({verified})}});
    assert(get_torrent(port, session_id, verified, {"status"})["status"] == 0);

    // torrent-pause is the legacy alias of torrent-stop: an unpaused
    // magnet is active (downloading_metadata), then paused again.
    auto const added = rpc_call(port, session_id, "torrent-add",
                                {{"magnet-link",
                                  "magnet:?xt=urn:btih:8888888888888888888888888888888888888888"
                                  "&dn=M29+Pause&tr=udp%3A%2F%2Ftracker.example%3A1337%2Fannounce"},
                                 {"paused", false}});
    assert(added["torrent-added"].is_object());
    int const paused_id = added["torrent-added"]["id"].get<int>();
    assert(get_torrent(port, session_id, paused_id, {"status"})["status"] == 4);
    rpc_call(port, session_id, "torrent-pause",
             {{"ids", nlohmann::json::array({paused_id})}});
    assert(get_torrent(port, session_id, paused_id, {"status"})["status"] == 0);

    // torrent-set-location moves the meta to the new directory.
    int const relocated = add_magnet_paused(
        port, session_id, "7777777777777777777777777777777777777777", "M29+Relocate");
    rpc_call(port, session_id, "torrent-set-location",
             {{"ids", nlohmann::json::array({relocated})},
              {"location", relocated_dir.string()}});
    assert(get_torrent(port, session_id, relocated, {"download_dir"})["download_dir"]
           == relocated_dir.string());

    // Unknown method: success with empty arguments, as upstream.
    assert(rpc_call(port, session_id, "no-such-method", nlohmann::json::object()).empty());

    // session-close fires the callback main() wires to the stop flag.
    bool close_fired = false;
    server.set_on_close([&] { close_fired = true; });
    rpc_call(port, session_id, "session-close", nlohmann::json::object());
    assert(close_fired);

    server.stop();
    engine.stop();
    std::filesystem::remove_all(config_dir, ec);
    std::filesystem::remove_all(download_dir, ec);
    std::filesystem::remove_all(relocated_dir, ec);
    std::cout << "m29 OK\n";
}

} // namespace

int main()
{
    std::cout << std::unitbuf;
#if defined(_WIN32)
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        std::cerr << "WSAStartup failed\n";
        return 1;
    }
#endif
    test_is_local_only_address();
    test_announce_aggregation();
    test_rpc_round_trip();
    test_m3();
    test_m4();
    test_m5();
    test_m6();
    test_m7();
    test_m8();
    test_m9();
    test_m16();
    test_m17();
    test_m25();
    test_m26();
    test_m27();
    test_m28();
    test_m29();
#if defined(_WIN32)
    WSACleanup();
#endif
    std::cout << "all rpc_server tests passed\n";
    return 0;
}
