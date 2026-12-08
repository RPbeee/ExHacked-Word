# First interactive root login on a flashed image: require a root password.
# The flag is created by distro/scripts/mkimage.sh and removed once set.
if [ "$(id -u)" = 0 ] && [ -e /etc/exword/firstboot/set-root-password ] && [ -t 0 ]; then
    echo ""
    echo "Welcome! Please set a password for root before continuing."
    echo "(Needed before enabling SSH or connecting to shared networks.)"
    until passwd root; do
        echo "Password not changed, please try again."
    done
    rm -f /etc/exword/firstboot/set-root-password
    rmdir /etc/exword/firstboot /etc/exword 2>/dev/null || true
    echo "Password set."
fi
