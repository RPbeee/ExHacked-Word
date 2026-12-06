FROM debian:bookworm-slim
RUN dpkg --add-architecture armhf && \
    apt-get update && \
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        build-essential bc bison flex libssl-dev libelf-dev \
        gcc-arm-linux-gnueabihf binutils-arm-linux-gnueabihf \
        device-tree-compiler u-boot-tools \
        cpio xz-utils lz4 kmod curl ca-certificates git python3 \
        busybox-static:armhf && \
    rm -rf /var/lib/apt/lists/*
WORKDIR /build
