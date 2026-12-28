#!/bin/sh
# Bump the release version everywhere except the git tag itself:
#   ./packaging/bump-version.sh 0.2.0
# Updates pkgver in packaging/arch/PKGBUILD, Version in
# packaging/rpm/transmission-lt.spec, the first debian/changelog
# entry (date set to today), and the version string in
# src/rpc_fields.cpp. Bump, commit, then `git tag vX.Y.Z`.
set -eu
VER=${1:?usage: bump-version.sh X.Y.Z}
cd "$(dirname "$0")/.."

sed -i "s/^pkgver=.*/pkgver=$VER/" packaging/arch/PKGBUILD
sed -i "s/^Version:.*/Version:        $VER/" packaging/rpm/transmission-lt.spec
sed -i "s/^\(.* - \)[0-9][0-9.]*-[0-9]*$/\1$VER-1/" packaging/rpm/transmission-lt.spec
sed -i "s/\"transmission-lt [^\"]*\"/\"transmission-lt $VER\"/" src/rpc_fields.cpp

# debian/changelog: rewrite the first entry's version + date.
DATE=$(LC_ALL=C date '+%a, %d %b %Y %H:%M:%S %z')
sed -i "1s/^(transmission-lt) .*$/\\1 ($VER-1) unstable; urgency=medium/" \
    packaging/debian/changelog
sed -i "s/^ -- Reki <reki@nekolayer.net>.*$/ -- Reki <reki@nekolayer.net>  $DATE/" \
    packaging/debian/changelog

grep -H "$VER" packaging/arch/PKGBUILD packaging/rpm/transmission-lt.spec \
    src/rpc_fields.cpp packaging/debian/changelog | head -6
echo "Version bumped to $VER. Commit, then: git tag v$VER && git push origin main --tags"
