#!/bin/bash
# setup_alpine_sd.sh - Install Alpine Linux (armv7) onto SD card partition 2
# for CASIO EX-word DY890 (Linux 6.12).
#
# Usage on Linux PC (after creating partition 2 on your SD card):
#   sudo bash kernel/setup_alpine_sd.sh /dev/sdX2 [--cui | --gui] [--no-chroot]
#
# Options:
#   --cui          Minimal CUI-only setup (console, Wi-Fi, ALSA)
#   --gui          Full GUI setup (Xorg + Vivante GC600 Glamor + i3wm + Stylus + GTK3 fix)
#   --no-chroot    Skip host chroot/qemu-arm pre-install (install GUI packages on EX-word later)
#   EXWORD_GUI=0|1 Environment variable alternative to --cui / --gui
#
# Partition 1 (FAT32: UPDADN_Z.BIN, ZIMAGE, EXWORD.DTB) is NOT touched.
set -euo pipefail

usage() {
    echo "Usage: sudo $0 <ext4-partition-device> [--cui | --gui] [--no-chroot]"
    echo "Example: sudo $0 /dev/sdb2 --gui   (or /dev/mmcblk0p2 --cui)"
}

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
X11_DIR="$SCRIPT_DIR/../config/x11"
# Config files and tools are shared with the distro packages (single source)
APORTS_DIR="$SCRIPT_DIR/../distro/aports"

PART=""
GUI_MODE=""
SKIP_CHROOT=0

if [ -n "${EXWORD_GUI:-}" ]; then
    case "$EXWORD_GUI" in
        1|yes|true|gui|GUI) GUI_MODE=1 ;;
        0|no|false|cui|CUI) GUI_MODE=0 ;;
        *)
            echo "Invalid EXWORD_GUI='$EXWORD_GUI' (expected 0/cui or 1/gui)" >&2
            exit 1
            ;;
    esac
fi

while [ "$#" -gt 0 ]; do
    case "$1" in
        --gui)
            GUI_MODE=1
            ;;
        --cui)
            GUI_MODE=0
            ;;
        --no-chroot)
            SKIP_CHROOT=1
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        -*)
            echo "Unknown option: $1" >&2
            usage >&2
            exit 1
            ;;
        *)
            if [ -n "$PART" ]; then
                echo "Unexpected extra argument: $1" >&2
                usage >&2
                exit 1
            fi
            PART="$1"
            ;;
    esac
    shift
done

if [ -z "$PART" ] || [ ! -b "$PART" ]; then
    usage
    exit 1
fi

if [ "$(id -u)" -ne 0 ]; then
    echo "Please run as root (sudo)."
    exit 1
fi

# --- Target device safety checks (#95) ---
# Resolve symlinks (/dev/disk/by-*, etc.) so every check below sees the real node.
PART="$(readlink -f "$PART")"
if [ ! -b "$PART" ]; then
    echo "ERROR: $PART is not a block device." >&2
    exit 1
fi
for tool in lsblk findmnt; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "ERROR: '$tool' is required for target validation (Linux only)." >&2
        exit 1
    fi
done

# whole-disk nodes underlying a device (follows partition/dm/md parents)
disks_of() {
    lsblk -nsro NAME,TYPE "$1" 2>/dev/null | awk '$2=="disk"{print $1}' | sort -u
}

if [ "$(lsblk -dno TYPE "$PART" 2>/dev/null)" != "part" ]; then
    echo "ERROR: $PART is not a partition (expected the ext4 partition, e.g. /dev/sdb2)." >&2
    echo "       Refusing to format a whole disk or other device type." >&2
    exit 1
fi

TARGET_DISKS="$(disks_of "$PART")"
if [ -z "$TARGET_DISKS" ]; then
    echo "ERROR: cannot determine the parent disk of $PART." >&2
    exit 1
fi

# Refuse if the parent disk backs the host's /, /boot*, /home, /usr, /var, /efi, or swap
for mp in / /boot /boot/efi /efi /home /usr /var; do
    src="$(findmnt -nro SOURCE --target "$mp" 2>/dev/null | head -n1 || true)"
    [ -n "$src" ] || continue
    for d in $(disks_of "$src"); do
        if printf '%s\n' "$TARGET_DISKS" | grep -qx "$d"; then
            echo "ERROR: $PART is on disk '$d', which hosts $mp of this system. Refusing." >&2
            exit 1
        fi
    done
done

# Parent disk must look like removable media (RM=1, USB transport, or MMC/SD)
PARENT_OK=0
for d in $TARGET_DISKS; do
    rm_flag="$(lsblk -dno RM "/dev/$d" 2>/dev/null | tr -d ' ')"
    tran="$(lsblk -dno TRAN "/dev/$d" 2>/dev/null | tr -d ' ')"
    case "$d" in mmcblk*) PARENT_OK=1 ;; esac
    [ "$rm_flag" = "1" ] && PARENT_OK=1
    [ "$tran" = "usb" ] && PARENT_OK=1
done
if [ "$PARENT_OK" != "1" ]; then
    echo "ERROR: parent disk of $PART ($(echo $TARGET_DISKS)) is not removable/USB/MMC. Refusing." >&2
    exit 1
fi

if [ -z "$GUI_MODE" ]; then
    echo "Select installation profile:"
    echo "  [1] CUI only (lightweight console + Wi-Fi + ALSA, max free RAM)"
    echo "  [2] GUI      (Xorg + Vivante GC600 Glamor + i3wm + Stylus + GTK3 fix)"
    read -r -p "Choice [1/2] (default: 2): " mode_ans
    case "$mode_ans" in
        1|cui|CUI)
            GUI_MODE=0
            ;;
        ""|2|gui|GUI)
            GUI_MODE=1
            ;;
        *)
            echo "Invalid choice: $mode_ans"
            exit 1
            ;;
    esac
fi

if [ "$GUI_MODE" = "1" ]; then
    PROFILE_LABEL="GUI (Xorg + Vivante GC600 Glamor + i3wm + Stylus)"
    if [ ! -d "$X11_DIR" ]; then
        echo "ERROR: X11 config directory not found: $X11_DIR" >&2
        echo "Please run this script from the ExHacked-Word repository." >&2
        exit 1
    fi
else
    PROFILE_LABEL="CUI-only (lightweight console + Wi-Fi + ALSA)"
fi

echo ""
echo "Target partition : $PART"
echo "Install profile  : $PROFILE_LABEL"
lsblk "$PART"
echo ""
read -r -p "Format $PART as ext4 and install Alpine Linux armv7 ($PROFILE_LABEL)? [y/N] " ans
case "$ans" in
    y|Y|yes|YES) ;;
    *) echo "Aborted."; exit 1 ;;
esac

# Unmount every mount of the target partition; abort if any remains (never format a mounted fs).
while IFS= read -r mp; do
    [ -n "$mp" ] || continue
    if ! umount "$mp"; then
        echo "ERROR: failed to unmount $mp ($PART). Aborting before any write." >&2
        exit 1
    fi
done < <(findmnt -nro TARGET -S "$PART" 2>/dev/null | sort -r)
if findmnt -nr -S "$PART" >/dev/null 2>&1; then
    echo "ERROR: $PART is still mounted. Aborting before any write." >&2
    exit 1
fi

echo "[1/6] Formatting $PART as ext4..."
mkfs.ext4 -F -L EXWORD_ROOT "$PART"

MNT="$(mktemp -d /tmp/exword-alpine.XXXXXX)"
# Not named TMPDIR: that variable is honoured by mktemp/tar/etc. in the chroot setup.
DL_DIR="$(mktemp -d /tmp/exword-dl.XXXXXX)"
COPIED_QEMU=""
UNMOUNT_FAILED=0

# Unmount one mount point (and anything nested below it) if it is mounted.
# Falls back to a lazy unmount; never aborts. Records failure for the exit code.
safe_umount() {
    mountpoint -q "$1" 2>/dev/null || return 0
    umount -R "$1" 2>/dev/null && return 0
    echo "WARNING: could not unmount $1 cleanly; retrying lazily" >&2
    umount -R -l "$1" 2>/dev/null && return 0
    echo "WARNING: failed to unmount $1" >&2
    UNMOUNT_FAILED=1
    return 1
}

# Idempotent; safe to call from the trap at any stage. Bind mounts of the host
# /dev, /proc, /sys are always detached BEFORE anything is removed, and the
# rootfs mount point is never deleted with rm -rf (only rmdir, which fails
# harmlessly while anything is still mounted).
cleanup() {
    local rc=$?
    trap - EXIT INT TERM
    set +e
    if [ -n "${MNT:-}" ] && [ -d "$MNT" ]; then
        if [ -n "$COPIED_QEMU" ] && [ -f "$COPIED_QEMU" ]; then
            rm -f "$COPIED_QEMU"
        fi
        safe_umount "$MNT/sys"
        safe_umount "$MNT/proc"
        safe_umount "$MNT/dev"
        sync
        safe_umount "$MNT"
        if ! mountpoint -q "$MNT" 2>/dev/null; then
            rmdir "$MNT" 2>/dev/null
        fi
    fi
    if [ -n "${DL_DIR:-}" ] && [ -d "$DL_DIR" ]; then
        rm -rf -- "$DL_DIR"
    fi
    if [ "$rc" -eq 0 ] && [ "$UNMOUNT_FAILED" -ne 0 ]; then
        exit 1
    fi
    exit "$rc"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

mount "$PART" "$MNT"

echo "[2/6] Fetching latest Alpine Linux armv7 minirootfs..."
BASE_URL="https://dl-cdn.alpinelinux.org/alpine/latest-stable/releases/armv7"
YAML="$DL_DIR/latest-releases.yaml"
if command -v curl >/dev/null 2>&1; then
    curl -fsSL "$BASE_URL/latest-releases.yaml" -o "$YAML"
else
    wget -qO "$YAML" "$BASE_URL/latest-releases.yaml"
fi

TAR_NAME="$(awk '/file: alpine-minirootfs-.*-armv7\.tar\.gz/{print $2; exit}' "$YAML")"
if [ -z "$TAR_NAME" ]; then
    echo "Failed to parse minirootfs filename from latest-releases.yaml!"
    exit 1
fi
echo "Downloading $BASE_URL/$TAR_NAME ..."
if command -v curl >/dev/null 2>&1; then
    curl -fL "$BASE_URL/$TAR_NAME" -o "$DL_DIR/$TAR_NAME"
else
    wget -O "$DL_DIR/$TAR_NAME" "$BASE_URL/$TAR_NAME"
fi

echo "[3/6] Extracting Alpine minirootfs into $MNT ..."
tar -xzf "$DL_DIR/$TAR_NAME" -C "$MNT" --numeric-owner

echo "[4/6] Configuring Alpine Linux for CASIO EX-word DY890..."
mkdir -p "$MNT"/{boot,dev,proc,sys,tmp,run,etc/init.d,etc/udhcpc,etc/profile.d,usr/local/bin}

cp "$APORTS_DIR/exword-base/hostname" "$MNT/etc/hostname"

cp "$APORTS_DIR/exword-base/hosts" "$MNT/etc/hosts"

cp "$APORTS_DIR/exword-base/resolv.conf" "$MNT/etc/resolv.conf"

# Allow root login on USB serial gadget (ttyGS0) and LCD console (tty1)
grep -q '^ttyGS0$' "$MNT/etc/securetty" 2>/dev/null || echo "ttyGS0" >> "$MNT/etc/securetty"
grep -q '^tty1$'   "$MNT/etc/securetty" 2>/dev/null || echo "tty1"   >> "$MNT/etc/securetty"

cp "$APORTS_DIR/exword-base/fstab" "$MNT/etc/fstab"

cp "$APORTS_DIR/exword-base/inittab" "$MNT/etc/inittab"

cp "$APORTS_DIR/exword-base/rcS" "$MNT/etc/init.d/rcS"
chmod +x "$MNT/etc/init.d/rcS"

cp "$APORTS_DIR/exword-base/udhcpc.script" "$MNT/etc/udhcpc/udhcpc.script"
chmod +x "$MNT/etc/udhcpc/udhcpc.script"

cp "$APORTS_DIR/exword-base/wifi" "$MNT/usr/local/bin/wifi"
chmod +x "$MNT/usr/local/bin/wifi"

cp "$APORTS_DIR/exword-base/reboot-test" "$MNT/usr/local/bin/reboot-test"
chmod +x "$MNT/usr/local/bin/reboot-test"

cp "$APORTS_DIR/exword-base/brightness" "$MNT/usr/local/bin/brightness"
chmod +x "$MNT/usr/local/bin/brightness"

cp "$APORTS_DIR/exword-base/cpu-mode" "$MNT/usr/local/bin/cpu-mode"
chmod +x "$MNT/usr/local/bin/cpu-mode"

cp "$APORTS_DIR/exword-base/exword.sh" "$MNT/etc/profile.d/exword.sh"

# Default ALSA config (auto-resamples 44.1kHz -> 48kHz for SAI0 hardware)
cp "$APORTS_DIR/exword-base/asound.conf" "$MNT/etc/asound.conf"

# Enable community repo in /etc/apk/repositories as well
sed -i 's|^#\(.*/community\)|\1|' "$MNT/etc/apk/repositories" 2>/dev/null || true

GUI_PREINSTALLED=0
if [ "$GUI_MODE" = "1" ]; then
    echo "[5/6] Deploying GUI configs (Xorg + Vivante Glamor + i3wm + GTK3 fix)..."
    mkdir -p "$MNT/etc/X11/xorg.conf.d" "$MNT/root/.config/i3" "$MNT/root/.config/mpv" \
             "$MNT/usr/local/lib" "$MNT/usr/local/src"

    cp "$X11_DIR/10-exword.conf" "$MNT/etc/X11/xorg.conf.d/10-exword.conf"
    cp "$X11_DIR/xserverrc"      "$MNT/root/.xserverrc"
    cp "$X11_DIR/xinitrc"        "$MNT/root/.xinitrc"
    cp "$X11_DIR/Xresources"     "$MNT/root/.Xresources"
    cp "$X11_DIR/i3.config"      "$MNT/root/.config/i3/config"
    cp "$X11_DIR/mpv.conf"       "$MNT/root/.config/mpv/mpv.conf"
    cp "$X11_DIR/exword-status"  "$MNT/usr/local/bin/exword-status"
    cp "$X11_DIR/glycin_fix.c"   "$MNT/usr/local/src/glycin_fix.c"

    chmod +x "$MNT/root/.xserverrc" "$MNT/root/.xinitrc" "$MNT/usr/local/bin/exword-status"

    cp "$APORTS_DIR/exword-desktop/glycin_fix.sh" "$MNT/etc/profile.d/glycin_fix.sh"

    cat > "$MNT/usr/local/bin/exword-install-gui" << 'EOF'
#!/bin/sh
set -eu
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

echo ">>> Installing Xorg + Vivante Mesa (etnaviv/kmsro) + i3wm + fonts + ALSA..."
apk add --no-cache \
    xorg-server xinit xf86-input-evdev \
    mesa-dri-gallium mesa-demos \
    i3wm dmenu xterm xsetroot xset xrdb \
    font-dejavu font-misc-misc \
    alsa-utils

if [ -f /usr/local/src/glycin_fix.c ]; then
    echo ">>> Building /usr/local/lib/libglycin_fix.so (128 MiB GTK3/glycin workaround)..."
    mkdir -p /usr/local/lib
    apk add --no-cache --virtual .exword-glycin-build gcc musl-dev
    gcc -shared -fPIC -O2 -Wall /usr/local/src/glycin_fix.c -o /usr/local/lib/libglycin_fix.so -ldl
    apk del .exword-glycin-build
fi

echo ""
echo "GUI installation complete! Start X11 on EX-word with:"
echo "  startx -- vt1"
EOF
    chmod +x "$MNT/usr/local/bin/exword-install-gui"

    if [ "$SKIP_CHROOT" = "0" ]; then
        CAN_CHROOT=0
        if chroot "$MNT" /bin/sh -c 'exit 0' >/dev/null 2>&1; then
            CAN_CHROOT=1
        elif QEMU_BIN="$(command -v qemu-arm-static 2>/dev/null || command -v qemu-arm 2>/dev/null || true)" && [ -n "$QEMU_BIN" ]; then
            cp "$QEMU_BIN" "$MNT/usr/bin/$(basename "$QEMU_BIN")"
            COPIED_QEMU="$MNT/usr/bin/$(basename "$QEMU_BIN")"
            if chroot "$MNT" /bin/sh -c 'exit 0' >/dev/null 2>&1; then
                CAN_CHROOT=1
            else
                rm -f "$COPIED_QEMU"
                COPIED_QEMU=""
            fi
        fi

        if [ "$CAN_CHROOT" = "1" ]; then
            echo ">>> ARMv7 chroot available on host — pre-installing Alpine GUI packages now..."
            mount --rbind /dev "$MNT/dev"
            mount --make-rslave "$MNT/dev"
            mount -t proc proc "$MNT/proc"
            mount -t sysfs sysfs "$MNT/sys"
            chroot "$MNT" /usr/local/bin/exword-install-gui
            safe_umount "$MNT/sys"
            safe_umount "$MNT/proc"
            safe_umount "$MNT/dev" || { echo "ERROR: cannot detach chroot mounts" >&2; exit 1; }
            if [ -n "$COPIED_QEMU" ] && [ -f "$COPIED_QEMU" ]; then
                rm -f "$COPIED_QEMU"
                COPIED_QEMU=""
            fi
            GUI_PREINSTALLED=1
        else
            echo ">>> Note: ARMv7 chroot (qemu-user-static) is not available on this host."
            echo "    All X11/i3wm configs and /usr/local/bin/exword-install-gui have been copied."
            echo "    After booting EX-word and connecting Wi-Fi, run: exword-install-gui"
        fi
    else
        echo ">>> --no-chroot specified; skipped host package pre-installation."
        echo "    After booting EX-word and connecting Wi-Fi, run: exword-install-gui"
    fi
else
    echo "[5/6] CUI-only profile selected (skipping GUI configuration)."
fi

echo "[6/6] Syncing and unmounting..."
sync
echo ""
echo "DONE! Alpine Linux (armv7) installed onto $PART [$PROFILE_LABEL]."
if [ "$GUI_MODE" = "1" ]; then
    echo "Make sure ZIMAGE on partition 1 (FAT32) was built with EXWORD_GUI=1 (default)."
    if [ "$GUI_PREINSTALLED" = "1" ]; then
        echo "GUI packages are already installed! After booting EX-word, run: startx -- vt1"
    else
        echo "After booting EX-word, connect Wi-Fi and run: exword-install-gui"
        echo "Then launch the desktop with: startx -- vt1"
    fi
else
    echo "Tip: You can build a lighter kernel with EXWORD_GUI=0 (no DRM/CMA) for max free RAM."
fi
echo "Boot EX-word via TEST MENU -> OS UPDATE!"
