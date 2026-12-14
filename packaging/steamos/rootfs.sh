#!/usr/bin/env bash
# rootfs.sh BRANCH PACKAGE...
#
# Run in an archlinux container. Installs PACKAGE... from the SteamOS BRANCH
# repositories (3.8, 3.9, ...) into an empty root and writes that root to
# stdout as a tar, for `docker import`:
#
#   docker run --rm -i archlinux:latest bash -s 3.8 base-devel qt6-base \
#     < packaging/steamos/rootfs.sh | docker import - hermes-steamos:3.8
#
# Packages are checked against Valve's and Arch's signing keys. Mount a
# directory on /var/cache/pacman/pkg to keep the downloads between runs.
set -euo pipefail

branch=${1:?usage: rootfs.sh BRANCH PACKAGE...}
shift
[[ $branch =~ ^[0-9]+\.[0-9]+$ ]] || { echo "rootfs.sh: not a SteamOS branch: $branch" >&2; exit 2; }
mirror=${STEAMOS_MIRROR:-https://steamdeck-packages.steamos.cloud/archlinux-mirror}
root=/rootfs
cache=/var/cache/pacman/pkg
conf=$(mktemp)

# Every message goes to stderr: stdout carries the tar.
exec 3>&1 1>&2

write_conf() {
  printf '[options]\nArchitecture = x86_64\nSigLevel = %s\nParallelDownloads = 5\n' "$1"
  for repo in core extra holo; do
    printf '[%s-%s]\nServer = %s/$repo/os/$arch\n' "$repo" "$branch" "$mirror"
  done
}
write_conf 'Required DatabaseOptional' >"$conf"

retry() {
  local attempt
  for attempt in 1 2 3; do
    "$@" && return 0
    [ "$attempt" -lt 3 ] || return 1
    sleep 10
  done
}

# Valve signs its packages with the keys in holo-keyring, which comes over
# HTTPS from the same server, unchecked: nothing signs it in a way this
# container can verify. Arch's packages in the same repositories carry Arch's
# signatures, checked against the container's archlinux-keyring.
pacman-key --init >/dev/null
pacman-key --populate archlinux >/dev/null
bootstrap=$(mktemp -d)
write_conf Never >"$bootstrap/pacman.conf"
mkdir -p "$bootstrap/db"
retry pacman --config "$bootstrap/pacman.conf" --dbpath "$bootstrap/db" --cachedir "$bootstrap" -Syw --noconfirm holo-keyring
keyring=$(find "$bootstrap" -maxdepth 1 -name 'holo-keyring-*.pkg.tar.*' ! -name '*.sig' | sort -V | tail -n 1)
bsdtar -xf "$keyring" -C / usr/share/pacman/keyrings
pacman-key --populate holo >/dev/null

mkdir -p "$root/var/lib/pacman"
retry pacman --config "$conf" --root "$root" --cachedir "$cache" -Sy --noconfirm --needed base "$@"

printf '%s\n' "$branch" >"$root/etc/hermes-steamos-branch"
tar -C "$root" --exclude=./var/cache/pacman/pkg -c . >&3
