#!/bin/sh
# build-kernel.sh - cross-build the GUI and CUI kernels with kernel/make_kernel.sh
# Output: distro/out/kernel/{gui,cui}/{ZIMAGE,EXWORD.DTB}
set -eu
DISTRO="$(cd "$(dirname "$0")/.." && pwd)"
REPO="$(cd "$DISTRO/.." && pwd)"
. "$DISTRO/distro.conf"

IMAGE=exword-arm-builder
VOLUME=exword_linux_src
OUT="$DISTRO/out/kernel"

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    docker build -t "$IMAGE" -f "$REPO/kernel/Dockerfile.builder" "$REPO/kernel"
fi
if ! docker run --rm -v "$VOLUME:/build" "$IMAGE" test -d "/build/linux-$KERNEL_VERSION"; then
    docker run --rm -v "$VOLUME:/build" "$IMAGE" sh -c \
        "curl -fsSL https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-$KERNEL_VERSION.tar.xz | tar -xJ -C /build"
fi

for flavor in ${FLAVORS:-gui cui}; do
    case "$flavor" in
        gui) gui=1 ;;
        cui) gui=0 ;;
        *) echo "unknown flavor: $flavor" >&2; exit 1 ;;
    esac
    mkdir -p "$OUT/$flavor"
    echo ">>> Building $flavor kernel -> $OUT/$flavor"
    docker run --rm \
        -e EXWORD_GUI="$gui" \
        -e EXWORD_STOCK_HSRUN="$KERNEL_STOCK_HSRUN" \
        -e EXWORD_BOOT_FREQ="$KERNEL_BOOT_FREQ" \
        -v "$VOLUME:/build" \
        -v "$REPO/kernel:/src_in:ro" \
        -v "$OUT/$flavor:/out" \
        "$IMAGE" bash /src_in/make_kernel.sh > "$OUT/$flavor.log" 2>&1 || {
            echo "Kernel build failed, see $OUT/$flavor.log" >&2
            tail -20 "$OUT/$flavor.log" >&2
            exit 1
        }
done
ls -l "$OUT"/*/ZIMAGE "$OUT"/*/EXWORD.DTB
