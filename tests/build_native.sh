#!/bin/bash
# Builds a NATIVE litebrowser (for the machine you are on) so the test suite can run it headless.
# Needs: g++ (C++17), cmake, git, the SDL2 and libcurl development packages
#   Fedora: sudo dnf install gcc-c++ cmake git SDL2-devel libcurl-devel dejavu-sans-fonts dejavu-serif-fonts dejavu-sans-mono-fonts
#   Debian/Ubuntu: sudo apt install g++ cmake git libsdl2-dev libcurl4-openssl-dev fonts-dejavu-core
#   macOS: brew install cmake sdl2 curl
set -e
cd "$(dirname "$0")"
ROOT=..
B=.build
mkdir -p "$B"
[ -d "$B/litehtml" ] || git clone -q --depth 1 --branch v0.9 https://github.com/litehtml/litehtml.git "$B/litehtml"
cmake -S "$B/litehtml" -B "$B/lh" -DCMAKE_BUILD_TYPE=Release -DLITEHTML_BUILD_TESTING=OFF -DBUILD_SHARED_LIBS=OFF >/dev/null
cmake --build "$B/lh" -j"$(nproc 2>/dev/null || sysctl -n hw.ncpu)"
[ -d "$B/qjs" ] || git clone -q --depth 1 https://github.com/quickjs-ng/quickjs.git "$B/qjs"
cmake -S "$B/qjs" -B "$B/qjsb" -DCMAKE_BUILD_TYPE=Release -DQJS_BUILD_EXAMPLES=OFF >/dev/null
cmake --build "$B/qjsb" --target qjs -j"$(nproc 2>/dev/null || sysctl -n hw.ncpu)"
g++ -std=c++17 -O2 -Wno-deprecated-declarations -I"$B/litehtml/include" -I"$B/litehtml/include/litehtml" -I"$B/qjs" -I"$ROOT" "$ROOT/litebrowser.cpp" -o "$B/litebrowser" \
    "$B/lh/liblitehtml.a" "$B/lh/src/gumbo/libgumbo.a" "$B/qjsb/libqjs.a" $(sdl2-config --cflags --libs) -lcurl -lpthread -lm
echo "built $B/litebrowser  ->  python3 run_tests.py"
