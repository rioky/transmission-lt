// transmission-lt: Transmission-compatible RPC server on libtorrent.
//
// M2: load settings.json (Transmission-compatible), start the
// libtorrent Engine + HTTP RPC server, serve until SIGINT/SIGTERM.
// Torrent resume files / restore on startup land in a later milestone.

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string_view>
#include <thread>

#include "engine.hpp"
#include "rpc_server.hpp"
#include "settings.hpp"
#include "torrent_store.hpp"

namespace
{

std::atomic<bool> g_stop_requested{false};

void on_signal(int)
{
    g_stop_requested.store(true);
}

void print_usage(char const* argv0)
{
    std::cerr << "Usage: " << argv0 << " [--config-dir <dir>] [--print-settings]\n"
              << "  --config-dir <dir>  load/save settings.json there\n"
              << "                      (default: platform config dir)\n"
              << "  --print-settings    print effective settings as JSON and exit\n";
}

} // namespace

int main(int argc, char const* argv[])
{
    std::filesystem::path config_dir = Settings::default_config_dir();
    bool print_settings = false;

    for (int i = 1; i < argc; ++i)
    {
        if (std::string_view arg = argv[i]; arg == "--config-dir")
        {
            if (++i >= argc)
            {
                std::cerr << "--config-dir needs a value\n";
                print_usage(argv[0]);
                return 2;
            }
            config_dir = argv[i];
        }
        else if (arg == "--print-settings")
        {
            print_settings = true;
        }
        else if (arg == "--help" || arg == "-h")
        {
            print_usage(argv[0]);
            return 0;
        }
        else
        {
            std::cerr << "unknown option: " << arg << '\n';
            print_usage(argv[0]);
            return 2;
        }
    }

    Settings settings;
    bool const loaded = settings.load_from_file(config_dir);
    if (!loaded)
    {
        std::cerr << "no settings.json in " << config_dir << ", using defaults\n";
        // The daemon defaults rpc-enabled to true (upstream
        // daemon.cc app_defaults_map); the bare struct default is false.
        settings.rpc_enabled = true;
    }
    else
    {
        std::cerr << "loaded " << config_dir / "settings.json" << '\n';
    }

    if (print_settings)
    {
        std::cout << settings.to_json().dump(4) << '\n';
        return 0;
    }

    Engine engine(settings);
    TorrentStore store(engine, settings, config_dir / "resume");
    // Pick up an announce-ip the store discovered at startup, so
    // session-get reports it (and shutdown save keeps it).
    settings = store.settings();

    std::unique_ptr<RpcServer> rpc;
    if (settings.rpc_enabled)
    {
        rpc = std::make_unique<RpcServer>(engine, store, settings, config_dir);
        rpc->set_on_close([&] { g_stop_requested.store(true); });
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
#if !defined(_WIN32)
    // A client closing early must not kill the daemon mid-response.
    std::signal(SIGPIPE, SIG_IGN);
#endif

    engine.start();
    // RPC up before restore: with ~2000 torrents restore takes
    // minutes, and clients should connect immediately (the list
    // fills in as torrents are restored) instead of hanging.
    if (rpc)
    {
        rpc->start();
        std::cerr << "transmission-lt: RPC " << settings.rpc_url << " on "
                  << settings.rpc_bind_address << ':' << rpc->actual_port() << '\n';
    }
    else
    {
        std::cerr << "transmission-lt: RPC disabled (rpc-enabled=false)\n";
    }
    store.restore_resume();
    if (settings.blocklist_enabled)
    {
        store.update_blocklist(settings);
    }
    std::cerr << "  download-dir: " << settings.download_dir << '\n'
              << "  Ctrl+C to stop\n";

    while (!g_stop_requested.load())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }

    if (rpc)
    {
        rpc->stop();
    }
    // Stop the sweep before destroying the session: it probes
    // handles, and a sweep racing engine.stop() segfaulted once
    // (03:16 shutdown: settings never saved, resume luckily was).
    store.stop_sweep();
    store.save_resume_all();
    engine.stop();
    try
    {
        settings.save_to_file(config_dir);
    }
    catch (std::exception const& e)
    {
        std::cerr << "could not save settings: " << e.what() << '\n';
    }
    std::cerr << "transmission-lt stopped\n";
    return 0;
}
