# Build environment for the KiCad edit-journal fork (KiCad 11.0.x on Ubuntu 24.04).
# Build:  docker build -t kicad-ej11-build -f tools/edit_journal/build.Dockerfile tools/edit_journal
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential g++ cmake ninja-build git ccache pkg-config gettext \
    libwxgtk3.2-dev libwxgtk-webview3.2-dev libgtk-3-dev \
    libglm-dev libglew-dev libglu1-mesa-dev libgl-dev \
    libcairo2-dev libpixman-1-dev libfreetype-dev libharfbuzz-dev libfontconfig-dev \
    libocct-data-exchange-dev libocct-visualization-dev libocct-ocaf-dev \
    libocct-modeling-algorithms-dev libocct-modeling-data-dev libocct-foundation-dev occt-misc \
    libprotobuf-dev protobuf-compiler libnng-dev libgit2-dev libsecret-1-dev \
    libcurl4-openssl-dev libssl-dev libboost-all-dev swig python3-dev \
    libngspice0-dev unixodbc-dev libpoppler-glib-dev libzstd-dev libbz2-dev \
    libspnav-dev libtbb-dev libsqlite3-dev zlib1g-dev \
    glslang-tools spirv-tools spirv-cross libvulkan-dev libwayland-dev wayland-protocols \
    libunwind-dev libjpeg-dev \
    ffmpeg xvfb xauth mesa-utils libgl1-mesa-dri sqlite3 gdb xdotool imagemagick \
    clang-format python3-pytest python3-cairosvg python3-pil python3-numpy \
    && rm -rf /var/lib/apt/lists/*
