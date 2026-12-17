#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# After flutter build linux --release, from simple_live_app:
# bash linux/packaging/deb/build-native-deb.sh [existing-output-directory]
# Packaging tools: dpkg-dev, patchelf, desktop-file-utils, python3-pil.
# This script only builds an archive. It never installs software or edits /opt.
set -euo pipefail
umask 022
export LC_ALL=C.UTF-8
here=$(cd -- "$(dirname -- "$0")" && pwd)
app=$(cd -- "$here/../../.." && pwd)
repo=$(cd -- "$app/.." && pwd)
output=$(cd -- "${1:-$app/build/linux/x64/release}" && pwd)
bundle="$app/build/linux/x64/release/bundle"
package=simple-live-native
arch=$(dpkg --print-architecture)
[[ $arch == amd64 ]] || { echo 'This package targets Ubuntu 24.04 / Mint 22 amd64.' >&2; exit 1; }
[[ -x $bundle/simple_live_app && -x $bundle/simple_live_native && -s $bundle/lib/libapp.so ]] || {
    echo 'Build the release bundle with native-player dependencies first.' >&2
    exit 1
}
base=$(awk '$1 == "version:" {print $2; exit}' "$app/pubspec.yaml")
[[ $base =~ ^[0-9]+\.[0-9]+\.[0-9]+(\+[0-9]+)?$ ]]
revision=${GITHUB_RUN_NUMBER:-0}.${GITHUB_RUN_ATTEMPT:-1}
[[ $revision =~ ^[0-9]+\.[0-9]+$ ]]
version="${base}.native${revision}"
dpkg --validate-version "$version"
filename="${package}_${version}_${arch}.deb"
stage=$(mktemp -d)
trap 'rm -rf -- "$stage"' EXIT
root="$stage/root"
prefix="$root/opt/$package"
doc="$root/usr/share/doc/$package"
install -d -m 0755 "$root/DEBIAN" "$prefix" "$doc"
cp -a -- "$bundle/." "$prefix/"
# Only ship the clean Flutter release output, never a developer profile.
if find "$prefix" \( -type l -o -name '*.hive*' -o -name '*.log' -o -name '*.lock' -o -name '*.key' \) -print -quit | grep -q .; then
    echo 'Unexpected symlink or private data in bundle.' >&2
    exit 1
fi
find "$prefix" -type d -exec chmod 0755 {} +
find "$prefix" -type f -exec chmod 0644 {} +
chmod 0755 "$prefix/simple_live_app" "$prefix/simple_live_native"

# Linux plugin libraries can retain absolute paths to the ephemeral Flutter
# build or to the builder's JDK. Resolve sibling plugins and the distro JVM
# instead. Never export LD_LIBRARY_PATH globally or load a user build tree.
for so in "$prefix"/lib/*.so; do
    search=$(patchelf --print-rpath "$so")
    if [[ ${so##*/} == libdartjni.so ]]; then
        patchelf --set-rpath '$ORIGIN:/usr/lib/jvm/java-21-openjdk-amd64/lib/server' "$so"
    elif [[ $search == *'/flutter/ephemeral'* ]]; then
        patchelf --set-rpath '$ORIGIN' "$so"
    fi
done

install -Dm0755 "$here/launch-native.sh" "$root/usr/bin/$package"
install -Dm0644 "$here/$package.desktop" "$root/usr/share/applications/$package.desktop"
desktop-file-validate "$root/usr/share/applications/$package.desktop"
install -m0644 "$repo/LICENSE" "$doc/copyright"
/usr/bin/python3 -B - "$app/assets/logo.png" "$root" "$package" <<'PY'
from pathlib import Path
from PIL import Image
import sys
source, root, name = sys.argv[1:]
with Image.open(source) as im:
    for size in (128, 256):
        target = Path(root) / 'usr/share/icons/hicolor' / f'{size}x{size}' / 'apps'
        target.mkdir(parents=True, exist_ok=True)
        im.convert('RGBA').resize((size, size), Image.Resampling.LANCZOS).save(target / f'{name}.png')
PY

# The ABI baseline here is Noble (also used by Linux Mint 22.x). Keep the
# executable, native helper and all dlopen'ed plugins in the dependency check.
size=$(du --apparent-size -sk "$root" | cut -f1)
printf '%s\n' \
    "Package: $package" \
    "Version: $version" \
    "Architecture: $arch" \
    'Priority: optional' \
    'Section: video' \
    'Maintainer: OptimThryShen <OptimThryShen@users.noreply.github.com>' \
    'Homepage: https://github.com/OptimThryShen/dart_simple_live_swj/tree/linux-native-player' \
    "Installed-Size: $size" \
    'Depends: libc6 (>= 2.38), libstdc++6 (>= 13.1), libgcc-s1, zlib1g, libgtk-3-0t64, libglib2.0-0t64, libatk1.0-0t64, libgdk-pixbuf-2.0-0, libmpv2, libasound2t64, libepoxy0, libgl1, libegl1, libglx0, libgl1-mesa-dri, libx11-6, libxpresent1, libxrandr2, libcairo2, libcairo-gobject2, libfontconfig1, libharfbuzz0b, libpango-1.0-0, libpangocairo-1.0-0, openjdk-21-jre-headless, procps, util-linux' \
    'Recommends: fonts-noto-cjk, libnotify-bin' \
    'Description: Simple Live with native high-refresh X11 playback' \
    ' Flutter live-room browser and an independent libmpv/EGL player.' \
    ' The same renderer handles playback in the room and in fullscreen.' \
    ' Double-click to toggle fullscreen. Move the mouse for native controls.' \
    ' Set quality, stream line and scrolling comments inside the same window.' \
    ' Press Esc to return, D for comments, Space to pause and I for stats.' \
    ' Uses the same user profile as Simple Live. Run one edition at a time.' \
    > "$root/DEBIAN/control"
(
    cd -- "$root"
    find opt usr -type f -print0 | sort -z | xargs -0 md5sum > DEBIAN/md5sums
)
dpkg-deb --root-owner-group -Zxz -z6 --build "$root" "$output/$filename"
(
    cd -- "$output"
    sha256sum "$filename" > "$filename.sha256"
    sha256sum --check "$filename.sha256"
)
