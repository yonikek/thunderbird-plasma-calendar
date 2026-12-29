#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Builds the release archive: the compiled components, the XPI and the
# installer. The binaries run on systems with the same or newer Qt, KDE
# Frameworks and glibc as this one, so releases are built on an older
# distribution (see .github/workflows/release.yml).
#
# Usage: tools/make-release.sh OUTPUT_DIRECTORY [extra CMake options]

set -euo pipefail

if [[ $# -lt 1 ]]; then
    echo "Usage: $0 OUTPUT_DIRECTORY [extra CMake options]" >&2
    exit 2
fi
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
mkdir -p -- "$1"
output=$(cd -- "$1" && pwd)
shift

version=$(head -n 1 "$root/VERSION")
name=thunderbird-plasma-calendar-$version-linux-$(uname -m)
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT

cmake -S "$root" -B "$work/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DCMAKE_SKIP_INSTALL_RPATH=ON \
    -DKDE_INSTALL_BINDIR=bin -DKDE_INSTALL_PLUGINDIR=plugins \
    -DKDE_INSTALL_QMLDIR=qml -DKDE_INSTALL_DATADIR=share "$@"
cmake --build "$work/build" --parallel
cmake --install "$work/build" --prefix "$work/installed" --strip

package=$work/$name
mkdir -p "$package/files"
cp "$work/installed/bin/thunderbird-calendar-native-host" \
    "$work/installed/share/thunderbird-plasma-calendar/thunderbird-plasma-calendar.xpi" \
    "$package/files/"
cp -R "$work/installed/plugins" "$work/installed/qml" "$package/files/"
install -m 755 "$root/installer/install.sh" "$package/install.sh"
# A program that copies Qt's data into itself is refused by the loader on
# distributions whose Qt forbids that (Arch Linux, for one), although it runs
# where it was built.
if find "$package/files" -type f \( -name '*.so' -o -name thunderbird-calendar-native-host \) \
    -exec readelf -rW {} + | grep -E '_COPY .*@Qt' >&2; then
    echo "The binaries above have copy relocations against Qt; pass -DCMAKE_CXX_FLAGS=-mno-direct-extern-access to this script." >&2
    exit 1
fi

cp "$root/installer/INSTALL.txt" "$root/LICENSE" "$package/"

# What the installer checks the target system against.
qt=$(ldd "$work/build/bin/thunderbird-calendar-native-host" | sed -n 's/.*libQt6Core[^=]*=> \(.*\) (0x[0-9a-f]*)$/\1/p')
qt=$(readlink -f -- "$qt")
{
    echo "version=$version"
    echo "arch=$(uname -m)"
    echo "qt=${qt##*.so.}"
} >"$package/BUILD-INFO"

# The same sources give the same archive layout, order and timestamps.
epoch=${SOURCE_DATE_EPOCH:-$(git -C "$root" log -1 --format=%ct 2>/dev/null || date +%s)}
tar -C "$work" --sort=name --owner=0 --group=0 --numeric-owner --mtime="@$epoch" \
    --mode='u+rwX,go+rX,go-w' -cf - "$name" | gzip -n -9 >"$output/$name.tar.gz"
(cd "$output" && sha256sum "$name.tar.gz" >"$name.tar.gz.sha256")
echo "$output/$name.tar.gz"
