// transmission-lt: Transmission-compatible RPC server on libtorrent.
//
// M0: load/save settings.json (Transmission-compatible), print the
// effective settings as JSON. The libtorrent session and HTTP server
// land in M1/M2.

#include <filesystem>
#include <iostream>
#include <string_view>

#include "settings.hpp"

namespace
{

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

    std::cerr << "transmission-lt M0: settings only, server not started yet\n"
              << "  rpc: " << settings.rpc_url << " on " << settings.rpc_bind_address
              << ':' << settings.rpc_port << '\n'
              << "  download-dir: " << settings.download_dir << '\n';
    return 0;
}
