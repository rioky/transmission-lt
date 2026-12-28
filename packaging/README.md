# Packaging

All recipes build `transmission-lt` from the `v<version>` git tag
(no prebuilt binary). The daemon is a single binary linked against
static libtorrent/Boost (FetchContent), so runtime deps are just
glibc/openssl. Build deps: CMake >= 3.22, C++20 compiler (gcc/clang),
and OpenSSL dev headers (optional but recommended for HTTPS).

Every recipe installs:

- `usr/bin/transmission-lt`
- `usr/lib/systemd/user/transmission-lt.service` (Linux) — user unit
  sharing `~/.config/transmission-daemon` with `transmission-daemon`,
  `Conflicts=transmission-daemon.service`.

## Arch

```sh
cd packaging/arch
makepkg -si
```

## Debian / Ubuntu

Needs network access: CMake fetches libtorrent/Boost/nlohmann-json
via FetchContent on first build.

```sh
# from a checkout of the v<version> tag (or the tag tarball):
cp -r packaging/debian .
chmod +x debian/rules
debian/rules clean
dpkg-buildpackage -b -us -uc
# output: ../transmission-lt_<version>-1_amd64.deb
```

## RPM (Fedora / RHEL)

```sh
rpmbuild -ts packaging/rpm/transmission-lt.spec  # fetch the tag tarball into ~/rpmbuild/SOURCES
rpmbuild -bb packaging/rpm/transmission-lt.spec
# output: ~/rpmbuild/RPMS/<arch>/transmission-lt-<version>-1.<dist>.<arch>.rpm
```

## Windows

Inno Setup 6 installer, per-user install into
`%LOCALAPPDATA%\Programs\transmission-lt`, optional start-at-login
task. The daemon defaults to `%APPDATA%\transmission\daemon` (same as
upstream `transmission-daemon`).

```bat
build.bat
setup\windows\make_installer.bat
```

`build.bat` configures `build-lt/` with MinGW/clang (`C:\MinGW`) if
needed and copies the exe to the repo root; `make_installer.bat`
reads the version from `packaging/arch/PKGBUILD`.

## Bumping the version

```sh
./packaging/bump-version.sh 0.2.0
git add -A && git commit -F msg.txt && git tag v0.2.0
git push origin main --tags
```

That updates `pkgver`, the spec `Version`, the first
`debian/changelog` entry and the `version` string in
`src/rpc_fields.cpp`.
