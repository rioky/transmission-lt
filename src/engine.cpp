#include "engine.hpp"

#include <chrono>
#include <random>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <sys/types.h>
#endif

#include "settings_map.hpp"

#include <libtorrent/aux_/session_impl.hpp>
#include <libtorrent/extensions/smart_ban.hpp>
#include <libtorrent/extensions/ut_metadata.hpp>
#include <libtorrent/extensions/ut_pex.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_params.hpp>

namespace lt = ::libtorrent;

namespace
{

// Picks a peer port uniformly from [low, high] for
// peer_port_random_on_start; 0 (OS-chosen) when the range is invalid.
std::uint16_t pick_random_port(Settings const& settings)
{
    if (!settings.peer_port_random_on_start || settings.peer_port_random_low == 0
        || settings.peer_port_random_low > settings.peer_port_random_high)
    {
        return 0;
    }
    std::random_device device;
    std::uniform_int_distribution<std::uint16_t> pick(settings.peer_port_random_low,
                                                     settings.peer_port_random_high);
    return pick(device);
}

} // namespace

Engine::Engine(Settings const& settings)
    : settings_(settings)
{
#if !defined(_WIN32)
    // umask has no libtorrent equivalent: apply it process-wide
    // before the session creates any files. Windows: no-op.
    ::umask(static_cast<mode_t>(settings_.umask));
#endif
    // peer_port_random_on_start: pick once from the configured range
    // and keep it in the Engine's copy (settings_.peer_port). The
    // pack build below clears peer_port_random_on_start when a port
    // was picked, so build_listen_interfaces() uses that picked
    // port instead of returning 0 (OS-chosen).
    bool picked_port = false;
    if (auto const picked = pick_random_port(settings_); picked != 0)
    {
        settings_.peer_port = picked;
        picked_port = true;
        random_port_active_ = true;
    }
    // The settings_pack carries listen_interfaces (peer_port + bind
    // addresses, via settings_map), so the session opens its listen
    // sockets itself; no separate listen_on() calls are needed.
    // Default extensions are installed explicitly (ut_metadata,
    // smart_ban, and ut_pex only when pex_enabled) so the flag is
    // real; session_params(pack) alone would always add all three.
    auto pack_settings = settings_;
    if (picked_port)
    {
        pack_settings.peer_port_random_on_start = false;
    }
    auto const pack = make_settings_pack(pack_settings);
    using wrapper = lt::aux::session_impl::session_plugin_wrapper;
    std::vector<std::shared_ptr<lt::plugin>> extensions;
    extensions.emplace_back(std::make_shared<wrapper>(lt::create_ut_metadata_plugin));
    extensions.emplace_back(std::make_shared<wrapper>(lt::create_smart_ban_plugin));
    if (settings_.pex_enabled)
    {
        extensions.emplace_back(std::make_shared<wrapper>(lt::create_ut_pex_plugin));
    }
    session_ = std::make_unique<lt::session>(lt::session_params(pack, std::move(extensions)));
}

Engine::~Engine()
{
    stop();
}

void Engine::start()
{
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (running_.load())
    {
        return;
    }
    running_.store(true);
    alert_thread_ = std::thread(&Engine::alert_loop, this);
}

void Engine::stop()
{
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (!alert_thread_.joinable())
    {
        running_.store(false);
        return;
    }
    if (alert_thread_.get_id() == std::this_thread::get_id())
    {
        // Called from the alert handler: do not join ourselves.
        // The loop exits after this dispatch returns; a later
        // stop() from another thread joins it.
        running_.store(false);
        return;
    }
    running_.store(false);
    // wait_for_alert() wakes within 100 ms; the loop drains any
    // alerts queued before exiting (see the final pop in
    // alert_loop). Join before pausing so the session stays
    // responsive while the last alerts are dispatched.
    alert_thread_.join();
    session_->pause();
    // Keep the proxy alive until the session is gone: its destructor
    // synchronizes the io threads. Resetting session_ here (instead
    // of leaving it to ~Engine) closes the torrent file handles
    // before stop() returns, so callers can remove download dirs
    // immediately -- on Windows an open handle blocks remove_all().
    auto proxy = session_->abort();
    session_.reset();
    (void)proxy;
}

void Engine::apply_settings(Settings const& settings)
{
    // peer_port_random_on_start picks once, when the flag turns on
    // (daemon start or a session-set enabling it), and the picked
    // port is kept in settings_.peer_port; later applies reuse it
    // instead of re-rolling on every unrelated session-set. Clear
    // the flag only for the pack build, so build_listen_interfaces()
    // uses the picked port instead of 0; an unpicked (invalid range)
    // setting still yields 0.
    std::uint16_t const picked_port = random_port_active_ ? settings_.peer_port : 0;
    settings_ = settings;
#if !defined(_WIN32)
    // umask has no libtorrent equivalent: apply it process-wide on
    // every settings change too, not just at construction.
    ::umask(static_cast<mode_t>(settings_.umask));
#endif
    if (settings_.peer_port_random_on_start && picked_port != 0)
    {
        settings_.peer_port = picked_port;
    }
    else if (settings_.peer_port_random_on_start)
    {
        if (auto const picked = pick_random_port(settings_); picked != 0)
        {
            settings_.peer_port = picked;
            random_port_active_ = true;
        }
    }
    else
    {
        random_port_active_ = false;
    }
    auto pack_settings = settings_;
    if (random_port_active_)
    {
        pack_settings.peer_port_random_on_start = false;
    }
    // apply_settings() is thread-safe and re-applies
    // listen_interfaces (peer_port / bind addresses), so a port
    // change while running re-opens the listen sockets without
    // extra listen_on() calls.
    session_->apply_settings(make_settings_pack(pack_settings));
}

libtorrent::session& Engine::session()
{
    return *session_;
}

libtorrent::session const& Engine::session() const
{
    return *session_;
}

bool Engine::running() const
{
    return running_.load();
}

void Engine::set_alert_handler(std::function<void(libtorrent::alert const*)> handler)
{
    std::lock_guard<std::mutex> lock(handler_mutex_);
    handler_ = std::move(handler);
}

void Engine::alert_loop()
{
    while (running_.load())
    {
        // Short timeout is the wakeup mechanism: stop() just flips
        // running_, no condition variable needed.
        session_->wait_for_alert(std::chrono::milliseconds{100});
        // Alert pointers are valid only until the next pop_alerts(),
        // so dispatch synchronously inside the loop.
        std::vector<libtorrent::alert*> alerts;
        session_->pop_alerts(&alerts);
        for (libtorrent::alert* alert : alerts)
        {
            dispatch(alert);
        }
    }
    // Drain alerts queued while the last wait_for_alert() slept.
    std::vector<libtorrent::alert*> alerts;
    session_->pop_alerts(&alerts);
    for (libtorrent::alert* alert : alerts)
    {
        dispatch(alert);
    }
}

void Engine::dispatch(libtorrent::alert const* alert)
{
    std::function<void(libtorrent::alert const*)> handler;
    {
        std::lock_guard<std::mutex> lock(handler_mutex_);
        handler = handler_;
    }
    // Unknown alerts are not special-cased: with no handler set
    // they are simply dropped. The handler switches on
    // alert->type() (state_changed_alert, torrent_finished_alert,
    // ...); a type-based pre-filter here can be added in M2 if the
    // Engine needs one.
    if (handler)
    {
        handler(alert);
    }
}

// M2 extension points (not implemented yet):
//   * add_torrent / remove_torrent / find_handle(torrent_info):
//     build lt::add_torrent_params (save_path from
//     download_dir / incomplete_dir, preallocation, seed ratio,
//     upload_slots, max_connections), call session::add_torrent(),
//     and react to add_torrent_alert / state_changed_alert via the
//     alert handler installed with set_alert_handler().
//   * resume-data handling on shutdown: save_resume_data_alert /
//     write_resume_data_alert, using session::save_resume_data().
//   * pause/resume: lt::torrent_handle::pause() / resume() and
//     session::pause() / resume() (resume() is currently only
//     used implicitly; stop() uses pause()+abort()).
