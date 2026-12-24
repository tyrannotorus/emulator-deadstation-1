#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright 2026 tyrannotorus, from Deadstation 1 (built on PCSX ReARMed): https://github.com/tyrannotorus/emulator-deadstation-1
#
# Assemble build-brick/PS-DEADSTATION-1.pak from the build (shell/brick/build.sh), the H700's Vulkan driver
# (shell/h700/build.sh), shell/brick/pak and pak.json (at the repository's root, where the Pak Store reads it):
# the folder NextUI runs for games in Roms/<name> (PS-DEADSTATION-1), the same on the Brick and the H700.
set -e
cd "$(dirname "$0")/../.."
EXE=build-brick/deadstation/core/deadstation/deadstation
PAK=build-brick/PS-DEADSTATION-1.pak
[ -x "$EXE" ] || { echo "package: $EXE missing (shell/brick/build.sh)"; exit 2; }
VKDRIVER=build-h700/libvulkan_malisx2.so
[ -f "$VKDRIVER" ] || { echo "package: $VKDRIVER missing (shell/h700/build.sh)"; exit 2; }
rm -rf "$PAK"
mkdir -p "$PAK/licenses" "$PAK/bios" "$PAK/lib"
cp shell/brick/pak/launch.sh pak.json "$PAK/"
llvm-strip -o "$PAK/deadstation" "$EXE"
chmod +x "$PAK/launch.sh" "$PAK/deadstation"
cp core/COPYING "$PAK/licenses/pcsx_rearmed-GPL-2.0.txt"
# the H700's Vulkan driver (core/deadstation/device.cpp names it there): malisx2 on Mesa's sources
cp "$VKDRIVER" "$PAK/lib/libvulkan_malisx2.so"
cp malisx2/LICENSE "$PAK/licenses/malisx2-MIT.txt"
cp mesa/docs/license.rst "$PAK/licenses/mesa-license.rst"
# the menu's font, in the binary
cp ui/fonts/NotoSans-OFL.txt "$PAK/licenses/NotoSans-OFL-1.1.txt"
cp ui/LICENSE "$PAK/licenses/deadui-MIT.txt"
# downloads, in the binary: curl (its inet_ntop/inet_pton are ISC) over Mbed TLS and TF-PSA-Crypto (Apache-2.0 OR
# GPL-2.0-or-later; their Apache-2.0-only Everest driver is not built)
cp core/ext/curl/COPYING "$PAK/licenses/curl.txt"
cp core/ext/curl/LICENSES/ISC.txt "$PAK/licenses/curl-ISC.txt"
cp core/ext/mbedtls/LICENSE "$PAK/licenses/mbedtls-Apache-2.0-or-GPL-2.0-or-later.txt"
cp core/ext/mbedtls/tf-psa-crypto/LICENSE "$PAK/licenses/tf-psa-crypto-Apache-2.0-or-GPL-2.0-or-later.txt"
echo "package: $PAK ($(du -sh "$PAK" | cut -f1))"
# the release's file (pak.json release_filename): the pak's contents at the zip's root, as the Pak Store
# unpacks it into Emus/<platform>/PS-DEADSTATION-1.pak/ (tg5040 or h700), in a fixed order
rm -f "$PAK.zip"
python3 - "$PAK" "$PAK.zip" <<'EOF2'
import os, sys, zipfile
src, dst = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(dst, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for root, dirs, files in os.walk(src):
        dirs.sort()
        if root != src and not files and not dirs:
            z.write(root, os.path.relpath(root, src) + "/")
        for name in sorted(files):
            path = os.path.join(root, name)
            z.write(path, os.path.relpath(path, src))
EOF2
echo "package: $PAK.zip ($(du -h "$PAK.zip" | cut -f1))"
