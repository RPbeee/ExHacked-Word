#!/bin/sh
# build-bootloader.sh - build UPDADN_Z.BIN with bootloader/Makefile
# Output: distro/out/boot/UPDADN_Z.BIN
set -eu
DISTRO="$(cd "$(dirname "$0")/.." && pwd)"
REPO="$(cd "$DISTRO/.." && pwd)"
mkdir -p "$DISTRO/out/boot"
make -C "$REPO/bootloader" updadn UPDADN_OUT="$DISTRO/out/boot/UPDADN_Z.BIN"
ls -l "$DISTRO/out/boot/UPDADN_Z.BIN"
