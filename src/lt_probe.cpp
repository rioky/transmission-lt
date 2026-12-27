// lt_probe: smoke test for the FetchContent libtorrent build.
// Creates a session with default settings, prints the version, shuts down.

#include <iostream>

#include <libtorrent/session.hpp>
#include <libtorrent/settings_pack.hpp>
#include <libtorrent/version.hpp>

int main()
{
    libtorrent::settings_pack pack = libtorrent::default_settings();
    {
        libtorrent::session ses(pack);
        std::cout << "libtorrent version: " << libtorrent::version() << '\n';
    } // session destructor shuts down / waits for the io thread
    std::cout << "lt_probe OK\n";
    return 0;
}
