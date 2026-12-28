#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX // keep min/max macros out of windows.h (std::min, ::max())
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

// One parsed HTTP request. Header names are lower-cased; `path` has
// any "?query" stripped. `body` holds exactly Content-Length bytes.
struct HttpRequest
{
    std::string method;
    std::string path; // path without query string
    std::map<std::string, std::string> headers; // keys lower-cased
    std::string body;
    // Dotted IPv4 / IPv6 address of the peer, "" when unknown
    // (e.g. requests built by hand in tests).
    std::string remote_address;
};

struct HttpResponse
{
    int status = 200;
    std::map<std::string, std::string> headers;
    std::string body;

    // JSON body with Content-Type: application/json.
    static HttpResponse json(nlohmann::json const& doc, int status = 200);
};

// Minimal HTTP/1.1 server on raw sockets (Winsock2 on Windows, POSIX
// sockets elsewhere). One accept thread, one thread per connection,
// one request per connection, always "Connection: close".
//
// Port 0 lets the OS pick an ephemeral port (see actual_port());
// an empty bind_address means "0.0.0.0" (IPv4 only for now).
// On POSIX, a bind_address starting with '/' is a filesystem path:
// the server binds an AF_UNIX socket there instead of TCP, chmod()s
// it to socket_mode (already parsed from an octal string such as
// "0750" by Settings), removes any stale socket file first, and
// removes the socket file again on stop(). actual_port() is 0 in
// unix-socket mode; the port argument is ignored there.
class HttpServer
{
public:
    using Handler = std::function<HttpResponse(HttpRequest const&)>;

    // socket_mode is the permission bits for a unix-socket bind
    // (ignored for TCP / Windows); the default 0750 matches
    // Settings::rpc_socket_mode.
    HttpServer(int port, std::string bind_address, Handler handler,
               std::uint32_t socket_mode = 0750);
    ~HttpServer();

    HttpServer(HttpServer const&) = delete;
    HttpServer& operator=(HttpServer const&) = delete;
    HttpServer(HttpServer&&) = delete;
    HttpServer& operator=(HttpServer&&) = delete;

    // Bind, listen and spawn the accept thread. No-op while running.
    // Throws std::runtime_error on bind/listen failure.
    void start();
    // Idempotent: wake accept() with shutdown(), join every thread,
    // close the listen socket.
    void stop();

    int actual_port() const;
    bool running() const;

private:
#if defined(_WIN32)
    using Socket = SOCKET;
    static constexpr Socket kInvalidSocket = INVALID_SOCKET;
#else
    using Socket = int;
    static constexpr Socket kInvalidSocket = -1;
#endif

    void accept_loop(Socket listen_socket, Handler handler);
    void handle_connection(Socket client, Handler handler, std::string const& remote_address);

    // True when bind_address_ is a POSIX filesystem path (starts
    // with '/') and this platform has AF_UNIX binds.
    bool use_unix_socket() const;

    int port_;
    std::string bind_address_;
    std::uint32_t socket_mode_;
    Handler handler_;

    Socket listen_socket_ = kInvalidSocket;
    int actual_port_ = 0;
    std::atomic<bool> running_{false};
    std::thread accept_thread_;
    // `done` is set by the worker itself when it exits, so the accept
    // loop can join + drop finished workers instead of accumulating
    // one joinable std::thread per connection forever.
    struct Worker
    {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done = std::make_shared<std::atomic<bool>>(false);
    };
    std::vector<Worker> workers_;
    std::mutex workers_mutex_;
};
