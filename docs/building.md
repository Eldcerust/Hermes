# Building

Hermes builds for Linux. The native mcpp build uses C++26 for the host and
was verified on Linux x86-64 with GCC 16.2.1.

## Build locally

Clone the repository and its submodules. The submodules provide pinned codec
archives, protocol definitions, and GoogleTest.

```bash
git clone --recurse-submodules https://github.com/Open-Pantheon/Hermes.git
cd Hermes
```

Prepare the [local toolchain and development inputs](modularization/mcpp-migration.md)
for your distribution. For the Web UI, use the Bun version in `src_assets/common/assets/web/package.json` and install the locked frontend dependencies
in the checkout before building.

```bash
bun install --cwd src_assets/common/assets/web --frozen-lockfile
bun run --cwd src_assets/common/assets/web typecheck
MCPP_HOME="$PWD/.mcpp/local-home" MCPP_TOOLCHAIN="path:$PWD/.toolchain" \
  mcpp build --offline --release -p hermes-host --features web-assets
```

Wayland, X11, DRM, and VA-API are part of the default Linux host build. The
migration guide lists the optional KWin, Qt tray, XTest, PyroWave, and CUDA
features and shows how to build the session and card brokers separately.

### CUDA

Enable `cuda` for NVFBC capture. The release build uses CUDA 12.9.1 with
GCC 14 for the CUDA translation unit in C++20, the newest dialect supported
by the pinned nvcc. A separate host compiler builds the rest of Hermes. See the [local CUDA setup](modularization/mcpp-migration.md#build-and-check)
for the project-local toolkit and compiler paths.

## Rust interop

To develop or test a Rust component alongside Hermes's C++26 modules,
follow the [mcpp interop instructions](modularization/mcpp-migration.md#build-and-test-rust-components).
The [Rust workspace guide](../rust/README.md) covers Cargo, code checks, and
browser-targeted WebAssembly.

### Experimental Hestia WebTransport

The Linux host's optional WebTransport feature links the Hestia Rust adapter.
From a Hestia checkout containing the current browser WebTransport ABI,
build the archive using the transport crate's lockfile.

~~~bash
hestia_src="$(realpath /path/to/Hestia)"
cargo rustc --locked --release \
  --manifest-path "$hestia_src/crates/hestia-webtransport/Cargo.toml" \
  --features hermes-abi --lib --crate-type staticlib
~~~

Add `browser-websocket` to Cargo's feature list to build the experimental
[WebSocket fallback](configuration.md#hestia_browser_websocket_url).

From Hermes, use the local toolchain from the standard build. If Cargo uses a
custom target directory, point the archive variable at that directory's
release archive.

~~~bash
MCPP_HOME="$PWD/.mcpp/local-home" MCPP_TOOLCHAIN="path:$PWD/.toolchain" \
  HERMES_MCPP_WEBTRANSPORT_ARCHIVE="$hestia_src/crates/hestia-webtransport/target/release/libhestia_webtransport.a" \
  HERMES_MCPP_WEBTRANSPORT_HEADERS="$hestia_src/crates/hestia-webtransport/include" \
  mcpp build --offline --release -p hermes-host --features web-assets,webtransport
~~~

The Arch CI test job builds the pinned Hestia adapter with the WebSocket
fallback enabled and links a Hermes executable when transport source or build
inputs change. It checks the resulting executable with `hermes --version`.

Set [hestia_webtransport_port](configuration.md#hestia_webtransport_port)
to enable the listener at runtime. The host advertises the port over paired
HTTPS after binding UDP successfully.

A paired client can opt in to the experimental media mirror by adding
`hestiaWebTransportMedia=1` to its authenticated launch or resume request.
After the normal permission and launch checks, Hermes may return
`hestiaWebTransportPort` and `hestiaWebTransportTicket`. The launch owner can
claim the one-time ticket over WebTransport before starting RTSP. The RTSP
session still sends GameStream audio and video. A failed offer or closed
WebTransport source leaves the GameStream launch available.

## Packages

The [Linux package staging instructions](modularization/mcpp-migration.md#stage-a-fedora-package-payload)
show how to build the host, brokers, and companion tools with their installed
asset and library paths. Package CI jobs specify distribution-specific
dependencies and artifact assembly. See the [build workflow](https://github.com/Open-Pantheon/Hermes/blob/main/.github/workflows/build.yml).
