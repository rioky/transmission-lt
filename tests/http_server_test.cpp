#include <cassert>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "http_server.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using ClientSocket = SOCKET;
inline constexpr ClientSocket kInvalidClientSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
using ClientSocket = int;
inline constexpr ClientSocket kInvalidClientSocket = -1;
#endif

namespace
{

// RAII WSAStartup/WSACleanup for the client side (no-op on POSIX).
struct WinsockInit
{
    WinsockInit()
    {
#if defined(_WIN32)
        WSADATA data{};
        assert(WSAStartup(MAKEWORD(2, 2), &data) == 0);
#endif
    }
    ~WinsockInit()
    {
#if defined(_WIN32)
        WSACleanup();
#endif
    }
};

void close_client(ClientSocket socket)
{
    if (socket == kInvalidClientSocket)
    {
        return;
    }
#if defined(_WIN32)
    ::closesocket(socket);
#else
    ::close(socket);
#endif
}

bool send_all_client(ClientSocket socket, std::string_view data)
{
    std::size_t sent = 0;
    while (sent < data.size())
    {
        int const n = ::send(socket, data.data() + sent, static_cast<int>(data.size() - sent), 0);
        if (n <= 0)
        {
            return false;
        }
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

// Connect to 127.0.0.1:port, send `request`, read until EOF.
// A 5 s receive timeout keeps a broken server from hanging the test.
std::string raw_exchange(int port, std::string_view request)
{
    ClientSocket const socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(socket != kInvalidClientSocket);

#if defined(_WIN32)
    // Winsock's SO_RCVTIMEO takes milliseconds, not a timeval.
    int const timeout_ms = 5000;
    ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&timeout_ms), sizeof(timeout_ms));
#else
    timeval const timeout{5, 0};
    ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&timeout), sizeof(timeout));
#endif

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    assert(::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) == 1);
    assert(::connect(socket, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) == 0);

    assert(send_all_client(socket, request));

    std::string response;
    char chunk[4096];
    while (true)
    {
        int const n = ::recv(socket, chunk, static_cast<int>(sizeof(chunk)), 0);
        if (n > 0)
        {
            response.append(chunk, static_cast<std::size_t>(n));
        }
        else
        {
            break; // EOF (server used Connection: close) or error/timeout
        }
    }
    close_client(socket);
    return response;
}

bool contains(std::string_view haystack, std::string_view needle)
{
    return haystack.find(needle) != std::string_view::npos;
}

void test_post_rpc_and_get_405()
{
    WinsockInit winsock;

    HttpServer::Handler handler = [](HttpRequest const& request) -> HttpResponse {
        if (request.method == "POST" && request.path == "/transmission/rpc")
        {
            // Query string must already be stripped, headers lower-cased.
            assert(request.headers.find("content-length") != request.headers.end());
            assert(request.headers.find("host") != request.headers.end());
            return HttpResponse::json(
                nlohmann::json{{"result", "success"}, {"marker", "http-server-test-pong"}}, 200);
        }
        if (request.method == "GET" && request.path == "/transmission/rpc")
        {
            HttpResponse response;
            response.status = 405;
            response.body = "Method Not Allowed";
            return response;
        }
        if (request.path == "/boom")
        {
            throw std::runtime_error("handler blew up");
        }
        HttpResponse response;
        response.status = 404;
        response.body = "Not Found";
        return response;
    };

    HttpServer server(0, "127.0.0.1", handler);
    assert(!server.running());
    assert(server.actual_port() == 0);

    server.start();
    assert(server.running());
    assert(server.actual_port() != 0);
    server.start(); // no-op while running
    assert(server.running());

    // POST exactly as specified: raw request, read until EOF.
    auto const post = raw_exchange(
        server.actual_port(),
        "POST /transmission/rpc HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
    assert(contains(post, "HTTP/1.1 200"));
    assert(contains(post, "Content-Type: application/json"));
    assert(contains(post, "Server: transmission-lt"));
    assert(contains(post, "Connection: close"));
    assert(contains(post, "Content-Length:"));
    assert(contains(post, "http-server-test-pong"));

    // Query string is stripped before the handler sees the path.
    auto const with_query = raw_exchange(
        server.actual_port(),
        "POST /transmission/rpc?session-id=abc HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
    assert(contains(with_query, "HTTP/1.1 200"));
    assert(contains(with_query, "http-server-test-pong"));

    // HTTP/1.0 is accepted too.
    auto const http10 = raw_exchange(
        server.actual_port(),
        "POST /transmission/rpc HTTP/1.0\r\nHost: x\r\nContent-Length: 2\r\n\r\n{}");
    assert(contains(http10, "HTTP/1.1 200"));

    // GET is answered 405 by the handler.
    auto const get = raw_exchange(
        server.actual_port(),
        "GET /transmission/rpc HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    assert(contains(get, "HTTP/1.1 405"));
    assert(contains(get, "Method Not Allowed"));

    // Malformed request line -> 400, handler exception -> 500.
    auto const malformed = raw_exchange(server.actual_port(), "GARBAGE\r\n\r\n");
    assert(contains(malformed, "HTTP/1.1 400"));
    auto const boom = raw_exchange(
        server.actual_port(),
        "POST /boom HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    assert(contains(boom, "HTTP/1.1 500"));

    server.stop();
    assert(!server.running());
    server.stop(); // idempotent
    assert(!server.running());
    std::cout << "POST RPC / GET 405 / errors OK\n";
}

void test_destructor_stops_server()
{
    WinsockInit winsock;
    {
        HttpServer server(0, "127.0.0.1", [](HttpRequest const&) {
            return HttpResponse::json(nlohmann::json{{"result", "success"}}, 200);
        });
        server.start();
        assert(server.running());
        auto const response = raw_exchange(
            server.actual_port(),
            "POST /transmission/rpc HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
        assert(contains(response, "HTTP/1.1 200"));
    } // destructor must stop() without hanging
    std::cout << "destructor stop OK\n";
}

#if !defined(_WIN32)

// Connect to `path` over AF_UNIX, send `request`, read until EOF.
// A 5 s receive timeout keeps a broken server from hanging the test.
std::string raw_exchange_unix(std::filesystem::path const& path, std::string_view request)
{
    ClientSocket const socket = ::socket(AF_UNIX, SOCK_STREAM, 0);
    assert(socket != kInvalidClientSocket);
    timeval const timeout{5, 0};
    ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&timeout), sizeof(timeout));

    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    assert(path.string().size() < sizeof(address.sun_path));
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    assert(::connect(socket, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) == 0);

    assert(send_all_client(socket, request));

    std::string response;
    char chunk[4096];
    while (true)
    {
        int const n = ::recv(socket, chunk, static_cast<int>(sizeof(chunk)), 0);
        if (n > 0)
        {
            response.append(chunk, static_cast<std::size_t>(n));
        }
        else
        {
            break; // EOF (server used Connection: close) or error/timeout
        }
    }
    close_client(socket);
    return response;
}

void test_unix_socket()
{
    std::filesystem::path const path =
        std::filesystem::temp_directory_path()
        / ("transmission-lt-http-" + std::to_string(static_cast<long long>(::getpid())) + ".sock");
    std::error_code ignored;
    std::filesystem::remove(path, ignored);

    HttpServer::Handler handler = [](HttpRequest const& request) -> HttpResponse {
        if (request.method == "POST" && request.path == "/transmission/rpc")
        {
            assert(request.headers.find("content-length") != request.headers.end());
            return HttpResponse::json(
                nlohmann::json{{"result", "success"}, {"marker", "http-server-unix-pong"}}, 200);
        }
        HttpResponse response;
        response.status = 404;
        response.body = "Not Found";
        return response;
    };

    // A stale regular file at the path must be unlinked by start().
    {
        std::ofstream stale(path);
        stale << "stale";
    }
    assert(std::filesystem::exists(path));

    HttpServer server(0, path.string(), handler, 0750);
    assert(!server.running());
    assert(server.actual_port() == 0);

    server.start();
    assert(server.running());
    assert(server.actual_port() == 0); // no TCP port in unix-socket mode

    struct stat socket_stat{};
    assert(::stat(path.c_str(), &socket_stat) == 0);
    assert(S_ISSOCK(socket_stat.st_mode));
    assert((socket_stat.st_mode & 0777) == 0750); // rpc_socket_mode chmod

    auto const post = raw_exchange_unix(
        path,
        "POST /transmission/rpc HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
    assert(contains(post, "HTTP/1.1 200"));
    assert(contains(post, "Content-Type: application/json"));
    assert(contains(post, "Connection: close"));
    assert(contains(post, "http-server-unix-pong"));

    server.stop();
    assert(!server.running());
    assert(!std::filesystem::exists(path)); // stop() removes the socket file
    server.stop(); // idempotent
    assert(!server.running());

    // Re-starting on the same path binds a fresh socket.
    server.start();
    assert(server.running());
    assert(std::filesystem::exists(path));
    auto const again = raw_exchange_unix(
        path,
        "POST /transmission/rpc HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
    assert(contains(again, "HTTP/1.1 200"));
    assert(contains(again, "http-server-unix-pong"));
    server.stop();
    assert(!std::filesystem::exists(path));

    std::cout << "unix socket OK\n";
}

#endif // !defined(_WIN32)

} // namespace

int main()
{
    test_post_rpc_and_get_405();
    test_destructor_stops_server();
#if !defined(_WIN32)
    test_unix_socket();
#endif
    std::cout << "all http_server tests passed\n";
    return 0;
}
