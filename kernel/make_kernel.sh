#!/bin/bash
set -euo pipefail

case "${EXWORD_GUI:-1}" in
    1|yes|true|gui|GUI)
        EXWORD_GUI_ENABLED=1
        echo ">>> Kernel build profile: GUI (DRM/KMS + Vivante etnaviv GPU + ROHM touchscreen + namespaces/seccomp)"
        ;;
    0|no|false|cui|CUI)
        EXWORD_GUI_ENABLED=0
        echo ">>> Kernel build profile: CUI-only (lightweight fbdev + no DRM/GPU/CMA reservation)"
        ;;
    *)
        echo "Invalid EXWORD_GUI='${EXWORD_GUI}' (expected 0/cui or 1/gui)" >&2
        exit 1
        ;;
esac

SRC=/build/linux-6.12
OBJ=/build/obj-exword
INITRAMFS=/build/initramfs
OUT=/out

rm -rf "$INITRAMFS"
mkdir -p "$OBJ" "$INITRAMFS"/{bin,sbin,usr/bin,usr/sbin,dev,proc,sys,mnt,tmp,etc} "$OUT"

# 1. Build BusyBox (armhf static) initramfs with all applets + USB serial shell on /dev/ttyGS0
cp /bin/busybox "$INITRAMFS/bin/busybox"
chmod +x "$INITRAMFS/bin/busybox"
for cmd in sh ash echo cat ls uname free mount umount sleep usleep dmesg head tail grep ps top \
           mkdir rmdir rm cp mv ln chmod df du find vi less more clear stty getty cttyhack \
           setsid tr tty devmem sed awk cut wc sort uniq expr seq test [ switch_root \
           hexdump dd sync poweroff reboot id whoami hostname date uptime fbset \
           ip ifconfig route arp ping wget udhcpc nslookup nc telnet netstat; do
    ln -sf busybox "$INITRAMFS/bin/$cmd"
done

cat > "$INITRAMFS/etc/udhcpc.script" << 'EOF'
#!/bin/sh
# busybox udhcpc hook. IPv6 is left untouched (only IPv4 is flushed).
case "$1" in
    deconfig)
        ip -4 addr flush dev "$interface" 2>/dev/null || true
        ip -4 route flush default dev "$interface" 2>/dev/null || true
        ip link set "$interface" up
        ;;
    bound|renew)
        [ "$1" = bound ] && ip -4 addr flush dev "$interface" 2>/dev/null
        ip addr replace "$ip/${mask:-24}" ${broadcast:+broadcast "$broadcast"} dev "$interface"
        ip link set "$interface" up
        if [ -n "$router" ]; then
            # drop stale default routes via this interface, then add the new one
            while ip -4 route del default dev "$interface" 2>/dev/null; do :; done
            for r in $router; do
                ip route replace default via "$r" dev "$interface"
                break
            done
        fi
        if [ -n "$dns" ]; then
            {
                [ -n "$domain" ] && echo "search $domain"
                for d in $dns; do
                    echo "nameserver $d"
                done
            } > /etc/resolv.conf.udhcpc.$$ && mv /etc/resolv.conf.udhcpc.$$ /etc/resolv.conf
        fi
        echo "DHCP $1: $interface IP=$ip GW=$router DNS=$dns"
        ;;
    leasefail|nak)
        # keep the existing configuration; udhcpc retries on its own
        ;;
esac
EOF
chmod +x "$INITRAMFS/etc/udhcpc.script"

cat > "$INITRAMFS/bin/wifi" << 'EOF'
#!/bin/sh
SYS=/sys/class/net/wlan0
if [ ! -d "$SYS" ]; then
    echo "wlan0 not found! Check: dmesg | grep -i winc"
    exit 1
fi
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
        if [ -z "$2" ]; then
            echo "Usage: wifi connect <SSID> [PASSWORD]"
            exit 1
        fi
        ip link set wlan0 up
        if [ -n "$3" ]; then
            echo "$2 $3" > "$SYS/winc_connect"
        else
            echo "$2" > "$SYS/winc_connect"
        fi
        echo "Connecting to '$2'..."
        i=0
        while [ "$i" -lt 15 ]; do
            if grep -q "link=UP" "$SYS/winc_status"; then
                echo "Connected! Running DHCP..."
                udhcpc -i wlan0 -n -q -t 5 -s /etc/udhcpc.script
                exit $?
            fi
            sleep 1
            i=$((i + 1))
        done
        echo "Timed out waiting for link=UP. Check dmesg."
        cat "$SYS/winc_status"
        exit 1
        ;;
    dhcp)
        ip link set wlan0 up
        udhcpc -i wlan0 -n -q -t 5 -s /etc/udhcpc.script
        ;;
    disconnect)
        echo disconnect > "$SYS/winc_connect"
        echo "Disconnecting..."
        ;;
    *)
        echo "Usage: wifi {status|scan|connect <SSID> [PASS]|dhcp|disconnect}"
        exit 1
        ;;
esac
EOF
chmod +x "$INITRAMFS/bin/wifi"

cat > "$INITRAMFS/etc/profile" << 'EOF'
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PS1='exword:\w# '
export TERM=vt100
EOF

cat > "$INITRAMFS/init" << 'EOF'
#!/bin/sh
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev 2>/dev/null || true
mount -t tmpfs none /tmp
hostname exword-dy890
ip link set lo up 2>/dev/null || true

# Print nice boot summary to fbcon (/dev/tty0)
if [ -c /dev/tty0 ]; then
    OUT_TTY=/dev/tty0
else
    OUT_TTY=/dev/kmsg
fi

{
    echo ""
    echo "===================================================="
    echo "  ExHacked-Word (CASIO EX-word DY890) - Linux 6.12"
    echo "===================================================="
    echo "KERNEL : $(uname -a)"
    echo "MEM    : $(grep -E 'MemTotal|MemFree' /proc/meminfo | tr '\n' ' ')"
    echo "FB     : $(ls /dev/fb* 2>/dev/null || echo none)"
    echo "INPUT  : $(ls /dev/input/event* 2>/dev/null || echo none)"
    echo "WIFI   : $(cat /sys/class/net/wlan0/winc_status 2>/dev/null || echo not detected)"
    echo "USB GS : $(ls /dev/ttyGS* 2>/dev/null || echo waiting...)"
    echo "MMC    : $(ls /dev/mmc* 2>/dev/null || echo waiting...)"
    echo "----------------------------------------------------"
    echo "Wi-Fi cmds: wifi scan / wifi connect <SSID> <PASS>"
    echo "===================================================="
} > "$OUT_TTY" 2>&1

# Check for persistent rootfs on SD card partition 2 (/dev/mmcblk0p2 -> Alpine Linux)
i=0
while [ "$i" -lt 20 ]; do
    [ -b /dev/mmcblk0p2 ] && break
    usleep 200000
    i=$((i + 1))
done

if [ -b /dev/mmcblk0p2 ]; then
    mkdir -p /mnt/root
    if mount -t ext4 -o rw,noatime,nodiratime /dev/mmcblk0p2 /mnt/root 2>/dev/null; then
        if [ -x /mnt/root/sbin/init ]; then
            echo "Switching root to /dev/mmcblk0p2 (Alpine Linux)..." > "$OUT_TTY" 2>&1
            # Keep kernel loglevel quiet on tty1 once userspace starts
            echo 4 > /proc/sys/kernel/printk 2>/dev/null || true
            mkdir -p /mnt/root/dev /mnt/root/proc /mnt/root/sys
            mount --move /dev /mnt/root/dev 2>/dev/null || true
            umount /tmp 2>/dev/null || true
            umount /sys 2>/dev/null || true
            umount /proc 2>/dev/null || true
            exec switch_root /mnt/root /sbin/init
        else
            echo "Found /dev/mmcblk0p2 but no /sbin/init; falling back to initramfs." > "$OUT_TTY" 2>&1
            umount /mnt/root 2>/dev/null || true
        fi
    else
        echo "Failed to mount /dev/mmcblk0p2 as ext4; falling back to initramfs." > "$OUT_TTY" 2>&1
    fi
fi

# Fallback: Wait briefly for SD card & USB gadget ttyGS0 to appear
sleep 1
{
    echo "After 1s: MMC=$(ls /dev/mmc* 2>/dev/null | tr '\n' ' ')  USB=$(ls /dev/ttyGS* 2>/dev/null | tr '\n' ' ')"
    dmesg | grep -iE 'exword-winc|ATWINC1500|WINC1500' | tail -n 4
} > "$OUT_TTY" 2>&1

# Keep dmesg recording pr_info while keeping tty1 prompt clean
echo 4 > /proc/sys/kernel/printk 2>/dev/null || true

# Spawn interactive shell on USB CDC-ACM serial (/dev/ttyGS0) in background
(
    while true; do
        if [ -c /dev/ttyGS0 ]; then
            stty -F /dev/ttyGS0 115200 cs8 -cstopb -parenb 2>/dev/null || true
            setsid sh -c 'exec /bin/sh -l </dev/ttyGS0 >/dev/ttyGS0 2>&1' || true
            sleep 1
        else
            sleep 2
        fi
    done
) &

# Spawn interactive shell directly on EX-word LCD + physical keyboard (/dev/tty1)
while true; do
    if [ -c /dev/tty1 ]; then
        setsid sh -c 'exec /bin/sh -l </dev/tty1 >/dev/tty1 2>&1' || true
        sleep 1
    else
        sleep 2
    fi
done
EOF
chmod +x "$INITRAMFS/init"

(cd "$INITRAMFS" && find . | cpio -H newc -o --quiet) > /build/initramfs.cpio
echo "Built initramfs.cpio: $(stat -c%s /build/initramfs.cpio) bytes"

# 2. Install Ex-word early LCD console, fbdev driver, and DTS into kernel tree
cp /src_in/drivers/exword_lcdcon.c "$SRC/drivers/tty/exword_lcdcon.c"
if ! grep -q "exword_lcdcon.o" "$SRC/drivers/tty/Makefile"; then
    echo "obj-y += exword_lcdcon.o" >> "$SRC/drivers/tty/Makefile"
fi

cp /src_in/drivers/exword_fb.c "$SRC/drivers/video/fbdev/exword_fb.c"
if ! grep -q "CONFIG_FB_EXWORD" "$SRC/drivers/video/fbdev/Makefile"; then
    echo "obj-\$(CONFIG_FB_EXWORD) += exword_fb.o" >> "$SRC/drivers/video/fbdev/Makefile"
fi
if ! grep -q "config FB_EXWORD" "$SRC/drivers/video/fbdev/Kconfig"; then
    cat >> "$SRC/drivers/video/fbdev/Kconfig" << 'KCONF'

config FB_EXWORD
	bool "CASIO EX-word DY890 FlexBus MIPI-DBI LCD framebuffer"
	depends on FB
	select FB_SYSMEM_HELPERS_DEFERRED
	help
	  Framebuffer driver for CASIO EX-word DY890 864x480 FlexBus LCD.
KCONF
fi

cp /src_in/drivers/exword_drm.c "$SRC/drivers/gpu/drm/exword_drm.c"
if ! grep -q "CONFIG_DRM_EXWORD" "$SRC/drivers/gpu/drm/Makefile"; then
    sed -i '/etnaviv/i obj-$(CONFIG_DRM_EXWORD) += exword_drm.o' "$SRC/drivers/gpu/drm/Makefile"
fi
if ! grep -q "^config DRM_EXWORD$" "$SRC/drivers/gpu/drm/Kconfig"; then
    cat >> "$SRC/drivers/gpu/drm/Kconfig" << 'KCONF'

config DRM_EXWORD
	bool "CASIO EX-word DY890 FlexBus MIPI-DBI DRM/KMS display"
	depends on DRM && OF
	select DRM_KMS_HELPER
	select DRM_GEM_DMA_HELPER
	select DRM_FBDEV_EMULATION
	select BACKLIGHT_CLASS_DEVICE
	help
	  DRM/KMS display driver for CASIO EX-word DY890 864x480 FlexBus LCD
	  with PRIME/kmsro integration for Vivante etnaviv GPU.
KCONF
fi

cp /src_in/drivers/exword_mukbd.c "$SRC/drivers/input/keyboard/exword_mukbd.c"
if ! grep -q "CONFIG_KEYBOARD_EXWORD_MU" "$SRC/drivers/input/keyboard/Makefile"; then
    echo "obj-\$(CONFIG_KEYBOARD_EXWORD_MU) += exword_mukbd.o" >> "$SRC/drivers/input/keyboard/Makefile"
fi
if ! grep -q "config KEYBOARD_EXWORD_MU" "$SRC/drivers/input/keyboard/Kconfig"; then
    cat >> "$SRC/drivers/input/keyboard/Kconfig" << 'KCONF'

config KEYBOARD_EXWORD_MU
	bool "CASIO EX-word DY890 M4 MU_B Keyboard"
	depends on INPUT_KEYBOARD
	help
	  M4 MU_B keyboard/input driver for CASIO EX-word DY890.
KCONF
fi

cp /src_in/drivers/exword_touch.c "$SRC/drivers/input/touchscreen/exword_touch.c"
if ! grep -q "CONFIG_TOUCHSCREEN_EXWORD" "$SRC/drivers/input/touchscreen/Makefile"; then
    echo "obj-\$(CONFIG_TOUCHSCREEN_EXWORD) += exword_touch.o" >> "$SRC/drivers/input/touchscreen/Makefile"
fi
if ! grep -q "^config TOUCHSCREEN_EXWORD$" "$SRC/drivers/input/touchscreen/Kconfig"; then
    cat >> "$SRC/drivers/input/touchscreen/Kconfig" << 'KCONF'

config TOUCHSCREEN_EXWORD
	bool "CASIO EX-word DY890 ROHM BU21029MUV Touchscreen"
	depends on INPUT_TOUCHSCREEN
	help
	  ROHM BU21029MUV resistive touchscreen driver on LPI2C1 for CASIO EX-word DY890.
KCONF
fi

cp /src_in/drivers/exword_winc1500.c "$SRC/drivers/net/exword_winc1500.c"
if ! grep -q "CONFIG_EXWORD_WINC1500" "$SRC/drivers/net/Makefile"; then
    echo "obj-\$(CONFIG_EXWORD_WINC1500) += exword_winc1500.o" >> "$SRC/drivers/net/Makefile"
fi
if ! grep -q "config EXWORD_WINC1500" "$SRC/drivers/net/Kconfig"; then
    cat >> "$SRC/drivers/net/Kconfig" << 'KCONF'

config EXWORD_WINC1500
	bool "CASIO EX-word DY890 ATWINC1500 SPI Wi-Fi (Ethernet Bypass Mode)"
	depends on NETDEVICES && ETHERNET
	help
	  ATWINC1500 SPI Wi-Fi driver (Ethernet Bypass Mode) for CASIO EX-word DY890.
KCONF
fi

cp /src_in/drivers/exword_cpufreq.c "$SRC/drivers/cpufreq/exword_cpufreq.c"
if ! grep -q 'CONFIG_EXWORD_CPUFREQ' "$SRC/drivers/cpufreq/Makefile"; then
    echo 'obj-$(CONFIG_EXWORD_CPUFREQ) += exword_cpufreq.o' >> "$SRC/drivers/cpufreq/Makefile"
fi
if ! grep -q '^config EXWORD_CPUFREQ$' "$SRC/drivers/cpufreq/Kconfig.arm"; then
    cat >> "$SRC/drivers/cpufreq/Kconfig.arm" << 'KCONF'

config EXWORD_CPUFREQ
	bool "CASIO EX-word DY890 CPU frequency scaling"
	depends on SOC_IMX7ULP && COMMON_CLK && CPU_FREQ && EXWORD_POWER
	help
	  Select stock A7 clock rates while keeping the boot power mode and
	  voltage.
KCONF
fi

cp /src_in/drivers/exword_power.c "$SRC/drivers/power/supply/exword_power.c"
if ! grep -q 'CONFIG_EXWORD_POWER' "$SRC/drivers/power/supply/Makefile"; then
    echo 'obj-$(CONFIG_EXWORD_POWER) += exword_power.o' >> "$SRC/drivers/power/supply/Makefile"
fi
if ! grep -q '^config EXWORD_POWER$' "$SRC/drivers/power/supply/Kconfig"; then
    cat >> "$SRC/drivers/power/supply/Kconfig" << 'KCONF'

config EXWORD_POWER
	bool "CASIO EX-word DY890 Battery (LPADC1) and USB VBUS Power Supply"
	depends on SOC_IMX7ULP && POWER_SUPPLY && RTC_CLASS
	help
	  Battery voltage/capacity (LPADC1 CH13) and USB VBUS (PTB19) driver
	  for CASIO EX-word DY890.
KCONF
fi

cp /src_in/drivers/exword_audio.c "$SRC/sound/drivers/exword_audio.c"
if ! grep -q 'CONFIG_SND_EXWORD_AUDIO' "$SRC/sound/drivers/Makefile"; then
    echo 'obj-$(CONFIG_SND_EXWORD_AUDIO) += exword_audio.o' >> "$SRC/sound/drivers/Makefile"
fi
if ! grep -q '^config SND_EXWORD_AUDIO$' "$SRC/sound/drivers/Kconfig"; then
    cat >> "$SRC/sound/drivers/Kconfig" << 'KCONF'

config SND_EXWORD_AUDIO
	bool "CASIO EX-word DY890 ALSA Audio (SAI0 + eDMA0 + LPI2C3 Codec)"
	depends on SND
	select SND_PCM
	help
	  ALSA playback and mixer driver for CASIO EX-word DY890.
KCONF
fi

cp /src_in/dts/imx7ulp-exword-dy890.dts "$SRC/arch/arm/boot/dts/nxp/imx/imx7ulp-exword-dy890.dts"
if ! grep -q "imx7ulp-exword-dy890.dtb" "$SRC/arch/arm/boot/dts/nxp/imx/Makefile"; then
    echo "dtb-\$(CONFIG_SOC_IMX7ULP) += imx7ulp-exword-dy890.dtb" >> "$SRC/arch/arm/boot/dts/nxp/imx/Makefile"
fi

# Fix upstream Linux 6.12 built-in initcall order bug in phy-mxs-usb.c:
# postcore_initcall probes usbphy1 during customize_machine() BEFORE regulator_dummy_init()
# (subsys_initcall), causing NULL deref in kobject_get() inside devm_regulator_get("phy-3p0").
sed -i 's/^postcore_initcall(mxs_phy_module_init);/device_initcall(mxs_phy_module_init);/' \
    "$SRC/drivers/usb/phy/phy-mxs-usb.c"

# A failed SPLL lock must leave it gated so CPUFreq can restore its old rate.
python3 - "$SRC/drivers/clk/imx/clk-pllv4.c" <<'PY'
from pathlib import Path
import sys

source = Path(sys.argv[1])
code = source.read_text()
original = """static int clk_pllv4_prepare(struct clk_hw *hw)
{
	u32 val;
	struct clk_pllv4 *pll = to_clk_pllv4(hw);

	val = readl_relaxed(pll->base);
	val |= PLL_EN;
	writel_relaxed(val, pll->base);

	return clk_pllv4_wait_lock(pll);
}"""
replacement = """static int clk_pllv4_prepare(struct clk_hw *hw)
{
	struct clk_pllv4 *pll = to_clk_pllv4(hw);
	u32 val = readl_relaxed(pll->base);
	int ret;

	writel_relaxed(val | PLL_EN, pll->base);
	ret = clk_pllv4_wait_lock(pll);
	if (ret && !(val & PLL_EN))
		writel_relaxed(val, pll->base);

	return ret;
}"""
if replacement not in code:
    if code.count(original) != 1:
        raise SystemExit("Unexpected clk_pllv4_prepare implementation")
    source.write_text(code.replace(original, replacement, 1))
PY

# 3. Configure i.MX7ULP kernel with fbdev + fbcon + Tux logo + USB Gadget CDC-ACM
export ARCH=arm
export CROSS_COMPILE=arm-linux-gnueabihf-

make -C "$SRC" O="$OBJ" allnoconfig

"$SRC/scripts/config" --file "$OBJ/.config" \
    --enable MMU \
    --enable ARCH_MULTIPLATFORM \
    --enable ARCH_MULTI_V7 \
    --enable ARCH_MXC \
    --enable SOC_IMX7ULP \
    --enable ARM_GIC \
    --enable ARM_PATCH_PHYS_VIRT \
    --enable AUTO_ZRELADDR \
    --enable ARM_THUMB \
    --enable ARM_PATCH_IDIV \
    --disable HZ_PERIODIC \
    --enable NO_HZ_IDLE \
    --enable HIGH_RES_TIMERS \
    --enable AEABI \
    --enable VFP \
    --enable NEON \
    --enable KERNEL_GZIP \
    --enable PRINTK \
    --enable PRINTK_TIME \
    --enable EARLY_PRINTK \
    --enable BUG \
    --enable MULTIUSER \
    --enable POSIX_TIMERS \
    --enable COMPAT_32BIT_TIME \
    --enable MODULES \
    --enable MODULE_UNLOAD \
    --enable FUTEX \
    --enable EPOLL \
    --enable SIGNALFD \
    --enable TIMERFD \
    --enable EVENTFD \
    --enable AIO \
    --enable SHMEM \
    --enable SYSVIPC \
    --enable POSIX_MQUEUE \
    --enable INOTIFY_USER \
    --enable FANOTIFY \
    --enable SWAP \
    --enable BLK_DEV \
    --enable ZSMALLOC \
    --enable ZRAM \
    --enable ZRAM_BACKEND_LZ4 \
    --enable ZRAM_DEF_COMP_LZ4 \
    --enable FHANDLE \
    --enable ADVISE_SYSCALLS \
    --enable MEMBARRIER \
    --enable PROC_SYSCTL \
    --enable TTY \
    --enable VT \
    --enable VT_CONSOLE \
    --enable UNIX98_PTYS \
    --enable DEVTMPFS \
    --enable DEVTMPFS_MOUNT \
    --enable PROC_FS \
    --enable SYSFS \
    --enable TMPFS \
    --enable TMPFS_POSIX_ACL \
    --enable TMPFS_XATTR \
    --enable BINFMT_ELF \
    --enable BINFMT_SCRIPT \
    --enable BLK_DEV_INITRD \
    --enable BLK_DEV_LOOP \
    --enable OVERLAY_FS \
    --enable RD_GZIP \
    --set-str INITRAMFS_SOURCE "/build/initramfs.cpio" \
    --enable INITRAMFS_COMPRESSION_GZIP \
    --enable COMMON_CLK \
    --enable CPU_FREQ \
    --enable EXWORD_CPUFREQ \
    --enable CPU_FREQ_DEFAULT_GOV_USERSPACE \
    --disable CPU_FREQ_DEFAULT_GOV_ONDEMAND \
    --enable CPU_FREQ_GOV_PERFORMANCE \
    --enable CPU_FREQ_GOV_POWERSAVE \
    --enable CPU_FREQ_GOV_USERSPACE \
    --enable CPU_FREQ_GOV_ONDEMAND \
    --enable CPU_FREQ_GOV_CONSERVATIVE \
    --enable SUSPEND \
    --enable PM_SLEEP \
    --enable RTC_CLASS \
    --enable RTC_HCTOSYS \
    --enable RTC_SYSTOHC \
    --enable RTC_INTF_SYSFS \
    --enable RTC_INTF_PROC \
    --enable RTC_INTF_DEV \
    --enable BACKLIGHT_CLASS_DEVICE \
    --enable PINCTRL \
    --enable PINCTRL_IMX \
    --enable PINCTRL_IMX7ULP \
    --enable GPIOLIB \
    --enable OF_GPIO \
    --enable GPIO_VF610 \
    --enable REGULATOR \
    --enable REGULATOR_FIXED_VOLTAGE \
    --enable POWER_SUPPLY \
    --enable EXWORD_POWER \
    --enable SOUND \
    --enable SND \
    --enable SND_PCM \
    --enable SND_DRIVERS \
    --enable SND_EXWORD_AUDIO \
    --enable MMC \
    --enable MMC_BLOCK \
    --enable MMC_SDHCI \
    --enable MMC_SDHCI_PLTFM \
    --enable MMC_SDHCI_ESDHC_IMX \
    --enable BLOCK \
    --enable PARTITION_ADVANCED \
    --enable MSDOS_PARTITION \
    --enable EFI_PARTITION \
    --enable VFAT_FS \
    --enable NLS_CODEPAGE_437 \
    --enable NLS_ISO8859_1 \
    --enable EXT4_FS \
    --enable EXT4_FS_POSIX_ACL \
    --enable EXT4_FS_SECURITY \
    --enable CLKSRC_IMX_TPM \
    --enable SERIAL_FSL_LPUART \
    --enable SERIAL_FSL_LPUART_CONSOLE \
    --enable FB \
    --enable FB_DEVICE \
    --enable FRAMEBUFFER_CONSOLE \
    --enable FONTS \
    --enable FONT_8x16 \
    --enable LOGO \
    --enable LOGO_LINUX_CLUT224 \
    --enable INPUT \
    --enable INPUT_KEYBOARD \
    --enable INPUT_EVDEV \
    --enable KEYBOARD_EXWORD_MU \
    --enable NET \
    --enable INET \
    --enable IPV6 \
    --enable SYN_COOKIES \
    --enable PACKET \
    --enable UNIX \
    --enable NETDEVICES \
    --enable ETHERNET \
    --enable TUN \
    --enable EXWORD_WINC1500 \
    --enable USB_SUPPORT \
    --enable USB_PHY \
    --enable USB_MXS_PHY \
    --enable USB_GADGET \
    --enable USB_CHIPIDEA \
    --enable USB_CHIPIDEA_UDC \
    --enable USB_CHIPIDEA_IMX \
    --enable USB_G_SERIAL \
    --enable DEVKMEM \
    --enable DEVMEM \
    --enable MAGIC_SYSRQ \
    --enable STACKTRACE \
    --enable KALLSYMS

if [ "$EXWORD_GUI_ENABLED" = "1" ]; then
    "$SRC/scripts/config" --file "$OBJ/.config" \
        --disable HZ_100 \
        --enable HZ_250 \
        --enable SECCOMP \
        --enable SECCOMP_FILTER \
        --enable NAMESPACES \
        --enable UTS_NS \
        --enable IPC_NS \
        --enable USER_NS \
        --enable PID_NS \
        --enable NET_NS \
        --disable FB_EXWORD \
        --enable DRM \
        --enable DRM_FBDEV_EMULATION \
        --enable DRM_EXWORD \
        --enable DRM_ETNAVIV \
        --disable DRM_ETNAVIV_THERMAL \
        --enable CMA \
        --enable DMA_CMA \
        --set-val CMA_SIZE_MBYTES 24 \
        --enable INPUT_TOUCHSCREEN \
        --enable TOUCHSCREEN_EXWORD
else
    "$SRC/scripts/config" --file "$OBJ/.config" \
        --enable HZ_100 \
        --disable HZ_250 \
        --enable FB_EXWORD \
        --disable DRM \
        --disable DRM_FBDEV_EMULATION \
        --disable DRM_EXWORD \
        --disable DRM_ETNAVIV \
        --disable CMA \
        --disable DMA_CMA \
        --disable INPUT_TOUCHSCREEN \
        --disable TOUCHSCREEN_EXWORD
fi

make -C "$SRC" O="$OBJ" olddefconfig

# Hard-assert all critical features
REQUIRED_SYMS=(
    CONFIG_MMU=y
    CONFIG_SOC_IMX7ULP=y
    CONFIG_ARM_PATCH_IDIV=y
    CONFIG_NO_HZ_IDLE=y
    CONFIG_HIGH_RES_TIMERS=y
    CONFIG_EFI_PARTITION=y
    CONFIG_MULTIUSER=y
    CONFIG_COMPAT_32BIT_TIME=y
    CONFIG_MODULES=y
    CONFIG_MODULE_UNLOAD=y
    CONFIG_CPU_FREQ=y
    CONFIG_EXWORD_CPUFREQ=y
    CONFIG_CPU_FREQ_DEFAULT_GOV_USERSPACE=y
    CONFIG_CPU_FREQ_GOV_ONDEMAND=y
    CONFIG_CPU_FREQ_GOV_POWERSAVE=y
    CONFIG_CPU_FREQ_GOV_PERFORMANCE=y
    CONFIG_CPU_FREQ_GOV_USERSPACE=y
    CONFIG_CPU_FREQ_GOV_CONSERVATIVE=y
    CONFIG_SUSPEND=y
    CONFIG_PM_SLEEP=y
    CONFIG_RTC_CLASS=y
    CONFIG_RTC_HCTOSYS=y
    CONFIG_BACKLIGHT_CLASS_DEVICE=y
    CONFIG_FUTEX=y
    CONFIG_EPOLL=y
    CONFIG_SHMEM=y
    CONFIG_SWAP=y
    CONFIG_ZRAM=y
    CONFIG_ZRAM_DEF_COMP_LZ4=y
    CONFIG_UNIX98_PTYS=y
    CONFIG_EXT4_FS=y
    CONFIG_FB=y
    CONFIG_FRAMEBUFFER_CONSOLE=y
    CONFIG_LOGO_LINUX_CLUT224=y
    CONFIG_USB_GADGET=y
    CONFIG_USB_MXS_PHY=y
    CONFIG_USB_CHIPIDEA=y
    CONFIG_USB_CHIPIDEA_UDC=y
    CONFIG_USB_CHIPIDEA_IMX=y
    CONFIG_USB_G_SERIAL=y
    CONFIG_INPUT=y
    CONFIG_KEYBOARD_EXWORD_MU=y
    CONFIG_NET=y
    CONFIG_INET=y
    CONFIG_PACKET=y
    CONFIG_NETDEVICES=y
    CONFIG_EXWORD_WINC1500=y
    CONFIG_POWER_SUPPLY=y
    CONFIG_EXWORD_POWER=y
    CONFIG_SOUND=y
    CONFIG_SND=y
    CONFIG_SND_PCM=y
    CONFIG_SND_EXWORD_AUDIO=y
)
if [ "$EXWORD_GUI_ENABLED" = "1" ]; then
    REQUIRED_SYMS+=(
        CONFIG_HZ_250=y
        CONFIG_NAMESPACES=y
        CONFIG_USER_NS=y
        CONFIG_SECCOMP_FILTER=y
        CONFIG_DRM=y
        CONFIG_DRM_FBDEV_EMULATION=y
        CONFIG_DRM_EXWORD=y
        CONFIG_DRM_ETNAVIV=y
        CONFIG_CMA=y
        CONFIG_DMA_CMA=y
        CONFIG_TOUCHSCREEN_EXWORD=y
    )
else
    REQUIRED_SYMS+=(
        CONFIG_HZ_100=y
        CONFIG_FB_EXWORD=y
        CONFIG_FB_DEFERRED_IO=y
    )
fi

for sym in "${REQUIRED_SYMS[@]}"; do
    grep -q "^${sym}$" "$OBJ/.config" || { echo "MISSING REQUIRED CONFIG: $sym"; grep "${sym%%=*}" "$OBJ/.config" || true; exit 1; }
done
if [ "$EXWORD_GUI_ENABLED" = "0" ]; then
    for forbidden in CONFIG_DRM=y CONFIG_DRM_EXWORD=y CONFIG_DRM_ETNAVIV=y CONFIG_CMA=y; do
        if grep -q "^${forbidden}$" "$OBJ/.config"; then
            echo "UNEXPECTED GUI CONFIG IN CUI-ONLY BUILD: $forbidden"
            exit 1
        fi
    done
    echo "ALL REQUIRED CUI-ONLY CONFIG SYMBOLS VERIFIED!"
else
    echo "ALL REQUIRED GUI + DRM + GPU + TOUCH + KBD + USB + WIFI CONFIG SYMBOLS VERIFIED!"
fi

# 4. Build zImage and DTB!
NPROC=$(nproc)
make -C "$SRC" O="$OBJ" -j"$NPROC" zImage nxp/imx/imx7ulp-exword-dy890.dtb

cp "$OBJ/arch/arm/boot/zImage" "$OUT/ZIMAGE"
cp "$OBJ/arch/arm/boot/dts/nxp/imx/imx7ulp-exword-dy890.dtb" "$OUT/EXWORD.DTB"
case "${EXWORD_STOCK_HSRUN:-0}" in
    1|720)
        fdtput "$OUT/EXWORD.DTB" /cpufreq casio,experimental-stock-hsrun
        ;;
esac
if [[ "${EXWORD_STOCK_HSRUN:-0}" == 720 ]]; then
    fdtput "$OUT/EXWORD.DTB" /cpufreq casio,experimental-hsrun-720mhz
fi
if [[ -n "${EXWORD_BOOT_FREQ:-}" && "${EXWORD_BOOT_FREQ}" != "0" ]]; then
    case "${EXWORD_BOOT_FREQ}" in
        max|MAX)
            BOOT_FREQ_KHZ=4294967295
            ;;
        720)
            BOOT_FREQ_KHZ=720000
            ;;
        678|679)
            BOOT_FREQ_KHZ=678857
            ;;
        475)
            BOOT_FREQ_KHZ=475200
            ;;
        *)
            if [[ "${EXWORD_BOOT_FREQ}" -lt 10000 ]]; then
                BOOT_FREQ_KHZ=$((EXWORD_BOOT_FREQ * 1000))
            else
                BOOT_FREQ_KHZ="${EXWORD_BOOT_FREQ}"
            fi
            ;;
    esac
    fdtput -t u "$OUT/EXWORD.DTB" /cpufreq casio,boot-freq-khz "$BOOT_FREQ_KHZ"
fi
ls -lh "$OUT/ZIMAGE" "$OUT/EXWORD.DTB"
