# RPM spec for transmission-lt. Build from the v%{version} tag tarball:
#   rpmbuild -bb packaging/rpm/transmission-lt.spec
# Requires cmake and g++ (C++20); a system OpenSSL is used when
# present, otherwise libtorrent falls back to its internal SHA1.
# Bump Version (and Release) on each release; see packaging/README.md.
Name:           transmission-lt
Version:        0.1.6
Release:        1%{?dist}
Summary:        Transmission-compatible RPC daemon on libtorrent-rasterbar

License:        GPL-2.0-or-later
URL:            https://git.rioky.net/Reki/transmission-lt
Source0:        https://git.rioky.net/Reki/transmission-lt/archive/refs/tags/v%{version}.tar.gz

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
%cmake -DCMAKE_BUILD_TYPE=Release
%cmake_build

%install
%cmake_install
install -Dm644 packaging/arch/transmission-lt.service \
    %{buildroot}%{_libdir}/systemd/user/transmission-lt.service

%files
%{_bindir}/transmission-lt
%{_libdir}/systemd/user/transmission-lt.service
%doc README.md

%changelog
* Mon Dec 28 2026 Reki <reki@nekolayer.net> - 0.1.6-1
- Initial RPM packaging.
