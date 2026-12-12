# Build environment for ANG: system packages only. build.sh downloads the N64
# toolchain and libdragon into a docker volume on first use.
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl git make build-essential libpng-dev python3 binutils xz-utils \
    && rm -rf /var/lib/apt/lists/*
