#!/bin/sh
set -e

SHADER_DIR="$(cd "$(dirname "$0")" && pwd)"

if [ -z "$GLSLC" ]; then
    SDK="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/Android/Sdk}}"
    GLSLC="$(ls "$SDK"/ndk/26.1.10909125/shader-tools/*/glslc* 2>/dev/null | head -n 1)"
fi
if [ -z "$GLSLC" ] || [ ! -f "$GLSLC" ]; then
    echo "glslc not found, set GLSLC" >&2
    exit 1
fi

build() {
    source="$1"
    stage="$2"
    name="$3"
    base="$(basename "$source" .glsl)"
    output="$SHADER_DIR/$base.spv.h"
    guard="LIBRETRODROID_VULKAN_SHADERS_$(echo "$base" | tr 'a-z.' 'A-Z_')_SPV_H"
    words="$("$GLSLC" "-fshader-stage=$stage" --target-env=vulkan1.0 -O -mfmt=c -o - "$SHADER_DIR/$source" | tr -d '\r')"
    {
        echo "#ifndef $guard"
        echo "#define $guard"
        echo ""
        echo "#include <cstdint>"
        echo ""
        echo "namespace libretrodroid {"
        echo "namespace spv {"
        echo ""
        echo "static const uint32_t $name[] ="
        echo "$words"
        echo ";"
        echo ""
        echo "}"
        echo "}"
        echo ""
        echo "#endif"
    } > "$output"
    echo "wrote $output"
}

build default.vert.glsl vert defaultVert
build default.frag.glsl frag defaultFrag
