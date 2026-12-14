# Hermes-KMS Vulkan import development

## Build the Hermes Arch test package

On CachyOS or Arch, use the same pinned FFmpeg SDK as the Vulkan Video CI
build. Run this from the Hermes checkout as a regular user. `makepkg -s`
builds the package and resolves its dependencies without installing Hermes.

```bash
sudo pacman -S --needed base-devel git git-lfs cmake ninja nasm meson vulkan-headers libdrm
bash scripts/build-vulkan-ffmpeg-sdk.sh "$PWD/target/vulkan-ffmpeg-sdk"
env HERMES_MCPP_FFMPEG_PREFIX="$PWD/target/vulkan-ffmpeg-sdk/install/ffmpeg" makepkg -s
```

The SDK build checks for H.264, HEVC and AV1 Vulkan encoder symbols, and for
FFmpeg's DRM hardware context. Reuse the SDK for subsequent package builds.
For a live test, set **Advanced → Encoder** to **Vulkan (beta)** and
use the **Hermes-KMS** virtual display. Start with a new 1920×1080 at 60 Hz
Desktop session using HEVC SDR and an unscaled virtual output. Use a busy
scene and check the stream report for Vulkan as the active encoder. In the
host log, look for `Hermes-KMS Vulkan DMA-BUF capture ready` and the live
`hevc_vulkan` encoder. The live test needs a driver and compositor that
support the DMA-BUF modifier and producer and consumer fence handoff.
The software Vulkan tests only check the conversion shader and layout.

### NVIDIA AV1 encode check

The pinned SDK includes the upstream fixes for rotated AV1 reference slots,
keyframe CDF initialization and AV1 rate-control quantizer parameters on
NVIDIA. Use the RTX 5090's render node from `/dev/dri/by-path/`. Build the
probe bundle with that SDK before running the test below.

```bash
target/vulkan-probes/check_encode_input --bitrate-kbps=10000 /dev/dri/renderD130 av1_vulkan sdr 1920 1080 60 600 target/vulkan-probes /tmp/hermes-rtx5090-av1.obu
ffprobe -v error -f obu -show_streams /tmp/hermes-rtx5090-av1.obu
ffmpeg -nostdin -v error -xerror -f obu -i /tmp/hermes-rtx5090-av1.obu -f null -
```

Substitute the actual render node on the test host. Capture the probe's GPU
and driver lines as well as the decode result. This checks the NVIDIA encoder
against a GPU-generated frame. Live Vulkan encoding from NVIDIA scanout or
an isolated KWin desktop still requires a capture path that can hand off
the compositor's buffer and protect it until the GPU finishes reading.

## Run the host qualification suite

Use the Vulkan SDK from the same host build. `build.sh` also accepts the
system FFmpeg libraries when `HERMES_MCPP_FFMPEG_PREFIX` is unset. Synthetic
encoding then depends on which encoders the system libraries provide.
The bundle build needs `glslang`, `spirv-tools`, `pkgconf`, GBM, libdrm and
Vulkan headers. The runner needs Python 3, `ffprobe` and `ffmpeg`.

```bash
HERMES_MCPP_FFMPEG_PREFIX="$PWD/target/vulkan-ffmpeg-sdk/install/ffmpeg" \
  bash tools/vulkan-hdr-probe/build.sh /path/to/Hermes-KMS target/vulkan-probes
python3 target/vulkan-probes/qualify.py --render-node /dev/dri/renderD128 \
  --compare-tuning --output "$HOME/hermes-tests/vulkan-smoke"
```

Choose the actual encode GPU node from the host report. With an active and
accessible Hermes-KMS output, pass `--capture-node` with its render node to
include the live import check. Omit it if no such output is running. Use a
new output directory for every run. The report records the Vulkan driver
and its HEVC, H.264, AV1, intra refresh and direct RGB conversion extension
advertisements and the codec queues FFmpeg enabled for the selected render
node. It records the AMD VCN firmware
version and feature word when the DRM driver returns them. If RADV overrides
are present, it also probes a clean environment so the report can show when
an override changes what the driver advertises. Extension advertisements
alone do not qualify a codec profile. Direct RGB conversion is informational
because the current FFmpeg encoder uses NV12 or P010 input.

`--compare-tuning` adds a synthetic 1080p60 HEVC SDR encode with driver-default
usage, content and tuning. Compare `first_packet_ms` and unpaced throughput
against the regular case in `summary.json`. The regular cases ask for the
host's ultra-low-latency tuning by default. Use `--tune ll` to measure the
host's fallback on a driver that rejects `ull`.

`--matrix full` tests 1080p, 1440p and
2160p at both 60 and 120 fps in SDR and PQ. Start with the smoke run, which
checks 1080p60 SDR and PQ. The runner records each command, exit status,
kernel and GPU identity, elapsed time and process CPU time. It keeps the
compressed bitstreams, first-frame metadata, per-case logs and `summary.json`.

For each successful hardware encode, `ffprobe` checks codec profile, bit
depth, frame size, range, transfer and primaries. The PQ case also checks
the encoded mastering display primaries, white point, luminance, MaxCLL and MaxFALL. `ffmpeg` software-decodes
the synthetic stream to verify all frames arrive and decode cleanly. This
test uses synthetic pixels. Normal Hermes capture and Hestia presentation
are measured in a separate moving-content run. The runner reports unpaced
encode throughput including bitstream writes. A throughput number alone
cannot establish display cadence. An unsupported case, an incorrect
bitstream, throughput below the requested rate or a failed attempted import is reported and returns a nonzero
overall result.

## Build the capture import probe

`check_scanout_import.c` checks whether the Vulkan device derived from an
explicit DRM render node can bind a sampled GPU image to a GBM DMA-BUF.
The scratch buffer uses the same packed layouts as Hermes-KMS SDR and HDR
capture. The tool reports the exact DRM modifier and whether FFmpeg enabled
foreign queue ownership on that Vulkan device. It also exports the scratch
DMA-BUF write fence with `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` and imports it as
a temporary binary Vulkan semaphore, matching the sync-file handoff used by
Hermes-KMS for acquired frames. An empty compute-queue submission waits on
that semaphore and signals a second semaphore. The probe exports the second
semaphore as a sync file, then attaches it to the scratch DMA-BUF as a read
fence for implicit writers. A driver can report an already completed
submission by returning a signalled sync payload without an FD.

Build with the GBM, libdrm, Vulkan, Hermes-KMS UAPI and FFmpeg headers.
Use an FFmpeg build that enables Vulkan and libdrm. When building against
a Hermes-KMS checkout, add `-I/path/to/hermes-kms/include/uapi`.

```sh
cc -std=gnu17 -Wall -Wextra -Werror tools/vulkan-hdr-probe/check_scanout_import.c \
  $(pkg-config --cflags --libs gbm libdrm vulkan libavutil) -o check_scanout_import
./check_scanout_import /dev/dri/renderD128 XR24
./check_scanout_import /dev/dri/renderD128 XR30
./check_scanout_import /dev/dri/renderD128 --hermes-kms /dev/dri/renderD130
```

Repeat with XB24 and XB30 to cover both red/blue packing orders. The check
in scratch mode allocates a buffer and binds it without submitting an image layout
transition or any GPU reads. A passing result verifies import and binding
for that device and modifier and exercises the Vulkan synchronization
round trip. The scratch buffer normally has no pending producer writes.
The live mode uses an active, accessible Hermes-KMS capture node and the
real frame and producer sync file returned by ACQUIRE_FRAME2. It validates
the packed DRM layout and binds the image on the requested encoding GPU.
It also checks Vulkan's producer-semaphore import. It does not read the
image, submit a layout change, or attach a read fence to live scanout.
GPU sampling, compositor buffer reuse, conversion and encoder submission
need separate hardware validation.
`hermes_video.comp` contains the NV12 and P010 conversion experiments.

The SDR `HERMES_NV12_BUFFER` shader writes a packed NV12 Vulkan storage
buffer for a GPU transfer into an FFmpeg encode-source image. It expects
even source dimensions and uses one invocation per 4×2 pixel block.
Use the existing YUV color matrix push constants and a UNORM source view.
The luma and chroma byte strides both equal the source width rounded up
to four. Chroma starts at `stride * height`. For the transfer, set the
luma region's `bufferRowLength` to the stride and the chroma region's to
half the stride. Dispatch enough 8×8 workgroups to cover the pixel
blocks and synchronize shader writes before transfer reads. The storage
buffer path avoids requiring storage usage on the encoder's image.

Compile with `HERMES_P010` and `HERMES_YUV_BUFFER` together for the
P010 storage-buffer variant. It writes one word for each two 16-bit
samples and uses one invocation per 2×2 block. Both byte strides are
twice the source width and the chroma plane follows luma. The 10-bit
limited-range codes occupy bits 15:6. The luma copy region takes a
row length of the full width in texels, and chroma takes half the width.

## GPU-generated encoder input

`check_encode_input.c` opens the encoder on the Vulkan device corresponding
to a real DRM render node. It allocates an FFmpeg Vulkan Video frame,
generates a gray NV12 or P010 picture with `vkCmdFillBuffer`, and copies
the two planes on the device into the encoder image. The input uses FFmpeg's
frame timeline and layout tracking. A completed run reports the encoder,
GPU, requested dimensions and rate, and the first packet size.

Build with the same Vulkan-enabled FFmpeg as the host:

```sh
cc -std=gnu17 -Wall -Wextra -Werror tools/vulkan-hdr-probe/check_encode_input.c \
  tools/vulkan-hdr-probe/probe_rgb.c \
  $(pkg-config --cflags --libs libavcodec libavutil vulkan) -o check_encode_input
./check_encode_input /dev/dri/renderD128 av1_vulkan pq 1920 1080 60
./check_encode_input /dev/dri/renderD128 av1_vulkan pq 2560 1440 60
./check_encode_input /dev/dri/renderD128 av1_vulkan pq 3840 2160 120
./check_encode_input /dev/dri/renderD128 hevc_vulkan sdr 1920 1080 120 600
./check_encode_input /dev/dri/renderD128 hevc_vulkan sdr 2560 1440 120 600 ./probe-bundle
./check_encode_input /dev/dri/renderD128 hevc_vulkan pq 3840 2160 60 300 ./probe-bundle
```

Use `sdr` for NV12 and `hevc_vulkan` or `h264_vulkan` where supported.
The PQ test uses BT.2020 stream color tags and 10-bit input. The optional
frame count measures unpaced throughput for repeated submissions from the
same immutable GPU picture, with distinct timestamps. Image generation
and device setup are outside the timed interval. A live moving stream
is required to verify capture, conversion, encoder throughput and display
cadence together.

With a shader directory, the probe generates a packed RGB image using Vulkan
transfer commands, passes it through the compute shader, and uses GPU buffer
copies to fill FFmpeg's encoder frame. The directory must contain
`nv12-buffer.spv` and `p010-buffer.spv` built from `hermes_video.comp`.
The input is synthetic. In the PQ case it contains 10-bit RGB code values and
the stream signals BT.2020/PQ. The probe does not measure a display's HDR state
or the cost of converting each live capture.
