#!/bin/bash
# Build AAE-x86_64.AppImage, the Linux release for desktops without Flatpak.
#
#   wsl -d Ubuntu -- bash /mnt/c/Source2026/AAE_publish_new_vector_test/scripts/linux/build-appimage.sh
#
# Same method as Skein Downloader's tools/build-linux-appimage.sh: the build
# runs inside a pinned Ubuntu userland started with bubblewrap (no root, only
# bash, curl, tar, rsync, git and bwrap with unprivileged user namespaces), so
# the result depends on that userland's glibc and not on this machine's.
#
# WHY UBUNTU 24.04 AND NOT 22.04
# 22.04 has PipeWire 0.3.48 and wayland-protocols 1.25; CMakeLists needs
# libpipewire >= 1.0 and wayland-protocols >= 1.32, so a 22.04 build would
# silently lose both the native PipeWire audio and the native Wayland window,
# the two headline Linux features of 2.10. 24.04 (glibc 2.39, PipeWire 1.0)
# has both. The AppImage therefore runs on Ubuntu 24.04 and newer, Fedora 40+,
# Debian 13 and current Arch; SteamOS users have the Flatpak.
#
# WHAT IS BUNDLED
# GLU (not installed everywhere). The graphics, windowing and audio
# stack - libGL/EGL, Vulkan (dlopen'd anyway), Wayland, xkbcommon, X11/xcb,
# ALSA and libpipewire - always comes from the host: those must match the
# host's drivers and sound server.
#
# Game data is the RELEASE set (export-game-data.sh release: exactly what the
# public AAE repo ships), never the local x64/Release collection.
#
# Never run this at the same time as build-flatpak.sh or stage-for-pi.sh: all
# three refresh ~/aae-public through export-game-data.sh.
set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
WORK="${AAE_APPIMAGE_WORK:-$HOME/aae-appimage}"
CACHE="$WORK/cache"
ROOTFS="$WORK/rootfs-ubuntu-24.04"
APPIMAGE="AAE-x86_64.AppImage"
ID=io.github.tcottrill.AAE
mkdir -p "$CACHE" "$WORK/build" "$WORK/out"

fetch() { # URL FILE SHA256: download into the cache once, always verify.
    local file="$CACHE/$2"
    if [ ! -f "$file" ] || ! echo "$3  $file" | sha256sum -c --status; then
        curl -fL --retry 3 -o "$file.part" "$1"
        mv "$file.part" "$file"
    fi
    echo "$3  $file" | sha256sum -c --quiet || { echo "Checksum mismatch: $2" >&2; exit 1; }
}
fetch https://cdimage.ubuntu.com/ubuntu-base/releases/24.04/release/ubuntu-base-24.04.5-base-amd64.tar.gz \
    ubuntu-base-24.04.5.tar.gz e77b6f10c2590cef872b33ee9f635a0e3fd1f57fb074c0e52b5c7f56147a0c86
fetch https://github.com/linuxdeploy/linuxdeploy/releases/download/1-alpha-20251107-1/linuxdeploy-x86_64.AppImage \
    linuxdeploy-x86_64.AppImage c20cd71e3a4e3b80c3483cef793cda3f4e990aca14014d23c544ca3ce1270b4d

# --- Source: copied off /mnt/c (CMakeLists writes the executable into
# --- <source>/x64/Release, so the tree must be writable, and drvfs is slow).
echo "=== source"
SRC="$WORK/src"
mkdir -p "$SRC"
rsync -a --delete --exclude 'x64/' --exclude '.vs/' "$REPO/aae/" "$SRC/aae/"
rsync -a --delete --exclude '*.exe' "$REPO/tools/" "$SRC/tools/"
cp "$REPO/CMakeLists.txt" "$SRC/"
mkdir -p "$SRC/x64/Release"

# --- Data: release roms/artwork/samples plus the shipped defaults.
echo "=== data"
DATA="$WORK/data"
rm -rf "$DATA"; mkdir -p "$DATA"
bash "$REPO/scripts/linux/export-game-data.sh" release "$DATA"
R="$REPO/x64/Release"
mkdir -p "$DATA/cfg" "$DATA/ini" "$DATA/shaders/vk"
cp "$R/aae.ini" "$R/video.ini" "$R/video_vecsim.ini" "$DATA/"
# The seeded settings are the public repo's aae.ini, which export-game-data.sh
# left as aae.release.ini - not this machine's own, copied just above.
if [ -f "$DATA/aae.release.ini" ]; then mv -f "$DATA/aae.release.ini" "$DATA/aae.ini"; fi
# Community gamepad mappings; AppRun links every shipped *.txt beside aae.ini.
cp "$R/gamecontrollerdb.txt" "$DATA/"
cp "$R/cfg/default.cfg" "$R/cfg/gui.cfg" "$DATA/cfg/"
cp "$R"/shaders/vk/*.spv "$DATA/shaders/vk/"
# Only the per-game ini files tracked in git; the rest of x64/Release/ini is
# the developer's own tuning.
(cd "$REPO" && git ls-files -z x64/Release/ini) | while IFS= read -r -d '' f; do
    cp "$REPO/$f" "$DATA/ini/"
done
cp "$R/CREDIT.TXT" "$R/AAE Command Line Options.txt" "$R/AAE Configuration Options.txt" \
   "$R/AAE All Games List.txt" "$R/New This Release.txt" "$REPO/AAE Controller Guide.txt" "$DATA/"
test -f "$DATA/shaders/vk/fast_poly_vk.vert.spv"

if [ ! -f "$ROOTFS/.extracted" ]; then
    rm -rf "$ROOTFS"; mkdir -p "$ROOTFS"
    tar -xzf "$CACHE/ubuntu-base-24.04.5.tar.gz" -C "$ROOTFS" --no-same-owner --exclude='./dev/*'
    touch "$ROOTFS/.extracted"
fi
rm -f "$ROOTFS/etc/resolv.conf"; cp -L /etc/resolv.conf "$ROOTFS/etc/resolv.conf"
mkdir -p "$ROOTFS/src" "$ROOTFS/cache" "$ROOTFS/build" "$ROOTFS/data" "$ROOTFS/pkg" "$ROOTFS/out"

inroot() { # SCRIPT: run as (namespaced) root inside the 24.04 userland.
    bwrap --unshare-user --uid 0 --gid 0 --bind "$ROOTFS" / --dev /dev --proc /proc --tmpfs /tmp \
        --bind "$SRC" /src --bind "$CACHE" /cache --bind "$WORK/build" /build \
        --ro-bind "$DATA" /data --ro-bind "$REPO/packaging" /pkg --bind "$WORK/out" /out \
        --setenv HOME /root --setenv DEBIAN_FRONTEND noninteractive --setenv LANG C.UTF-8 \
        --setenv PATH /usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
        bash -euo pipefail -c "$1"
}

if [ ! -f "$ROOTFS/.deps-v1" ]; then
    echo "=== build dependencies (first run only)"
    inroot '
        # apt cannot switch to its _apt user inside a user namespace, and only
        # one uid/gid is mapped, so ownership changes in package scripts fail;
        # they do not matter in this throwaway root (see Skein'"'"'s script).
        echo "APT::Sandbox::User \"root\";" > /etc/apt/apt.conf.d/99namespace
        for tool in chown chgrp; do
            printf "#!/bin/sh\n/bin/%s \"\$@\" 2>/dev/null || true\n" "$tool" > /usr/local/sbin/$tool
            chmod 755 /usr/local/sbin/$tool
        done
        settle() {
            for attempt in 1 2 3 4; do
                dpkg --configure -a && return 0
                for pkg in $(dpkg-query -W -f="\${db:Status-Abbrev}|\${binary:Package}\n" | grep "^iF" | cut -d"|" -f2); do
                    for script in /var/lib/dpkg/info/$pkg.postinst /var/lib/dpkg/info/${pkg%%:*}.postinst; do
                        if [ -f "$script" ]; then echo "Skipping the setup script of $pkg"; printf "#!/bin/sh\nexit 0\n" > "$script"; fi
                    done
                done
            done
            return 1
        }
        settle
        apt-get update
        PACKAGES="ca-certificates g++ cmake ninja-build pkg-config file
          libgl-dev libegl-dev libglu1-mesa-dev libx11-dev libasound2-dev
          libpipewire-0.3-dev libwayland-dev libwayland-bin libxkbcommon-dev wayland-protocols"
        apt-get install -y --no-install-recommends $PACKAGES || { settle; apt-get install -y --no-install-recommends $PACKAGES; }
        test -z "$(dpkg --audit)" || { dpkg --audit; exit 1; }
    '
    touch "$ROOTFS/.deps-v1"
fi

echo "=== build"
inroot '
    cmake -S /src -B /build/aae -G Ninja -DCMAKE_BUILD_TYPE=Release 2>&1 | tee /build/configure.log
    # The two features this package exists for must not drop out quietly.
    grep -q "PipeWire native audio enabled" /build/configure.log || { echo "PipeWire backend NOT enabled" >&2; exit 1; }
    grep -q "native Wayland window backend enabled" /build/configure.log || { echo "Wayland backend NOT enabled" >&2; exit 1; }
    cmake --build /build/aae --target aae

    A=/build/AppDir
    rm -rf "$A"
    install -Dm755 /src/x64/Release/aae "$A/usr/bin/aae"
    mkdir -p "$A/usr/share/aae"
    cp -r /data/. "$A/usr/share/aae/"
    install -Dm644 /pkg/flatpak/'"$ID"'.metainfo.xml "$A/usr/share/metainfo/'"$ID"'.appdata.xml"

    mkdir -p /build/tools
    install -m755 /cache/linuxdeploy-x86_64.AppImage /build/tools/
    export APPIMAGE_EXTRACT_AND_RUN=1 ARCH=x86_64 LDAI_OUTPUT=/build/'"$APPIMAGE"'
    EXCLUDES=()
    for lib in "libGL.so*" "libGLX*.so*" "libGLdispatch.so*" "libOpenGL.so*" "libEGL*.so*" \
        "libvulkan.so*" "libwayland-*.so*" "libxkbcommon*.so*" "libX*.so*" "libxcb*.so*" \
        "libasound.so*" "libpipewire-*.so*" "libdbus-1.so*" "libsystemd.so*" "libffi.so*"; do
        EXCLUDES+=(--exclude-library "$lib")
    done
    rm -f /build/'"$APPIMAGE"'
    cd /build/tools
    ./linuxdeploy-x86_64.AppImage --appdir "$A" "${EXCLUDES[@]}" \
        -e "$A/usr/bin/aae" \
        -d /pkg/appimage/'"$ID"'.desktop \
        -i /pkg/flatpak/'"$ID"'.png \
        --custom-apprun /pkg/appimage/AppRun \
        --output appimage

    # Every library the binary needs must resolve in this (oldest supported) userland.
    if ldd "$A/usr/bin/aae" | grep "not found"; then echo "unresolved libraries" >&2; exit 1; fi
    echo "Bundled libraries:"; ls "$A/usr/lib"
    install -m755 /build/'"$APPIMAGE"' /out/'"$APPIMAGE"'
'

cp "$WORK/out/$APPIMAGE" "$REPO/$APPIMAGE.new"
mv -f "$REPO/$APPIMAGE.new" "$REPO/$APPIMAGE"
(cd "$REPO" && sha256sum "$APPIMAGE" > "$APPIMAGE.sha256")
echo "=== AppImage: $REPO/$APPIMAGE ($(du -h "$REPO/$APPIMAGE" | cut -f1))"
