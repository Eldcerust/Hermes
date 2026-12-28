#!/usr/bin/env bash
# Runs the installer with --dry-run --yes against the real GitHub releases, as
# if on another distribution, and checks which packages it picks. Nothing is
# installed: a dry run only prints commands. Needs root for a private mount
# namespace (the distribution is faked by bind-mounting an os-release file)
# and a non-root user to run the installer as.
#
#   sudo scripts/tests/installer-dry-run.sh USER
#
# Export GITHUB_TOKEN to avoid the anonymous API limit.
set -euo pipefail

[ "$(id -u)" -eq 0 ] || { echo "run as root (it needs a mount namespace)" >&2; exit 2; }
user=${1:?usage: installer-dry-run.sh USER}
script="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/install.sh"
fixtures=$(mktemp -d -t hermes-dry-run.XXXXXX)
chmod 755 "$fixtures"
trap 'rm -rf -- "$fixtures"' EXIT

os_release() {
  case "$1" in
    arch) printf 'NAME="Arch Linux"\nID=arch\nPRETTY_NAME="Arch Linux"\n' ;;
    cachyos) printf 'NAME="CachyOS Linux"\nID=cachyos\nID_LIKE=arch\nPRETTY_NAME="CachyOS"\n' ;;
    ubuntu-*) printf 'NAME="Ubuntu"\nID=ubuntu\nVERSION_ID=%s\nPRETTY_NAME="Ubuntu %s"\n' "${1#ubuntu-}" "${1#ubuntu-}" ;;
    pikaos) printf 'NAME="PikaOS"\nID=pika\nID_LIKE=debian\nVERSION_ID="4"\nVERSION_CODENAME=nest\nDEBIAN_CODENAME=sid\nPRETTY_NAME="PikaOS 4"\n' ;;
    debian-testing) printf 'NAME="Debian GNU/Linux"\nID=debian\nVERSION_CODENAME=forky\nPRETTY_NAME="Debian GNU/Linux forky/sid"\n' ;;
    debian-*) printf 'NAME="Debian GNU/Linux"\nID=debian\nVERSION_ID="%s"\nPRETTY_NAME="Debian GNU/Linux %s"\n' "${1#debian-}" "${1#debian-}" ;;
    mint) printf 'NAME="Linux Mint"\nID=linuxmint\nID_LIKE="ubuntu debian"\nVERSION_ID="22.2"\nUBUNTU_CODENAME=noble\nPRETTY_NAME="Linux Mint 22.2"\n' ;;
    nobara) printf 'NAME="Nobara Linux"\nID=nobara\nID_LIKE="rhel centos fedora"\nVERSION_ID=44\nPRETTY_NAME="Nobara Linux 44"\n' ;;
    fedora-*) printf 'NAME="Fedora Linux"\nID=fedora\nVERSION_ID=%s\nPRETTY_NAME="Fedora Linux %s"\n' "${1#fedora-}" "${1#fedora-}" ;;
  esac
}

failures=0
# check DISTRO "ARGS" PATTERN... : each pattern must appear in the output, a
# pattern starting with ! must not.
check() {
  local distro=$1 args=$2 pattern log rc=0
  shift 2
  os_release "$distro" >"$fixtures/os-release-$distro"
  log="$fixtures/$distro${args// /}.log"
  # shellcheck disable=SC2086 # args are word-split on purpose
  unshare -m --propagation private bash -c '
    mount --bind "$1" /etc/os-release
    shift
    exec sudo --preserve-env=GITHUB_TOKEN,GH_TOKEN -u "$@"
  ' _ "$fixtures/os-release-$distro" "$user" bash "$script" --dry-run --yes $args >"$log" 2>&1 || rc=$?
  if [ "$rc" -ne 0 ]; then
    echo "FAIL: $distro $args exited $rc" >&2
    sed 's/^/    /' "$log" >&2
    failures=$((failures + 1))
    return 0
  fi
  for pattern in "$@"; do
    if [[ "$pattern" == !* ]]; then
      if grep -Eq -- "${pattern#!}" "$log"; then
        echo "FAIL: $distro $args printed ${pattern#!}" >&2
        failures=$((failures + 1))
      fi
    elif ! grep -Eq -- "$pattern" "$log"; then
      echo "FAIL: $distro $args did not print $pattern" >&2
      sed 's/^/    /' "$log" >&2
      failures=$((failures + 1))
    fi
  done
  echo "ok: $distro $args"
}

kms_core='hermes-kms-dkms'
# The driver has to be the latest release. The website names it without the API
# the installer uses: releases/latest leads to releases/tag/v<version>.
kms_latest=$(curl -fsSL --retry 3 -o /dev/null -w '%{url_effective}' https://github.com/Open-Pantheon/Hermes-KMS/releases/latest)
kms_latest=${kms_latest##*/v}
[[ "$kms_latest" =~ ^[0-9]+[.][0-9]+[.][0-9]+$ ]] || { echo "cannot tell the latest Hermes-KMS release: $kms_latest" >&2; exit 1; }
echo "The latest Hermes-KMS release is $kms_latest."
kms_latest=${kms_latest//./[.]}
check arch "" 'pacman -U --noconfirm .*/hermes-streaming-[0-9]' "pacman -U --noconfirm .*/${kms_core}-git-${kms_latest}[.]r" '!hermes-streaming-debug'
check cachyos "--nightly" 'pacman -U --noconfirm .*/hermes-streaming-[0-9][^ ]*[+]' '!hermes-streaming-debug' '!pacman -U --noconfirm [^ ]*%2B'
check ubuntu-24.04 "" 'apt-get install -y .*/hermes_[0-9][^ ]*_ubuntu24[.]04_amd64[.]deb' "apt-get install -y .*/${kms_core}_${kms_latest}-"
check ubuntu-26.04 "--nightly" 'apt-get install -y .*/hermes_[0-9][^ ]*_ubuntu26[.]04_amd64[.]deb'
check fedora-43 "" 'dnf install -y .*/hermes-[0-9][^ ]*[.]fc43[.]x86_64[.]rpm' "dnf install -y .*/${kms_core}-${kms_latest}-[^ ]*[.]noarch[.]rpm"
check fedora-44 "" 'dnf install -y .*/hermes-[0-9][^ ]*[.]fc44[.]x86_64[.]rpm' "dnf install -y .*/${kms_core}-${kms_latest}-[^ ]*[.]fc44[.]noarch[.]rpm"
check fedora-45 "--nightly" 'dnf install -y .*/hermes-[0-9][^ ]*[.]fc45[.]x86_64[.]rpm' "dnf install -y .*/${kms_core}-${kms_latest}-[^ ]*[.]noarch[.]rpm"

# Tested systems that use the Ubuntu package: no question, but no removals and
# a check that it fits. Debian and PikaOS are recognized by the package database
# of the Ubuntu host this runs on.
for distro in pikaos debian-testing; do
  check "$distro" "" '!has not been tested' 'would use the first of these Ubuntu packages that fits: 26[.]04' 'apt-get install -y --no-remove .*/hermes_[0-9][^ ]*_ubuntu26[.]04_amd64[.]deb'
done
# Untested systems: a warning, the closest base first, and no removals.
check debian-13 "" 'has not been tested on Debian GNU/Linux 13' 'would ask whether to continue'
check mint "" 'has not been tested on Linux Mint' 'apt-get install -y --no-remove .*/hermes_[0-9][^ ]*_ubuntu24[.]04_amd64[.]deb'
check nobara "" 'has not been tested on Nobara' 'dnf install -y .*/hermes-[0-9][^ ]*[.]fc44[.]x86_64[.]rpm'
check ubuntu-26.04 "" '!has not been tested' '!--no-remove'

if [ "$failures" -ne 0 ]; then
  echo "$failures dry-run check(s) failed." >&2
  exit 1
fi
echo "Installer dry runs passed."
