#!/usr/bin/env bash
# build.sh OUTDIR
#
# Run from the checkout, as root, in a SteamOS build root (rootfs.sh with the
# packages in build-depends) of the oldest SteamOS Hermes supports. Builds
# Hermes, its tray and its tools against that SteamOS' own libraries and
# writes OUTDIR/hermes-steamos-VERSION-x86_64.tar.zst: the tree that
# scripts/install.sh unpacks into /opt/hermes.
#
# Qt, glibc and the other libraries SteamOS ships keep working in later
# SteamOS releases, so this one build runs on every SteamOS from that one on.
# The libraries SteamOS does not ship are copied into lib/ (see bundled
# below); packaging/steamos/check-libraries.py checks that every other one is
# in each supported SteamOS image.
#
# Needs bun on PATH and BUILD_VERSION; BRANCH and COMMIT are optional.
set -euo pipefail

out=${1:?usage: build.sh OUTDIR}
: "${BUILD_VERSION:?set BUILD_VERSION}"
repo=$(pwd)
[[ -f $repo/mcpp.toml && -f $repo/packaging/steamos/build.sh ]] || { echo "build.sh: run it from the checkout" >&2; exit 2; }
prefix=/opt/hermes
# Not in the SteamOS image.
bundled=(libminiupnpc.so.21)

# rootfs.sh records which SteamOS the root comes from.
steamos_minimum=$(cat /etc/hermes-steamos-branch 2>/dev/null) ||
  { echo "build.sh: not a root from packaging/steamos/rootfs.sh" >&2; exit 2; }

export BRANCH=${BRANCH:-local}
export COMMIT=${COMMIT:-$(git -c safe.directory="$repo" rev-parse HEAD)}
export MCPP_HOME="$repo/.mcpp/steamos"
export MCPP_TOOLCHAIN="path:$repo/.toolchain/steamos-compiler"
export PATH="$MCPP_HOME/bin:$PATH"
export HERMES_MCPP_QT_MOC=/usr/lib/qt6/moc
# stage-install.sh checks the packaged RUNPATH; the tree below changes it.
export HERMES_MCPP_PYROWAVE_RUNPATH=/usr/lib/hermes
export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-$MCPP_HOME/runtime}
install -d -m 700 "$XDG_RUNTIME_DIR"
git config --global --add safe.directory "$repo"

scripts/prepare-mcpp-ci.sh
scripts/prepare-mcpp-linux-sdk.sh
bun install --cwd src_assets/common/assets/web --frozen-lockfile
bash scripts/build-pyrowave-sdk.sh

features=package-assets,xtest,pyrowave,tray
tools=(-p hermes-kms-card-broker -p hermes-session-broker -p hermes-gamemode)
protocols=/usr/share/plasma-wayland-protocols
if [[ -r $protocols/fake-input.xml ]] &&
  grep -Eq 'name="zkde_screencast_unstable_v1"[[:space:]]+version="([6-9]|[1-9][0-9]+)"' "$protocols/zkde-screencast-unstable-v1.xml"; then
  features+=,kwin
  tools+=(-p hermes-detached-session)
fi

# Keep each build's result.json: the next build in the same configuration
# replaces it, and hermes-tray is built in hermes-host's.
keep_result() {
  local result
  result=$(jq -er '.data.result | strings | select(length > 0)' target/.last-result.json)
  rm -rf "target/steamos/results/$1"
  mkdir -p "target/steamos/results/$1"
  cp -- "$result" "$(dirname -- "$result")/resolution.json" "target/steamos/results/$1/"
}
mcpp build --offline --release -p hermes-host --features "$features"
keep_result host
mcpp build --offline --release -p hermes-tray
keep_result tray
mcpp build --offline --release "${tools[@]}"
keep_result tools

payload=target/steamos/payload
tree=target/steamos/tree
rm -rf "$payload" "$tree"
packaging/linux/stage-install.sh --mcpp "$payload" \
  --result target/steamos/results/host/result.json \
  --result target/steamos/results/tray/result.json \
  --result target/steamos/results/tools/result.json \
  --libdir lib --tray >/dev/null

# The package's /usr becomes the prefix.
for tool in hermes hermes-tray hermes-gamemode; do
  [[ -x $payload/usr/bin/$tool ]] || { echo "build.sh: $tool was not built" >&2; exit 1; }
done
cp -a "$payload/usr" "$tree"
[[ ! -e $payload/etc ]] || cp -a "$payload/etc" "$tree/etc"
for soname in "${bundled[@]}"; do
  install -m 644 -- "$(realpath -- "/usr/lib/$soname")" "$tree/lib/$soname"
done
while IFS= read -r -d '' file; do
  if LC_ALL=C readelf -h -- "$file" >/dev/null 2>&1; then
    patchelf --set-rpath "$prefix/lib/hermes:$prefix/lib" "$file"
  fi
done < <(find "$tree/bin" "$tree/lib/hermes" -type f -print0)
mkdir -p "$tree/share/hermes-portable"
{
  printf 'version=%s\n' "$BUILD_VERSION"
  printf 'commit=%s\n' "$COMMIT"
  printf 'steamos_minimum=%s\n' "$steamos_minimum"
} >"$tree/share/hermes-portable/build"

mkdir -p "$out"
archive="$out/hermes-steamos-${BUILD_VERSION}-x86_64.tar.zst"
tar -C "$tree" --sort=name --owner=0 --group=0 --numeric-owner --zstd -cf "$archive" .
echo "$archive"
