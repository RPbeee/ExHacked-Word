#!/bin/sh
# Runs inside alpine (armv7) for mkimage.sh
set -eu
apk add --no-cache e2fsprogs dosfstools mtools sfdisk >/dev/null

ROOT=/tmp/rootfs
BOOTSTAGE=/tmp/boot
mkdir -p "$ROOT/etc/apk/keys" "$BOOTSTAGE"

# --- 1. root file system ---------------------------------------------------
cp /etc/apk/keys/* "$ROOT/etc/apk/keys/"
cp /key.rsa.pub "$ROOT/etc/apk/keys/$KEY_NAME.rsa.pub"
cat > /tmp/repositories <<EOT
$ALPINE_MIRROR/$ALPINE_BRANCH/main
$ALPINE_MIRROR/$ALPINE_BRANCH/community
/repo/exword
EOT

case "$FLAVOR" in
    gui)    EXTRA="linux-exword exword-desktop" ;;
    cui)    EXTRA="linux-exword-cui" ;;
    gui-ja) EXTRA="linux-exword exword-desktop exword-lang-ja-desktop" ;;
    cui-ja) EXTRA="linux-exword-cui exword-lang-ja-console" ;;
esac

# Same base set as alpine-minirootfs, plus the exword packages
apk add --root "$ROOT" --initdb --repositories-file /tmp/repositories --no-cache \
    alpine-baselayout alpine-keys alpine-release apk-tools busybox busybox-binsh \
    musl-utils libc-utils ca-certificates-bundle ssl_client \
    exword-base exword-bootloader $EXTRA

# Repositories the device itself will use
{
    echo "$ALPINE_MIRROR/$ALPINE_BRANCH/main"
    echo "$ALPINE_MIRROR/$ALPINE_BRANCH/community"
    if [ -n "$DISTRO_REPO_URL" ]; then
        echo "$DISTRO_REPO_URL"
    else
        echo "# $DISTRO_ID repository not published yet"
    fi
} > "$ROOT/etc/apk/repositories"
rm -rf "$ROOT/var/cache/apk"/*

# First boot (exword-firstboot / profile.d): grow root to the SD card, ask for a root password
mkdir -p "$ROOT/etc/exword/firstboot"
touch "$ROOT/etc/exword/firstboot/resize-rootfs" "$ROOT/etc/exword/firstboot/set-root-password"

# --- 2. boot partition contents (what exword-update-boot would copy) ---------
case "$FLAVOR" in cui*) kdir=cui ;; *) kdir=gui ;; esac
cp "$ROOT/usr/share/linux-exword/$kdir/ZIMAGE" "$ROOT/usr/share/linux-exword/$kdir/EXWORD.DTB" \
   "$ROOT/usr/share/exword-bootloader/UPDADN_Z.BIN" "$BOOTSTAGE/"

# --- 3. file system images ---------------------------------------------------
MIB=1048576
used_kib=$(du -sk "$ROOT" | cut -f1)
root_mib=$(( (used_kib * 12 / 10) / 1024 + ROOT_EXTRA_MIB ))

truncate -s "$((BOOT_PART_MIB * MIB))" /tmp/boot.img
mkfs.vfat -F 32 -n EXWORD_BOOT /tmp/boot.img >/dev/null
mcopy -i /tmp/boot.img "$BOOTSTAGE"/* ::

mkfs.ext4 -q -F -L EXWORD_ROOT -d "$ROOT" /tmp/root.img "${root_mib}M"

# --- 4. disk image (MBR, 1 MiB aligned) ----------------------------------------
img="/tmp/$NAME.img"
total_mib=$((1 + BOOT_PART_MIB + root_mib))
truncate -s "$((total_mib * MIB))" "$img"
sfdisk -q "$img" <<EOT
label: dos
start=1MiB, size=${BOOT_PART_MIB}MiB, type=c
start=$((1 + BOOT_PART_MIB))MiB, type=83
EOT
dd if=/tmp/boot.img of="$img" bs=1M seek=1 conv=notrunc status=none
dd if=/tmp/root.img of="$img" bs=1M seek=$((1 + BOOT_PART_MIB)) conv=notrunc status=none

echo ">>> $NAME.img: ${total_mib} MiB (boot ${BOOT_PART_MIB} MiB, root ${root_mib} MiB, rootfs $((used_kib / 1024)) MiB used)"
# Compressed by mkimage.sh in a native container: xz under armv7 emulation is very slow
mv "$img" /images/
