# Reproducible Linux build environment for the SL6801 standalone bundle.
#
# Ubuntu 20.04 is the primary target on purpose: its glibc 2.31 is the
# oldest glibc that current Electron/Chromium releases still support, so a
# bundle built here runs on 20.04, 22.04, 24.04 and most other x86_64
# distributions.  Build with:
#
#   docker build --build-arg BASE_IMAGE=ubuntu:20.04 \
#       -f emulator/standalone/docker/Dockerfile -t smartlink-build:ubuntu-20.04 .
#
# The helper script emulator/standalone/docker/build.sh does this automatically.
ARG BASE_IMAGE=ubuntu:20.04
FROM ${BASE_IMAGE}

ENV DEBIAN_FRONTEND=noninteractive \
    LANG=C.UTF-8 \
    LC_ALL=C.UTF-8 \
    PIP_DISABLE_PIP_VERSION_CHECK=1

# Build dependencies:
#   * QEMU: gcc/ninja/meson/pkg-config/glib/zlib/libfdt
#   * ROM stub: gcc-arm-none-eabi + binutils-arm-none-eabi
#   * PyInstaller: python3 + venv (the venv itself is created at build time
#     under /tmp so the image stays small)
#   * AppImage staging: squashfs-tools (mksquashfs), unzip, curl
#   * icon rasterisation: imagemagick
# Note: fuse/libfuse2 is installed for completeness, but the build always
# runs appimagetool with APPIMAGE_EXTRACT_AND_RUN=1 (Docker often has no
# /dev/fuse), and the resulting AppImage is tested with
# --appimage-extract-and-run as well.
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential \
        gcc-arm-none-eabi \
        binutils-arm-none-eabi \
        binutils \
        ca-certificates \
        curl \
        file \
        git \
        imagemagick \
        libfdt-dev \
        libfuse2 \
        libglib2.0-dev \
        ninja-build \
        patch \
        pkg-config \
        python3 \
        python3-dev \
        python3-pip \
        python3-venv \
        rsync \
        squashfs-tools \
        unzip \
        wget \
        xz-utils \
        zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*

# QEMU 8.2 needs meson >= 0.63; Ubuntu 20.04 ships 0.53, so install a
# known-good meson from PyPI.  ninja comes from apt (>= 1.10 is enough).
RUN python3 -m pip install --no-cache-dir "meson==1.3.2"

# The ARM GNU toolchain GDB links against the ncurses 5 sonames even on
# systems with ncurses 6.  emulator/standalone/build.sh looks for them in
# /tmp/opencode/lib; the build script creates compatibility symlinks there.
RUN mkdir -p /opt/sl6801-compat

COPY pyinstaller-requirements.txt /opt/sl6801-compat/pyi-requirements.txt
COPY build-in-container.sh /usr/local/bin/build-sl6801
COPY test-in-container.sh /usr/local/bin/test-sl6801
RUN chmod 0755 /usr/local/bin/build-sl6801 /usr/local/bin/test-sl6801

WORKDIR /work/src
CMD ["build-sl6801"]
