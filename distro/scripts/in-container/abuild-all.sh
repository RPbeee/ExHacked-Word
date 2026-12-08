#!/bin/sh
# Runs inside alpine (armv7) for build-packages.sh
set -eu
apk add --no-cache alpine-sdk sudo >/dev/null

adduser -D builder 2>/dev/null || true
addgroup builder abuild
echo "builder ALL=(ALL) NOPASSWD: ALL" > /etc/sudoers.d/builder

# Signing key: reuse distro/keys/<KEY_NAME>.rsa or create it once
if [ ! -f "/keys/$KEY_NAME.rsa" ]; then
    echo ">>> Creating signing key /keys/$KEY_NAME.rsa"
    openssl genrsa -out "/keys/$KEY_NAME.rsa" 4096 2>/dev/null
    openssl rsa -in "/keys/$KEY_NAME.rsa" -pubout -out "/keys/$KEY_NAME.rsa.pub" 2>/dev/null
    chmod 600 "/keys/$KEY_NAME.rsa"
fi
install -d -o builder /home/builder/.abuild
install -m600 -o builder "/keys/$KEY_NAME.rsa" /home/builder/.abuild/
install -m644 -o builder "/keys/$KEY_NAME.rsa.pub" /home/builder/.abuild/
cp "/keys/$KEY_NAME.rsa.pub" /etc/apk/keys/
cat > /home/builder/.abuild/abuild.conf <<EOT
PACKAGER_PRIVKEY="/home/builder/.abuild/$KEY_NAME.rsa"
PACKAGER="$PACKAGER"
EOT
chown builder /home/builder/.abuild/abuild.conf

# Later packages depend on earlier ones (exword-base): resolve from the local repo
echo "/repo/exword" >> /etc/apk/repositories
chown -R builder /work /repo

for pkg in $PACKAGES; do
    echo ">>> abuild $pkg"
    # Local-file aports get fresh checksums; ones that download (yaft) keep their pinned sha512sums
    if grep -q '^sha512sums=' "/work/exword/$pkg/APKBUILD"; then
        sums=:
    else
        sums="abuild checksum"
    fi
    su builder -c "cd /work/exword/$pkg && $sums && abuild -r -P /repo" || {
        echo "abuild failed for $pkg" >&2; exit 1; }
done
ls -l /repo/exword/*/
