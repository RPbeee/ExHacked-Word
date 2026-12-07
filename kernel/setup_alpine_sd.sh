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

umount "$PART" 2>/dev/null || true

echo "[1/6] Formatting $PART as ext4..."
mkfs.ext4 -F -L EXWORD_ROOT "$PART"

MNT="$(mktemp -d /tmp/exword-alpine.XXXXXX)"
TMPDIR="$(mktemp -d /tmp/exword-dl.XXXXXX)"
CHROOT_MOUNTED=0
COPIED_QEMU=""
cleanup() {
    if [ -n "$COPIED_QEMU" ] && [ -f "$COPIED_QEMU" ]; then
        rm -f "$COPIED_QEMU" || true
    fi
    if [ "$CHROOT_MOUNTED" = "1" ]; then
        umount "$MNT/dev" 2>/dev/null || true
        umount "$MNT/proc" 2>/dev/null || true
        umount "$MNT/sys" 2>/dev/null || true
        CHROOT_MOUNTED=0
    fi
    sync
    umount "$MNT" 2>/dev/null || true
    rmdir "$MNT" 2>/dev/null || true
    rm -rf "$TMPDIR"
}
trap cleanup EXIT

mount "$PART" "$MNT"

echo "[2/6] Fetching latest Alpine Linux armv7 minirootfs..."
BASE_URL="https://dl-cdn.alpinelinux.org/alpine/latest-stable/releases/armv7"
YAML="$TMPDIR/latest-releases.yaml"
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
    curl -fL "$BASE_URL/$TAR_NAME" -o "$TMPDIR/$TAR_NAME"
else
    wget -O "$TMPDIR/$TAR_NAME" "$BASE_URL/$TAR_NAME"
fi

echo "[3/6] Extracting Alpine minirootfs into $MNT ..."
tar -xzf "$TMPDIR/$TAR_NAME" -C "$MNT" --numeric-owner

echo "[4/6] Configuring Alpine Linux for CASIO EX-word DY890..."
mkdir -p "$MNT"/{boot,dev,proc,sys,tmp,run,etc/init.d,etc/udhcpc,etc/profile.d,usr/local/bin}

echo "exword-dy890" > "$MNT/etc/hostname"

cat > "$MNT/etc/hosts" << 'EOF'
127.0.0.1	localhost exword-dy890
::1		localhost exword-dy890
EOF

cat > "$MNT/etc/resolv.conf" << 'EOF'
nameserver 1.1.1.1
nameserver 8.8.8.8
EOF

# Allow root login on USB serial gadget (ttyGS0) and LCD console (tty1)
grep -q '^ttyGS0$' "$MNT/etc/securetty" 2>/dev/null || echo "ttyGS0" >> "$MNT/etc/securetty"
grep -q '^tty1$'   "$MNT/etc/securetty" 2>/dev/null || echo "tty1"   >> "$MNT/etc/securetty"

cat > "$MNT/etc/fstab" << 'EOF'
/dev/mmcblk0p2	/	ext4	defaults,noatime	0 1
/dev/mmcblk0p1	/boot	vfat	defaults,noatime,nofail	0 0
proc		/proc	proc	defaults		0 0
sysfs		/sys	sysfs	defaults		0 0
devpts		/dev/pts devpts	gid=5,mode=620		0 0
tmpfs		/tmp	tmpfs	defaults,size=32M	0 0
tmpfs		/run	tmpfs	defaults,size=8M	0 0
tmpfs		/dev/shm tmpfs	defaults,size=16M	0 0
EOF

cat > "$MNT/etc/inittab" << 'EOF'
::sysinit:/etc/init.d/rcS
tty1::respawn:/sbin/getty 38400 tty1 linux
ttyGS0::respawn:/sbin/getty -L 115200 ttyGS0 vt100
::ctrlaltdel:/sbin/reboot
::shutdown:/sbin/hwclock -w
::shutdown:/bin/umount -a -r
EOF

cat > "$MNT/etc/init.d/rcS" << 'EOF'
#!/bin/sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

mount -t proc proc /proc 2>/dev/null || true
mount -t sysfs sysfs /sys 2>/dev/null || true
mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
mkdir -p /dev/pts /dev/shm /run /tmp /boot
mount -t devpts devpts /dev/pts 2>/dev/null || true
mount -t tmpfs -o size=16M tmpfs /dev/shm 2>/dev/null || true
mount -t tmpfs -o size=8M tmpfs /run 2>/dev/null || true
mount -t tmpfs -o size=32M tmpfs /tmp 2>/dev/null || true
mount -o remount,rw / 2>/dev/null || true
mount -t vfat -o noatime /dev/mmcblk0p1 /boot 2>/dev/null || true

# Enable compressed RAM swap (zram0, LZ4, zero microSD wear)
if [ -b /dev/zram0 ] && [ -d /sys/block/zram0 ]; then
    echo lz4 > /sys/block/zram0/comp_algorithm 2>/dev/null || true
    echo 96M > /sys/block/zram0/disksize 2>/dev/null || true
    mkswap /dev/zram0 >/dev/null 2>&1 && swapon -p 100 /dev/zram0 2>/dev/null || true
    echo 0  > /proc/sys/vm/page-cluster 2>/dev/null || true
    echo 60 > /proc/sys/vm/swappiness   2>/dev/null || true
fi

# Enable disk swapfile as lower-priority fallback if created manually
[ -f /swapfile ] && swapon -p 10 /swapfile 2>/dev/null || true

hostname -F /etc/hostname 2>/dev/null || hostname exword-dy890
ip link set lo up 2>/dev/null || ifconfig lo 127.0.0.1 up 2>/dev/null || true

# Quiet console kernel logs
echo 4 > /proc/sys/kernel/printk 2>/dev/null || true

# Auto-connect saved Wi-Fi profile in background if /etc/wifi.conf exists
if [ -f /etc/wifi.conf ] && [ -d /sys/class/net/wlan0 ]; then
    (
        sleep 1
        . /etc/wifi.conf
        if [ -n "${WIFI_SSID:-}" ]; then
            /usr/local/bin/wifi connect "$WIFI_SSID" "${WIFI_PASS:-}" >/tmp/wifi-boot.log 2>&1 || true
        fi
    ) &
fi

# Start sshd automatically if installed
if [ -x /usr/sbin/sshd ]; then
    [ -f /etc/ssh/ssh_host_ed25519_key ] || ssh-keygen -A >/dev/null 2>&1
    /usr/sbin/sshd 2>/dev/null || true
fi

echo "" > /dev/tty1
echo "====================================================" > /dev/tty1
echo "  Alpine Linux (armv7) on CASIO EX-word DY890"       > /dev/tty1
echo "  Login: root (no password initially; run passwd)"   > /dev/tty1
echo "  Wi-Fi: wifi scan / wifi connect <SSID> <PASS>"    > /dev/tty1
echo "         wifi save <SSID> <PASS>  (auto on boot)"   > /dev/tty1
if [ -x /usr/bin/startx ]; then
    echo "  GUI:   startx -- vt1  (Xorg + i3wm + Vivante)" > /dev/tty1
elif [ -x /usr/local/bin/exword-install-gui ]; then
    echo "  GUI:   connect Wi-Fi, then run: exword-install-gui" > /dev/tty1
fi
echo "====================================================" > /dev/tty1
EOF
chmod +x "$MNT/etc/init.d/rcS"

cat > "$MNT/etc/udhcpc/udhcpc.script" << 'EOF'
#!/bin/sh
case "$1" in
    deconfig)
        ip addr flush dev "$interface" 2>/dev/null || true
        ip link set "$interface" up
        ;;
    bound|renew)
        ip addr flush dev "$interface" 2>/dev/null || true
        if [ -n "$subnet" ]; then
            ifconfig "$interface" "$ip" netmask "$subnet" up
        else
            ip addr add "$ip/24" dev "$interface"
            ip link set "$interface" up
        fi
        if [ -n "$router" ]; then
            for r in $router; do
                route del default 2>/dev/null || true
                route add default gw "$r" dev "$interface" 2>/dev/null || true
                break
            done
        fi
        if [ -n "$dns" ]; then
            : > /etc/resolv.conf
            for d in $dns; do
                echo "nameserver $d" >> /etc/resolv.conf
            done
        fi
        echo "DHCP bound: $interface IP=$ip GW=$router DNS=$dns"
        ;;
esac
EOF
chmod +x "$MNT/etc/udhcpc/udhcpc.script"

cat > "$MNT/usr/local/bin/wifi" << 'EOF'
#!/bin/sh
SYS=/sys/class/net/wlan0
if [ ! -d "$SYS" ]; then
    echo "wlan0 not found! Check: dmesg | grep -i winc"
    exit 1
fi
sync_time() {
    echo "Syncing system clock via NTP (needed for HTTPS/apk)..."
    ntpd -n -q -p pool.ntp.org 2>/dev/null || ntpd -n -q -p time.cloudflare.com 2>/dev/null || true
    date
}
case "$1" in
    status|"")
        cat "$SYS/winc_status"
        ip addr show wlan0
        ;;
    scan)
        echo "Scanning 2.4GHz Wi-Fi..."
        echo 1 > "$SYS/winc_scan"
        i=0
        while [ "$i" -lt 24 ]; do
            usleep 500000 2>/dev/null || sleep 1
            if ! grep -q '^# scanning' "$SYS/winc_scan"; then
                break
            fi
            i=$((i + 1))
        done
        cat "$SYS/winc_scan"
        ;;
    connect)
        if [ -z "${2:-}" ]; then
            echo "Usage: wifi connect <SSID> [PASSWORD]"
            exit 1
        fi
        ip link set wlan0 up
        if [ -n "${3:-}" ]; then
            echo "$2 $3" > "$SYS/winc_connect"
        else
            echo "$2" > "$SYS/winc_connect"
        fi
        echo "Connecting to '$2'..."
        i=0
        while [ "$i" -lt 15 ]; do
            if grep -q "link=UP" "$SYS/winc_status"; then
                echo "Connected! Running DHCP..."
                udhcpc -i wlan0 -n -q -t 5 -s /etc/udhcpc/udhcpc.script && sync_time
                exit $?
            fi
            sleep 1
            i=$((i + 1))
        done
        echo "Timed out waiting for link=UP. Check dmesg."
        cat "$SYS/winc_status"
        exit 1
        ;;
    save)
        if [ -z "${2:-}" ]; then
            echo "Usage: wifi save <SSID> [PASSWORD]"
            exit 1
        fi
        cat > /etc/wifi.conf << WEOF
WIFI_SSID='$2'
WIFI_PASS='${3:-}'
WEOF
        chmod 600 /etc/wifi.conf
        echo "Saved Wi-Fi config to /etc/wifi.conf (will auto-connect on boot)."
        ;;
    dhcp)
        ip link set wlan0 up
        udhcpc -i wlan0 -n -q -t 5 -s /etc/udhcpc/udhcpc.script && sync_time
        ;;
    disconnect)
        echo disconnect > "$SYS/winc_connect"
        echo "Disconnecting..."
        ;;
    *)
        echo "Usage: wifi {status|scan|connect <SSID> [PASS]|save <SSID> [PASS]|dhcp|disconnect}"
        exit 1
        ;;
esac
EOF
chmod +x "$MNT/usr/local/bin/wifi"

cat > "$MNT/usr/local/bin/reboot-test" << 'EOF'
#!/bin/sh
# Reboot EX-word directly into TEST MENU without holding any key combo!
if [ -w /sys/class/power_supply/exword-battery/reboot_mode ]; then
    echo test > /sys/class/power_supply/exword-battery/reboot_mode
fi
exec reboot "$@"
EOF
chmod +x "$MNT/usr/local/bin/reboot-test"

cat > "$MNT/usr/local/bin/brightness" << 'EOF'
#!/bin/sh
# Adjust EX-word LCD backlight (0..255, +/-, sleep/wake)
BL=/sys/class/backlight/exword-backlight
[ -d "$BL" ] || { echo "backlight not available"; exit 1; }
cur=$(cat "$BL/brightness")
case "${1:-}" in
    "")
        echo "brightness=$cur/$(cat "$BL/max_brightness") bl_power=$(cat "$BL/bl_power")"
        ;;
    +|up)
        n=$((cur + 25)); [ "$n" -gt 255 ] && n=255
        echo "$n" > "$BL/brightness"
        ;;
    -|down)
        n=$((cur - 25)); [ "$n" -lt 1 ] && n=1
        echo "$n" > "$BL/brightness"
        ;;
    sleep|off)
        echo 4 > "$BL/bl_power"
        ;;
    wake|on)
        echo 0 > "$BL/bl_power"
        ;;
    *)
        echo "$1" > "$BL/brightness"
        ;;
esac
EOF
chmod +x "$MNT/usr/local/bin/brightness"

cat > "$MNT/usr/local/bin/cpu-mode" << 'EOF'
#!/bin/sh
# Switch EX-word A7 CPU power profile:
#   eco    : RUN-mode ondemand (327.7 <-> 475.2 MHz @ 1.00V, ~64% lower active CPU power)
#   low    : powersave locked at 327.7 MHz @ 1.00V
#   turbo  : userspace locked at 720 MHz @ 1.125V HSRUN
CPU=/sys/devices/system/cpu/cpu0/cpufreq
[ -d "$CPU" ] || { echo "cpufreq not available"; exit 1; }
case "${1:-status}" in
    eco)
        echo 475200 > "$CPU/scaling_max_freq"
        echo ondemand > "$CPU/scaling_governor"
        echo "CPU mode: eco (ondemand 327.7-475.2 MHz @ 1.00V)"
        ;;
    low|powersave)
        echo 475200 > "$CPU/scaling_max_freq"
        echo powersave > "$CPU/scaling_governor"
        echo "CPU mode: low (powersave 327.7 MHz @ 1.00V)"
        ;;
    turbo|max)
        echo userspace > "$CPU/scaling_governor"
        echo 720000 > "$CPU/scaling_max_freq"
        echo 720000 > "$CPU/scaling_setspeed"
        echo "CPU mode: turbo (720 MHz @ 1.125V HSRUN)"
        ;;
    toggle)
        cur=$(cat "$CPU/scaling_cur_freq")
        if [ "$cur" -gt 500000 ]; then
            exec "$0" eco
        else
            exec "$0" turbo
        fi
        ;;
    status|*)
        echo "gov=$(cat "$CPU/scaling_governor") cur=$(cat "$CPU/scaling_cur_freq")kHz max=$(cat "$CPU/scaling_max_freq")kHz"
        ;;
esac
EOF
chmod +x "$MNT/usr/local/bin/cpu-mode"

cat > "$MNT/etc/profile.d/exword.sh" << 'EOF'
export PS1='exword:\w# '
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
EOF

# Default ALSA config (auto-resamples 44.1kHz -> 48kHz for SAI0 hardware)
cat > "$MNT/etc/asound.conf" << 'EOF'
pcm.!default {
    type plug
    slave.pcm "hw:0,0"
}
ctl.!default {
    type hw
    card 0
}
EOF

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

    cat > "$MNT/etc/profile.d/glycin_fix.sh" << 'EOF'
if [ -f /usr/local/lib/libglycin_fix.so ]; then
    case ":${LD_PRELOAD:-}:" in
        *:/usr/local/lib/libglycin_fix.so:*) ;;
        *) export LD_PRELOAD="/usr/local/lib/libglycin_fix.so${LD_PRELOAD:+:$LD_PRELOAD}" ;;
    esac
fi
EOF

    cat > "$MNT/usr/local/bin/exword-install-gui" << 'EOF'
#!/bin/sh
set -eu
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

echo ">>> Installing Xorg + Vivante Mesa (etnaviv/kmsro) + i3wm + fonts + ALSA..."
apk add --no-cache \
    xorg-server xinit xf86-input-evdev \
    mesa-dri-gallium mesa-demos \
    i3wm dmenu xterm xsetroot \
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
            mount --bind /dev "$MNT/dev"
            mount -t proc proc "$MNT/proc"
            mount -t sysfs sysfs "$MNT/sys"
            CHROOT_MOUNTED=1
            chroot "$MNT" /usr/local/bin/exword-install-gui
            umount "$MNT/dev"
            umount "$MNT/proc"
            umount "$MNT/sys"
            CHROOT_MOUNTED=0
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
