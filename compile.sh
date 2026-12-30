#!/bin/bash
# Build the Vulkan layer. Set CXX for a cross-build and WITH_PROBE=1 for GPU tests.
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p out
compile_shader() {
    local src=$1 name=$2
    shift 2
    glslangValidator -V "$@" "layer/$src" -o "out/$name.spv"
    spirv-val "out/$name.spv"
    glslangValidator -V "$@" "layer/$src" --vn "${name}_spv" -o "out/$name.h"
}
compile_shader fullscreen.vert fullscreen
compile_shader hist.comp hist
compile_shader contrast.frag contrast
compile_shader contrast.frag tile -DLOCAL_READ=1

inc=(-Iout)
if [[ -n ${VULKAN_HEADERS:-} ]]; then inc+=(-idirafter "$VULKAN_HEADERS"); fi
"${CXX:-g++}" -std=c++17 -O2 -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter \
    -fPIC -fvisibility=hidden -shared -Wl,-z,defs,-Bsymbolic "${inc[@]}" \
    layer/layer.cpp -o out/contrast.so -pthread
if [[ ${WITH_PROBE:-0} == 1 ]]; then
    "${CXX:-g++}" -std=c++17 -O2 "${inc[@]}" tests/probe.cpp -lvulkan -o out/ac-probe
fi
