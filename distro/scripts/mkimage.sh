#!/bin/sh
# mkimage.sh [gui|cui|gui-ja|cui-ja] - build a ready-to-flash SD card image
#
#   gui / cui        English, UTC
#   gui-ja / cui-ja  + Japanese language pack (exword-lang-ja-desktop / -console),
#                    Japanese messages and JST
#
#   partition 1  FAT32 (BOOT_PART_MIB)  UPDADN_Z.BIN, ZIMAGE, EXWORD.DTB
#   partition 2  ext4  "EXWORD_ROOT"     Alpine $ALPINE_BRANCH + exword packages
#
# Runs entirely inside an armv7 Alpine container: no loop devices, no root on
# the host (mkfs.ext4 -d and mtools fill the file systems from directories).
#
# Output: distro/out/images/<id>-<version>-<YYYYMMDD>-<HHMM>-<flavor>.img.xz (+ .sha256)
set -eu
DISTRO="$(cd "$(dirname "$0")/.." && pwd)"
. "$DISTRO/distro.conf"

FLAVOR="${1:-gui}"
case "$FLAVOR" in gui|cui|gui-ja|cui-ja) ;; *) echo "usage: $0 [gui|cui|gui-ja|cui-ja]" >&2; exit 1 ;; esac

[ -f "$DISTRO/out/repo/exword/$ALPINE_ARCH/APKINDEX.tar.gz" ] || {
    echo "no apk repository: run build-packages.sh first" >&2; exit 1; }
[ -f "$DISTRO/keys/$KEY_NAME.rsa.pub" ] || { echo "missing distro/keys/$KEY_NAME.rsa.pub" >&2; exit 1; }
. "$DISTRO/out/BUILD_INFO"
NAME="$DISTRO_ID-$DISTRO_VERSION-$BUILD_DATE-$(echo "$BUILD_TIME" | cut -c1-4)-$FLAVOR"

mkdir -p "$DISTRO/out/images"
docker run --rm --platform "linux/arm/v7" \
    -e FLAVOR="$FLAVOR" -e NAME="$NAME" \
    -e DISTRO_ID="$DISTRO_ID" -e DISTRO_VERSION="$DISTRO_VERSION" \
    -e ALPINE_BRANCH="$ALPINE_BRANCH" -e ALPINE_MIRROR="$ALPINE_MIRROR" \
    -e DISTRO_REPO_URL="$DISTRO_REPO_URL" -e KEY_NAME="$KEY_NAME" \
    -e BOOT_PART_MIB="$BOOT_PART_MIB" -e ROOT_EXTRA_MIB="$ROOT_EXTRA_MIB" \
    -v "$DISTRO/out/repo:/repo:ro" \
    -v "$DISTRO/keys/$KEY_NAME.rsa.pub:/key.rsa.pub:ro" \
    -v "$DISTRO/out/images:/images" \
    -v "$DISTRO/scripts/in-container:/scripts:ro" \
    "alpine:${ALPINE_BRANCH#v}" sh /scripts/mkimage-inner.sh

NATIVE="$(docker version --format '{{.Server.Os}}/{{.Server.Arch}}')"
docker run --rm --platform "$NATIVE" -v "$DISTRO/out/images:/images" -w /images "alpine:${ALPINE_BRANCH#v}" sh -c \
    "apk add --no-cache xz >/dev/null && xz -T0 -6 -f '$NAME.img' && sha256sum '$NAME.img.xz' > '$NAME.img.xz.sha256'"
ls -l "$DISTRO/out/images/$NAME.img.xz" "$DISTRO/out/images/$NAME.img.xz.sha256"
