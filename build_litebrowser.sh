#!/bin/bash
# Builds the aarch64 browser inside an arm64 container with podman and assembles dist/ for the RG DS+.
# Usage: ./build_litebrowser.sh        (IMAGE=... to use another base image, e.g. the PortMaster builder image)
# The default image is Debian bullseye (glibc 2.31) so the binary runs on older device firmwares.
# If not running on aarch64 you need to install the headers:
# Fedora: sudo dnf install qemu-user-static

set -e
cd "$(dirname "$0")"
IMAGE=${IMAGE:-docker.io/library/debian:bullseye}
OUT=dist/litebrowser
rm -rf dist; mkdir -p "$OUT/fonts" "$OUT/libs.aarch64"
cp LiteBrowser.sh dist/LiteBrowser.sh
podman run --rm --platform linux/arm64 -v "$PWD":/src:Z -w /src "$IMAGE" bash -c '
  set -e
  export DEBIAN_FRONTEND=noninteractive
  # Debian 11 (bullseye) has been moved to archive.debian.org, so the stock mirrors now answer 404.
  if grep -q bullseye /etc/os-release 2>/dev/null; then
    for f in /etc/apt/sources.list /etc/apt/sources.list.d/*.list; do
      [ -f "$f" ] || continue
      sed -i "s|deb.debian.org|archive.debian.org|g; s|security.debian.org/debian-security|archive.debian.org/debian-security|g; s|security.debian.org|archive.debian.org|g; /bullseye-updates/d" "$f"
    done
    echo "Acquire::Check-Valid-Until \"false\";" > /etc/apt/apt.conf.d/99archive
  fi
  apt-get update
  apt-get install -y -qq build-essential cmake git libsdl2-dev libcurl4-openssl-dev fonts-dejavu-core ca-certificates 
  git clone -q --depth 1 --branch v0.9 https://github.com/litehtml/litehtml.git /tmp/lh
  cmake -S /tmp/lh -B /tmp/lhb -DCMAKE_BUILD_TYPE=Release -DLITEHTML_BUILD_TESTING=OFF -DBUILD_SHARED_LIBS=OFF >/dev/null
  cmake --build /tmp/lhb -j"$(nproc)"
  git clone -q --depth 1 https://github.com/quickjs-ng/quickjs.git /tmp/qjs
  cmake -S /tmp/qjs -B /tmp/qjsb -DCMAKE_BUILD_TYPE=Release -DQJS_BUILD_EXAMPLES=OFF >/dev/null
  cmake --build /tmp/qjsb --target qjs -j"$(nproc)"
  g++ -std=c++17 -O2 -I/tmp/lh/include -I/tmp/lh/include/litehtml -I/tmp/qjs litebrowser.cpp -o '"$OUT"'/litebrowser \
      /tmp/lhb/liblitehtml.a /tmp/lhb/src/gumbo/libgumbo.a /tmp/qjsb/libqjs.a $(sdl2-config --cflags --libs) -lcurl -lpthread -lm
  strip '"$OUT"'/litebrowser
  F=/usr/share/fonts/truetype/dejavu
  cp $F/DejaVuSans.ttf $F/DejaVuSans-Bold.ttf $F/DejaVuSansMono.ttf $F/DejaVuSansMono-Bold.ttf $F/DejaVuSerif.ttf $F/DejaVuSerif-Bold.ttf '"$OUT"'/fonts/
  cp /etc/ssl/certs/ca-certificates.crt '"$OUT"'/cacert.pem
  # bundle libcurl and what it needs (not glibc, not SDL2: the device provides those)
  ldd /usr/lib/aarch64-linux-gnu/libcurl.so.4 | awk "/=>/ {print \$3}" | \
    grep -Ev "/(libc|libm|libdl|libpthread|librt|libresolv|libutil)\.so" | while read -r l; do cp -L "$l" '"$OUT"'/libs.aarch64/; done
  cp -L /usr/lib/aarch64-linux-gnu/libcurl.so.4 '"$OUT"'/libs.aarch64/
'
# --- add metadata ---
for f in screenshot.png screenshot.jpg cover.png cover.jpg port.json gameinfo.xml README.md; do
  [ -f "$f" ] && cp -f "$f" dist/litebrowser/
done
echo
echo "Done. Copy dist/LiteBrowser.sh and dist/litebrowser/ to roms/ports/ on the device (keep them side by side)."
