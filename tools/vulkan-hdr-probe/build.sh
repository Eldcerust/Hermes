#!/usr/bin/env bash
# Build the standalone Vulkan probe bundle for the host under test.
set -euo pipefail

if (( $# != 2 )); then
    printf 'Usage: %s <Hermes-KMS-checkout> <output-directory>\n' "$0" >&2
    exit 2
fi

src=$(cd -- "$(dirname -- "$0")" && pwd -P)
kms=$(cd -- "$1" && pwd -P)
test -f "$kms/include/uapi/drm/hermes_kms_drm.h"
mkdir -p -- "$2"
out=$(cd -- "$2" && pwd -P)
include=$(mktemp -d)
trap 'rm -rf -- "$include"' EXIT
ln -s "$(pkg-config --variable=includedir libdrm)/libdrm" "$include/drm"
graphics_flags=$(pkg-config --cflags --libs gbm libdrm vulkan)
read -r -a graphics <<< "$graphics_flags"
if [[ -n ${HERMES_MCPP_FFMPEG_PREFIX:-} ]]; then
    # Link the same static encoder and codec libraries as the Arch host build.
    prefix=$(cd -- "$HERMES_MCPP_FFMPEG_PREFIX" && pwd -P)
    av_flags=(-I"$prefix/include" -Wl,--start-group)
    for archive in libavcodec.a libswscale.a libavutil.a libcbs.a libSvtAv1Enc.a libx264.a libx265.a; do
        av_flags+=("$prefix/lib/$archive")
    done
    av_flags+=(-Wl,--end-group -pthread -lstdc++ -lnuma -latomic -lm -ldl -lva-drm -lva)
else
    ffmpeg_flags=$(pkg-config --cflags --libs libavcodec libavutil)
    read -r -a av_flags <<< "$ffmpeg_flags"
fi

read -r -a compiler <<< "${CC:-cc}"
compiler+=(-std=gnu17 -O2 -Wall -Wextra -Werror)
"${compiler[@]}" -I "$include" -I "$kms/include/uapi" "$src/check_scanout_import.c" \
    "${av_flags[@]}" "${graphics[@]}" -o "$out/check_scanout_import"
"${compiler[@]}" "$src/check_encode_input.c" "$src/probe_rgb.c" \
    "${av_flags[@]}" "${graphics[@]}" -o "$out/check_encode_input"
"${compiler[@]}" "$src/test_probe_rgb.c" "$src/probe_rgb.c" \
    "${av_flags[@]}" "${graphics[@]}" -lm -o "$out/test_probe_rgb"

glslangValidator -V "$src/hermes_video.comp" -o "$out/nv12.spv"
glslangValidator -V -DHERMES_NV12_BUFFER=1 "$src/hermes_video.comp" -o "$out/nv12-buffer.spv"
glslangValidator -V -DHERMES_P010=1 "$src/hermes_video.comp" -o "$out/p010.spv"
glslangValidator -V -DHERMES_P010=1 -DHERMES_YUV_BUFFER=1 "$src/hermes_video.comp" -o "$out/p010-buffer.spv"
glslangValidator -V -DHERMES_PQ_STATS=1 "$src/hermes_video.comp" -o "$out/pq-stats.spv"
for shader in nv12 nv12-buffer p010 p010-buffer pq-stats; do
    spirv-val --target-env vulkan1.2 "$out/$shader.spv"
done

cp -- "$src/README.md" "$src/qualify.py" "$out/"
git -C "$src" rev-parse HEAD > "$out/SOURCE_COMMIT"
printf 'Probe bundle built at %s\n' "$out"
