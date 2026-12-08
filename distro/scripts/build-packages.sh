#!/bin/sh
# build-packages.sh - build the signed apk repository with abuild in an armv7
# Alpine container (Docker + qemu binfmt on non-ARM32 hosts).
#
# Needs distro/out/kernel/{gui,cui}/ (build-kernel.sh) and distro/out/boot/
# (build-bootloader.sh). The signing key is created on first use in
# distro/keys/ (git-ignored): keep the .rsa private, publish the .rsa.pub.
#
# Output: distro/out/repo/exword/armv7/*.apk + APKINDEX.tar.gz
set -eu
DISTRO="$(cd "$(dirname "$0")/.." && pwd)"
REPO="$(cd "$DISTRO/.." && pwd)"
. "$DISTRO/distro.conf"

WORK="$DISTRO/out/work"
for f in "$DISTRO"/out/kernel/gui/ZIMAGE "$DISTRO"/out/kernel/cui/ZIMAGE "$DISTRO"/out/boot/UPDADN_Z.BIN; do
    [ -f "$f" ] || { echo "missing $f: run build-kernel.sh / build-bootloader.sh first" >&2; exit 1; }
done

# Stage a work tree laid out as <work>/{distro.conf,exword/<pkg>} so that the
# APKBUILDs find ../../distro.conf and abuild names the repository "exword".
rm -rf "$WORK"
mkdir -p "$WORK/exword" "$DISTRO/keys" "$DISTRO/out/repo"
cp "$DISTRO/distro.conf" "$WORK/"

# Build stamp (UTC) -> apk versions, os-release and image names (see distro.conf)
epoch="${SOURCE_DATE_EPOCH:-$(date -u +%s)}"
stamp="$(date -u -d "@$epoch" +%Y%m%d.%H%M%S 2>/dev/null || date -u -r "$epoch" +%Y%m%d.%H%M%S)"
BUILD_DATE="${stamp%.*}"
BUILD_TIME="${stamp#*.}"
BUILD_REL="$(echo "$BUILD_TIME" | sed 's/^0*//')"
BUILD_REV="$(git -C "$REPO" describe --always --dirty --abbrev=10 2>/dev/null || echo unknown)"
cat > "$DISTRO/out/BUILD_INFO" <<EOT
BUILD_DATE="$BUILD_DATE"
BUILD_TIME="$BUILD_TIME"
BUILD_REL="${BUILD_REL:-0}"
BUILD_REV="$BUILD_REV"
EOT
cat "$DISTRO/out/BUILD_INFO" >> "$WORK/distro.conf"
echo ">>> Build stamp: $BUILD_DATE.$BUILD_TIME ($BUILD_REV)"
cp -R "$DISTRO"/aports/* "$WORK/exword/"
for flavor in gui cui; do
    cp "$DISTRO/out/kernel/$flavor/ZIMAGE" "$WORK/exword/linux-exword/$flavor-ZIMAGE"
    cp "$DISTRO/out/kernel/$flavor/EXWORD.DTB" "$WORK/exword/linux-exword/$flavor-EXWORD.DTB"
done
cp "$DISTRO/out/boot/UPDADN_Z.BIN" "$WORK/exword/exword-bootloader/"
for f in 10-exword.conf xserverrc xinitrc Xresources i3.config mpv.conf exword-status glycin_fix.c; do
    cp "$REPO/config/x11/$f" "$WORK/exword/exword-desktop/"
done

docker run --rm --platform "linux/arm/v7" \
    -e KEY_NAME="$KEY_NAME" -e PACKAGER="$PACKAGER" \
    -e PACKAGES="${PACKAGES:-exword-base exword-bootloader linux-exword exword-desktop yaft exword-lang-ja exword-lang-ja-console exword-lang-ja-desktop}" \
    -v "$WORK:/work" \
    -v "$DISTRO/keys:/keys" \
    -v "$DISTRO/out/repo:/repo" \
    -v "$DISTRO/scripts/in-container:/scripts:ro" \
    "alpine:${ALPINE_BRANCH#v}" sh /scripts/abuild-all.sh
