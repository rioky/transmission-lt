# RPM spec for transmission-lt. Build from the v%{version} tag tarball:
#   rpmbuild -bb packaging/rpm/transmission-lt.spec
# Requires cmake and g++ (C++20); a system OpenSSL is used when
# present, otherwise libtorrent falls back to its internal SHA1.
# Bump Version (and Release) on each release; see packaging/README.md.
Name:           transmission-lt
Version:        0.2.5
Release:        1%{?dist}
Summary:        Transmission-compatible RPC daemon on libtorrent-rasterbar

License:        GPL-2.0-or-later
URL:            https://github.com/rioky/transmission-lt
Source0:        https://github.com/rioky/transmission-lt/archive/refs/tags/v%{version}.tar.gz

BuildRequires:  cmake
BuildRequires:  gcc-c++
BuildRequires:  openssl-devel
Requires:       openssl-libs

%description
Drop-in Transmission daemon: same JSON-RPC, same settings.json, same
resume/torrents layout, but built on libtorrent-rasterbar instead of
Transmission's own engine. Ships a user systemd unit that shares
~/.config/transmission-daemon with transmission-daemon.

%prep
%autosetup -n %{name}-%{version}

%build
%cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_SKIP_RPATH:BOOL=ON -DBUILD_SHARED_LIBS:BOOL=OFF
%cmake_build

%install
# Only the daemon binary: cmake --install would also lay down the
# FetchContent libtorrent headers/static libs, which the package
# does not need (libtorrent is linked statically).
install -Dm755 redhat-linux-build/transmission-lt %{buildroot}%{_bindir}/transmission-lt
install -Dm644 packaging/arch/transmission-lt.service \
    %{buildroot}%{_prefix}/lib/systemd/user/transmission-lt.service

%files
%{_bindir}/transmission-lt
%{_prefix}/lib/systemd/user/transmission-lt.service
%doc README.md

%changelog
* Sat Jan 02 2027 Reki <reki@nekolayer.net> - 0.2.5-1
- Restore is two-phase: the torrent list loads first, then .part
  names are probed and fixed; checks run one per physical disk by
  default; user renames survive restarts; version reported as
  "lt 0.2.5".

* Wed Dec 30 2026 Reki <reki@nekolayer.net> - 0.2.4-1
- Queue-waiting torrents stay queued across restarts; orphan
  .part twins removed when the plain file is complete; periodic
  resume save every 360 s; version reported as "lt 0.2.4".

* Tue Dec 29 2026 Reki <reki@nekolayer.net> - 0.2.3-1
- session-stats / free-space / port-test / blocklist-size key
  spellings in all dialects; RPC method coverage audit (test_m29);
  drop the extra blocklist-size method.

* Tue Dec 29 2026 Reki <reki@nekolayer.net> - 0.2.2-1
- M39-M42: audit fixes (bandwidthPriority, group-set partial
  keys, HTTP worker reaping, ratio/idle resume modes), announce
  probe for seeder/leecher counts, back to scrape-only counts.

* Tue Dec 29 2026 Reki <reki@nekolayer.net> - 0.2.1-1
- M37: meta registered before add_torrent, wanted-first file
  priorities, UDP scrape protocol fixes in tests.
- M38: scrape running torrents, not only paused ones.

* Mon Dec 28 2026 Reki <reki@nekolayer.net> - 0.2.0-1
- scrape-paused-torrents-enabled, peer-congestion-algorithm,
  default-trackers for existing torrents.

* Mon Dec 28 2026 Reki <reki@nekolayer.net> - 0.1.9-1
- Initial RPM packaging.
