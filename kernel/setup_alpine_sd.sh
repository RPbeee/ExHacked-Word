#!/bin/bash
# setup_alpine_sd.sh - Install Alpine Linux (armv7) onto SD card partition 2
# for CASIO EX-word DY890 (Linux 6.12).
#
# Usage on Kubuntu (after creating partition 2 on your SD card):
#   sudo bash setup_alpine_sd.sh /dev/sdX2      # or /dev/mmcblk0p2
#
# Partition 1 (FAT32: EXUPDATE.bin, ZIMAGE, EXWORD.DTB) is NOT touched.
set -euo pipefail

PART="${1:-}"
if [ -z "$PART" ] || [ ! -b "$PART" ]; then
    echo "Usage: sudo $0 <ext4-partition-device>"
    echo "Example: sudo $0 /dev/sdb2  (or /dev/mmcblk0p2)"
    exit 1
fi

if [ "$(id -u)" -ne 0 ]; then
    echo "Please run as root (sudo)."
    exit 1
fi

echo "Target partition: $PART"
lsblk "$PART"
echo ""
read -r -p "Format $PART as ext4 and install Alpine Linux armv7? [y/N] " ans
case "$ans" in
    y|Y|yes|YES) ;;
    *) echo "Aborted."; exit 1 ;;
esac

umount "$PART" 2>/dev/null || true

echo "[1/5] Formatting $PART as ext4..."
mkfs.ext4 -F -L EXWORD_ROOT "$PART"

MNT="$(mktemp -d /tmp/exword-alpine.XXXXXX)"
TMPDIR="$(mktemp -d /tmp/exword-dl.XXXXXX)"
cleanup() {
    sync
    umount "$MNT" 2>/dev/null || true
    rmdir "$MNT" 2>/dev/null || true
    rm -rf "$TMPDIR"
}
trap cleanup EXIT

mount "$PART" "$MNT"

echo "[2/5] Fetching latest Alpine Linux armv7 minirootfs..."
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

echo "[3/5] Extracting Alpine minirootfs into $MNT ..."
tar -xzf "$TMPDIR/$TAR_NAME" -C "$MNT" --numeric-owner

echo "[4/5] Configuring Alpine Linux for CASIO EX-word DY890..."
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

# Enable swapfile if created later
[ -f /swapfile ] && swapon /swapfile 2>/dev/null || true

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

cat > "$MNT/etc/profile.d/exword.sh" << 'EOF'
export PS1='exword:\w# '
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
EOF

# Enable community repo in /etc/apk/repositories as well
sed -i 's|^#\(.*/community\)|\1|' "$MNT/etc/apk/repositories" 2>/dev/null || true

echo "[5/5] Syncing and unmounting..."
sync
echo ""
echo "DONE! Alpine Linux (armv7) installed onto $PART."
echo "Make sure ZIMAGE on partition 1 (FAT32) is updated, then boot EX-word!"
