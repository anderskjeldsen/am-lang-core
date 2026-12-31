# The focos-m68k build image: Debian's m68k cross compiler and nothing
# else. No C library headers on purpose: am-lang-core's focos platform
# brings its own, and gcc adds only its freestanding ones.
#   docker build -t focos-m68k-builder:trixie tools/focos
# Built natively on arm64 and amd64 hosts.
FROM debian:trixie-slim
RUN apt-get update && \
    apt-get install -y --no-install-recommends gcc-m68k-linux-gnu binutils-m68k-linux-gnu make && \
    rm -rf /var/lib/apt/lists/*
