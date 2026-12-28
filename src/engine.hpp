#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "settings.hpp"

// libtorrent types are only declared here; the complete definitions
// live in engine.cpp. Forward-declaring keeps this header cheap for
// the many translation units that only need the Engine interface.
namespace libtorrent
{
class alert;
class session;
} // namespace libtorrent

// Engine is a thin wrapper around libtorrent::session (2.0 API). It
// owns the session and a dedicated alert thread, and maps Settings
// onto libtorrent::settings_pack via settings_map. Torrent
// add/remove/pause logic lands in M2 on top of session() and the
// alert handler.
//
// Lifecycle: construct -> (optionally set_alert_handler) -> start()
// -> stop(). stop() is idempotent and safe to call from the
// destructor. start() after stop() is not required: stop() calls
// session::abort(), which is effectively terminal.
class Engine
{
public:
    explicit Engine(Settings const& settings);
    ~Engine();

    Engine(Engine const&) = delete;
    Engine& operator=(Engine const&) = delete;
    Engine(Engine&&) = delete;
    Engine& operator=(Engine&&) = delete;

    // Starts the alert thread. Listen sockets are opened by the
    // session itself from listen_interfaces in the settings_pack.
    // No-op when already running.
    void start();

    // Idempotent. Wakes the alert thread, joins it, drains any
    // remaining alerts, then session::pause(), session::abort() and
    // destroys the session (closing torrent file handles) before
    // returning. Must not be called from inside the alert handler
    // itself (handled: sets the running flag and returns without
    // joining).
    void stop();

    // Re-applies settings to the live session via
    // session::apply_settings(); a peer_port / bind-address change
    // re-applies listen_interfaces, so listen sockets re-open.
    // peer_port_random_on_start picks a port in the configured
    // range once (when the flag turns on) and keeps it across later
    // applies instead of re-rolling on every session-set.
    void apply_settings(Settings const& settings);

    // The peer port the session actually listens on (the port picked
    // from the random range when peer_port_random_on_start, else
    // settings.peer_port).
    std::uint16_t peer_port() const { return settings_.peer_port; }

    libtorrent::session& session();
    libtorrent::session const& session() const;

    bool running() const;

    // Installs the callback receiving every alert, on the alert
    // thread. The handler switches on alert->type() (e.g.
    // state_changed_alert, torrent_finished_alert, ...); the Engine
    // itself forwards all types and drops them when no handler is
    // set. Alert pointers are only valid until the next
    // pop_alerts(), so the handler must consume/copy synchronously
    // and must not store the pointer. Thread-safe.
    void set_alert_handler(std::function<void(libtorrent::alert const*)> handler);

private:
    // Pops alerts until running_ goes false, dispatching each one.
    void alert_loop();
    // Single dispatch point: copies the handler under lock, then
    // calls it outside the lock (the handler may call back into
    // set_alert_handler()). M2 pre-filtering by alert->type() can
    // live here if the Engine ever needs it.
    void dispatch(libtorrent::alert const* alert);

    Settings settings_;
    // True while a peer port picked for peer_port_random_on_start
    // is in force (settings_.peer_port holds it).
    bool random_port_active_ = false;
    std::unique_ptr<libtorrent::session> session_;
    std::thread alert_thread_;
    std::atomic<bool> running_{false};
    std::mutex lifecycle_mutex_; // serializes start()/stop()
    std::mutex handler_mutex_;
    std::function<void(libtorrent::alert const*)> handler_;
};
