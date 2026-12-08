#!/bin/sh
# build.sh - kernel -> bootloader -> apk repository -> SD images (gui, cui, gui-ja, cui-ja)
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
sh "$here/build-kernel.sh"
sh "$here/build-bootloader.sh"
sh "$here/build-packages.sh"
for flavor in ${IMAGES:-gui cui gui-ja cui-ja}; do
    sh "$here/mkimage.sh" "$flavor"
done
