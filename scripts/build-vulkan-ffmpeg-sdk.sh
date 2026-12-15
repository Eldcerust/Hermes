#!/usr/bin/env bash
# Build the FFmpeg SDK used by Hermes Vulkan Video packages.
set -euo pipefail

if (( $# != 1 )); then
    printf 'Usage: %s <sdk-build-directory>\n' "$0" >&2
    exit 2
fi

mkdir -p -- "$1"
sdk=$(cd -- "$1" && pwd -P)
script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
revision=44ce04f8b797010ba764688be2b53afad861a394
source_dir="$sdk/source"
git init -q "$source_dir"
if [[ -n $(git -C "$source_dir" status --porcelain --untracked-files=normal) ]]; then
    printf 'Expected a clean FFmpeg SDK source tree at %s\n' "$source_dir" >&2
    exit 1
fi
git -C "$source_dir" fetch --depth 1 https://github.com/Open-Pantheon/build-deps.git "$revision"
git -C "$source_dir" checkout --detach "$revision"
git -C "$source_dir" submodule update --init --recursive

cmake -S "$source_dir" -B "$sdk/build" -G Ninja \
    -DBUILD_ALL=OFF -DBUILD_FFMPEG=ON -DBUILD_FFMPEG_VULKAN=ON \
    -DBUILD_FFMPEG_CUDA_LLVM=OFF -DFFMPEG_EXTRA_CONFIGURE=--enable-libdrm \
    -DCMAKE_INSTALL_PREFIX="$sdk/install" \
    -DPARALLEL_BUILDS="${HERMES_VULKAN_SDK_JOBS:-$(nproc)}"

# build-deps recreates this copy from its pinned checkout on configure. Apply
# the upstream AV1 fixes there so the SDK source checkout stays reproducible.
ffmpeg_build="$sdk/build/FFmpeg/FFmpeg"
patches=("$script_dir"/ffmpeg-vulkan-patches/*.patch)
git -C "$ffmpeg_build" apply --check "${patches[@]}"
git -C "$ffmpeg_build" apply "${patches[@]}"

cmake --build "$sdk/build"
cmake --install "$sdk/build"

prefix="$sdk/install/ffmpeg"
nm -g --defined-only "$prefix/lib/libavcodec.a" > "$sdk/encoder-symbols.txt"
for codec in h264 hevc av1; do
    if ! grep -Eq "[[:space:]]ff_${codec}_vulkan_encoder$" "$sdk/encoder-symbols.txt"; then
        printf 'Missing FFmpeg Vulkan encoder for %s\n' "$codec" >&2
        exit 1
    fi
done
nm -g --defined-only "$prefix/lib/libavutil.a" > "$sdk/device-symbols.txt"
if ! grep -Eq '[[:space:]]ff_hwcontext_type_drm$' "$sdk/device-symbols.txt"; then
    printf 'Missing FFmpeg DRM device support\n' >&2
    exit 1
fi
printf 'FFmpeg Vulkan SDK: %s\n' "$prefix"
