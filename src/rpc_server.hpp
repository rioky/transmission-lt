#pragma once

// Legacy-dialect Transmission RPC server on top of HttpServer.
//
// Wire shape (see docs/rpc-parity.md):
//   request:  {"method": "...", "arguments": {...}}
//   response: {"result": "success", "arguments": {...}}  (HTTP 200)
//
// Behaviour owned here: session-id (HTTP 409) handshake, optional
// HTTP Basic auth, JSON parsing, method dispatch, session-set ->
// Settings / TorrentStore / Engine propagation + persistence, id
// resolution for torrent-get / torrent-* ("all", "recently-active",
// a single int / hash string, or an array), and the small methods
// that need no store state (free-space, port-test, blocklist-size).
// Field-level rendering lives in rpc_fields.hpp
// (torrent_get_json / session_get_json); torrent data lives in
// TorrentStore; this class only routes.
//
// Session id: generated once at construction (32 hex chars, 128
// bits) and kept for the lifetime of the server. rpc_password is
// compared as-is: this build stores it plain in settings.json, not
// as Transmission's salted hash.

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include <nlohmann/json.hpp>

#include "engine.hpp"
#include "http_server.hpp"
#include "settings.hpp"
#include "torrent_store.hpp"

class RpcServer
{
public:
    RpcServer(Engine& engine, TorrentStore& store, Settings& settings,
              std::filesystem::path config_dir);
    ~RpcServer();

    RpcServer(RpcServer const&) = delete;
    RpcServer& operator=(RpcServer const&) = delete;

    // Creates the HttpServer from settings.rpc_port /
    // settings.rpc_bind_address / settings.rpc_socket_mode and
    // starts it (a bind address starting with '/' on POSIX binds
    // an AF_UNIX socket instead of TCP). No-op when already
    // running. A rpc-port / rpc-bind-address / rpc-socket-mode
    // change via session-set restarts the server.
    void start();

    // Stops the HttpServer (idempotent). The server object is kept
    // so start() can be called again.
    void stop();

    bool running() const;

    // Actual bound port (meaningful after start(); useful when
    // settings.rpc_port was 0 and the OS picked an ephemeral port).
    // 0 in unix-socket mode (bind address starting with '/').
    int actual_port() const { return server_ ? server_->actual_port() : 0; }

    // The 32-hex-char session id generated at construction.
    std::string session_id() const { return session_id_; }

    // Callback for session-close (main sets it to stop the loop).
    void set_on_close(std::function<void()> callback) { on_close_ = std::move(callback); }

private:
    // Creates server_ from the current settings and starts it.
    // Callers guarantee it is not already running.
    void start_server();

    HttpResponse handle(HttpRequest const& req);

    // Answers one request object (legacy {"method","arguments"} or
    // JSON-RPC 2.0 {"jsonrpc","method","params","id"}); notifications
    // (JSON-RPC without "id") answer HTTP 204. Batch arrays are
    // expanded by handle() into one respond_to() per element.
    HttpResponse respond_to(nlohmann::json const& doc);

    // Dispatches one method. Returns the value that goes under
    // "arguments" in the response object (an object, possibly empty
    // for unknown methods). Never throws for unknown keys/methods.
    nlohmann::json call_method(std::string const& method, nlohmann::json const& arguments);

    Engine& engine_;
    TorrentStore& store_;
    Settings& settings_;
    std::filesystem::path config_dir_;

    std::unique_ptr<HttpServer> server_;
    std::string session_id_;
    std::function<void()> on_close_;

    // Anti-brute-force: consecutive failed logins and the pause
    // window per remote address.
    struct AuthState
    {
        int failures = 0;
        std::chrono::steady_clock::time_point paused_until{};
    };
    std::mutex auth_mutex_;
    std::map<std::string, AuthState> auth_by_address_;
};
