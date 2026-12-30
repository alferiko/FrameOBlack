#!/bin/sh
# Linux or WSL. OPENVR_SDK points to an OpenVR 2.15.6 checkout.
# VULKAN_HEADERS may point to a directory containing vulkan/ and vk_video/.
set -eu
cd "$(dirname "$0")"
output=${1:-out/contrast_texture.so}
sdk=${OPENVR_SDK:-.deps/openvr}
headers=${VULKAN_HEADERS:-/usr/include}
for file in "$sdk/headers/openvr.h" "$sdk/bin/linuxarm64/libopenvr_api.so" "$headers/vulkan/vulkan_core.h"; do
    if [ ! -r "$file" ]; then
        echo "Missing build dependency: $file" >&2
        exit 1
    fi
done
# Keep the target C library ahead of host headers during a cross-build.
include=-isystem
if [ "$headers" = /usr/include ]; then include=-idirafter; fi
mkdir -p "$(dirname "$output")"
"${CXX:-aarch64-linux-gnu-g++}" -std=c++20 -O2 -Wall -Wextra -Wpedantic \
    -fPIC -shared -fvisibility=hidden -fvisibility-inlines-hidden -DFRAMEOREC_VULKAN \
    -isystem "$sdk/headers" "$include" "$headers" \
    native/texture_bridge.cpp native/texture.cpp \
    -Wl,-z,defs,-z,relro,-z,now,-rpath,/opt/steamvr/bin/linuxarm64 \
    -L"$sdk/bin/linuxarm64" -lopenvr_api -ldl -s -o "$output"
