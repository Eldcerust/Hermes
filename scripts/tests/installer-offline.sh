#!/usr/bin/env bash
# Offline installer helper checks: no downloads, root commands or packages.
set -euo pipefail

repo_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
script="$repo_dir/scripts/install.sh"
# Load function definitions without executing the final main "$@" entrypoint.
source <(sed '$d' "$script")

workdir="$(mktemp -d -t hermes-installer-test.XXXXXX)"
trap 'rm -rf -- "$workdir"' EXIT
mkdir -p "$workdir/remote" "$workdir/downloaded"
DRY_RUN=0

# Test GitHub release selection using local URLs with realistic asset names.
filename="hermes-kms-dkms_0.4.1-1_all.deb"
printf 'representative DKMS package content\n' > "$workdir/remote/$filename"
(
  cd "$workdir/remote"
  sha256sum "$filename" > SHA256SUMS
)
assets="file://$workdir/remote/$filename
file://$workdir/remote/SHA256SUMS"
url="$(release_asset_url "$assets" '/hermes-kms-dkms_.*_all\.deb$')"
[ "$url" = "file://$workdir/remote/$filename" ]

# Replace network calls with local copies; the checksum logic remains real.
download() {
  local from="${1#file://}"
  cp -- "$from" "$2"
}
download_checked_kms "$assets" "$url" "$workdir/downloaded/$filename"
cmp "$workdir/remote/$filename" "$workdir/downloaded/$filename"

# A modified package must be rejected rather than installed.
printf 'tampered\n' > "$workdir/remote/$filename"
if (download_checked_kms "$assets" "$url" "$workdir/downloaded/$filename" >/dev/null 2>&1); then
  echo "FAIL: tampered download passed checksum verification" >&2
  exit 1
fi

# Nothing here may ask GitHub which Hermes-KMS release is the latest.
curl() { echo "FAIL: the test went to the network: $*" >&2; exit 1; }

# DKMS must match both the selected version AND the running kernel.
kms_expected_version=0.4.1
dkms() {
  printf 'hermes-kms/0.4.1, %s, x86_64: installed\n' "$(uname -r)"
}
has_kms_installed
dkms() {
  printf 'hermes-kms/0.4.0, %s, x86_64: installed\n' "$(uname -r)"
}
if has_kms_installed; then
  echo "FAIL: old installed DKMS version was treated as compatible" >&2
  exit 1
fi

# Arch release assets include a pinned source commit in their DKMS version.
distro=arch
dkms() {
  printf 'hermes-kms/0.4.1.r284.gab12cd3, %s, x86_64: installed\n' "$(uname -r)"
}
has_kms_installed
distro=ubuntu
if has_kms_installed; then
  echo "FAIL: Arch -git DKMS suffix accepted for a non-Arch package" >&2
  exit 1
fi

# Reject misleading prefixes, mismatched kernels and unfinished builds.
distro=arch
dkms() {
  printf 'hermes-kms/0.4.10, %s, x86_64: installed\n' "$(uname -r)"
}
if has_kms_installed; then
  echo "FAIL: 0.4.10 was treated as 0.4.1" >&2
  exit 1
fi
dkms() {
  printf 'hermes-kms/0.4.1, other-kernel, x86_64: installed\n'
}
if has_kms_installed; then
  echo "FAIL: DKMS on another kernel was accepted" >&2
  exit 1
fi
dkms() {
  printf 'hermes-kms/0.4.1, %s, x86_64: built\n' "$(uname -r)"
}
if has_kms_installed; then
  echo "FAIL: DKMS built but not installed was accepted" >&2
  exit 1
fi

# The installer preserves unrelated settings and creates one config backup.
(
  XDG_CONFIG_HOME="$workdir/config"
  config_changed=0
  config_backed_up=0
  conf=$(config_file)
  mkdir -p "$(dirname "$conf")"
  printf 'other_setting = retained\nvirtual_display_backend = evdi\n' > "$conf"
  set_config virtual_display_backend hermes_kms
  [ "$config_changed" = 1 ]
  grep -qx 'other_setting = retained' "$conf"
  grep -qx 'virtual_display_backend = hermes_kms' "$conf"
  set_config virtual_display_backend hermes_kms
  set_config hermes_kms_isolated_sessions enabled
  [ "$(find "$(dirname "$conf")" -maxdepth 1 -name 'hermes.conf.bak.*' | wc -l)" -eq 1 ]
  backup=$(find "$(dirname "$conf")" -maxdepth 1 -name 'hermes.conf.bak.*' -print -quit)
  grep -qx 'virtual_display_backend = evdi' "$backup"
)

# Stock Gamescope is not valid for private DRM sessions.
cat > "$workdir/gamescope-patched" <<'SCRIPT'
#!/bin/sh
printf '%s\n' 'Options: --prefer-drm device'
SCRIPT
cat > "$workdir/gamescope-stock" <<'SCRIPT'
#!/bin/sh
printf '%s\n' 'Options: --nested'
SCRIPT
chmod +x "$workdir/gamescope-patched" "$workdir/gamescope-stock"
(
  gamescope_binary() { printf '%s\n' "$workdir/gamescope-patched"; }
  verify_gamescope_binary
)
(
  gamescope_binary() { printf '%s\n' "$workdir/gamescope-stock"; }
  if verify_gamescope_binary >/dev/null 2>&1; then
    echo "FAIL: stock Gamescope was accepted for isolation" >&2
    exit 1
  fi
)

# Never fall back from a missing stable release to nightly under --yes.
# die() exits the executing shell, so the expected failure must be tested
# around the entire subshell rather than inside it.
if (
  ASSUME_YES=1
  CHANNEL=release
  distro=fedora
  distro_version=43
  release_assets() {
    if [ "$2" = nightly ]; then
      touch "$workdir/nightly-was-queried"
    fi
    return 0
  }
  install_hermes >/dev/null 2>&1
); then
  echo "FAIL: stable package failure silently installed nightly" >&2
  exit 1
fi
[ ! -e "$workdir/nightly-was-queried" ]

if declare -f install_kms | grep -q 'INSTALL_BROKER=1'; then
  echo "FAIL: core Hermes-KMS stage installs optional brokers" >&2
  exit 1
fi

# An active service cannot be restarted without permission.
(
  service_was_active=1
  DRY_RUN=0
  run() { printf '%s\n' "$*" >> "$workdir/service-commands"; }
  ask() { return 1; }
  enable_service >/dev/null
)
if grep -q 'restart hermes' "$workdir/service-commands"; then
  echo "FAIL: active service restarted without consent" >&2
  exit 1
fi
(
  service_was_active=1
  DRY_RUN=0
  run() { printf '%s\n' "$*" >> "$workdir/service-commands"; }
  ask() { return 0; }
  enable_service >/dev/null
)
grep -q 'systemctl --user restart hermes' "$workdir/service-commands"

# --yes must not install an AUR package when Hermes-KMS is declined.
(
  kms_ready=0
  ASSUME_YES=1
  distro=arch
  has_evdi_installed() { return 1; }
  run() { touch "$workdir/unexpected-evdi-install"; }
  install_evdi_if_needed >/dev/null
)
[ ! -e "$workdir/unexpected-evdi-install" ]


# Version parsing must agree with the package managers, not just GitHub tags.
(
  distro=arch
  [ "$(hermes_asset_version 'https://example.invalid/hermes-streaming-0.7.0-1-x86_64.pkg.tar.zst')" = '0.7.0-1' ]
  distro=ubuntu
  distro_version=26.04
  [ "$(hermes_asset_version 'https://example.invalid/hermes_0.7.0_ubuntu26.04_amd64.deb')" = '0.7.0' ]
  distro=fedora
  distro_version=44
  [ "$(hermes_asset_version 'https://example.invalid/hermes-0.7.0-1.fc44.x86_64.rpm')" = '0.7.0-1.fc44' ]
)

# An installed stable release must not be reinstalled on every update run.
(
  MODE=update
  distro=ubuntu
  distro_version=24.04
  CHANNEL=release
  installed_package_version() { echo 0.7.0; }
  release_assets() { echo 'https://example.invalid/hermes_0.7.0_ubuntu24.04_amd64.deb'; }
  download() { touch "$workdir/unexpected-stable-download"; }
  install_local_package() { touch "$workdir/unexpected-stable-install"; }
  update_hermes >/dev/null
)
[ ! -e "$workdir/unexpected-stable-download" ]
[ ! -e "$workdir/unexpected-stable-install" ]

# Even --yes must not downgrade a newer installed host to stable packages.
(
  distro=ubuntu
  distro_version=24.04
  CHANNEL=release
  ASSUME_YES=1
  installed_package_version() { echo 0.8.0; }
  release_assets() { echo 'https://example.invalid/hermes_0.7.0_ubuntu24.04_amd64.deb'; }
  download() { touch "$workdir/unexpected-downgrade"; }
  update_hermes >/dev/null
)
[ ! -e "$workdir/unexpected-downgrade" ]

# A newer package is installed and a record of the artifact is made.
(
  distro=ubuntu
  distro_version=24.04
  CHANNEL=release
  updated_hermes=0
  installed_package_version() { echo 0.6.0; }
  release_assets() { echo 'https://example.invalid/hermes_0.7.0_ubuntu24.04_amd64.deb'; }
  ask() { return 0; }
  download() { printf 'new hermes package' > "$2"; }
  backup_config_for_update() { touch "$workdir/update-backup"; }
  install_local_package() { printf '%s\n' "$1" > "$workdir/update-installed"; }
  remember_asset() { printf '%s' "$2" > "$workdir/update-digest"; }
  update_hermes >/dev/null
  [ "$updated_hermes" = 1 ]
)
[ -f "$workdir/update-installed" ]
[ -s "$workdir/update-digest" ]
[ -f "$workdir/update-backup" ]

# The KMS updater must never add a missing optional driver or Gamescope.
(
  kms_installed_version() { return 1; }
  installed_package_version() { return 1; }
  gamescope_binary() { return 1; }
  release_assets() { touch "$workdir/unexpected-optional-download"; }
  update_kms >/dev/null
  update_gamescope >/dev/null
)
[ ! -e "$workdir/unexpected-optional-download" ]

# The release a driver update uses: the latest one, whatever its version is.
kms_release_files() {
  local tag=$1 name
  shift
  for name in "$@"; do
    printf 'https://github.com/Open-Pantheon/Hermes-KMS/releases/download/%s/%s\n' "$tag" "$name"
  done
}
(
  release_assets() {
    printf '%s %s\n' "$1" "$2" >> "$workdir/kms-lookups"
    kms_release_files v1.12.3 hermes-kms-dkms_1.12.3-1_all.deb SHA256SUMS
  }
  find_kms_release
  find_kms_release
  [ "$KMS_RELEASE:$kms_expected_version" = v1.12.3:1.12.3 ]
  [ "$(cat "$workdir/kms-lookups")" = "Open-Pantheon/Hermes-KMS latest" ]
)
(
  release_assets() { kms_release_files nightly hermes-kms-dkms_0.6.0-1_all.deb; }
  if find_kms_release 2>/dev/null; then
    echo "FAIL: accepted a release without a version" >&2
    exit 1
  fi
  [ -z "$KMS_RELEASE$kms_expected_version" ] || [ "$kms_expected_version" = 0.4.1 ]
)

# rpm reports a missing package on stdout; that is not a version.
(
  distro=fedora
  rpm() {
    case "${*: -1}" in
      present) echo 0.5.0-1.fc44 ;;
      *) echo "package ${*: -1} is not installed"; return 1 ;;
    esac
  }
  [ "$(installed_package_version present)" = 0.5.0-1.fc44 ]
  [ -z "$(installed_package_version missing || true)" ]
)

# The broker and the compositor package depend on the driver's exact version,
# so whichever of them is installed upgrades in the same transaction.
kms_update_with() {
  local helpers=$1 files=$2
  rm -f "$workdir/kms-transaction"
  (
    distro=ubuntu
    distro_version=24.04
    DRY_RUN=1
    kms_installed_version() { echo 0.4.1; }
    installed_package_version() {
      case " hermes-kms-dkms $helpers " in *" $1 "*) echo 0.4.1-1 ;; *) return 1 ;; esac
    }
    pkg_install() { :; }
    ask() { return 0; }
    # shellcheck disable=SC2086
    release_assets() { kms_release_files v0.5.0 $files; }
    download_checked_kms() { :; }
    install_local_package() { printf '%s\n' "${@##*/}" > "$workdir/kms-transaction"; }
    update_kms >/dev/null 2>&1
  )
  [ ! -e "$workdir/kms-transaction" ] || tr '\n' ' ' < "$workdir/kms-transaction"
}
core=hermes-kms-dkms_0.5.0-1_all.deb broker=hermes-kms-seatd_0.5.0-1_all.deb compositor=hermes-kms-compositor_0.5.0-1_amd64.deb
[ "$(kms_update_with "" "$core $broker $compositor")" = "$core " ]
[ "$(kms_update_with "hermes-kms-seatd" "$core $broker $compositor")" = "$core $broker " ]
[ "$(kms_update_with "hermes-kms-seatd hermes-kms-compositor" "$core $broker $compositor")" = "$core $broker $compositor " ]
# Without one of them in the release, the working driver stays.
[ -z "$(kms_update_with "hermes-kms-compositor" "$core $broker")" ]

# A driver newer than the latest release must not be replaced.
(
  distro=ubuntu
  kms_installed_version() { echo 0.6.0; }
  release_assets() { kms_release_files v0.5.0 hermes-kms-dkms_0.5.0-1_all.deb; }
  pkg_install() { touch "$workdir/unexpected-kms-downgrade"; }
  update_kms >/dev/null 2>&1
)
[ ! -e "$workdir/unexpected-kms-downgrade" ]

# GitHub not answering must not end an update that already replaced Hermes.
(
  distro=ubuntu
  notes=()
  kms_installed_version() { echo 0.4.1; }
  dkms() { printf 'hermes-kms/0.4.1, %s, x86_64: installed\n' "$(uname -r)"; }
  release_assets() { return 1; }
  install_driver_package() { touch "$workdir/unexpected-kms-install"; }
  update_kms >/dev/null 2>&1
  [ "$kms_ready" = 1 ]
  [[ "${notes[*]}" == *"not checked for updates"* ]]
)
[ ! -e "$workdir/unexpected-kms-install" ]

# Gamescope rolling releases can reuse a version string. Compare artifact
# digests and skip installing when the package is unchanged.
(
  distro=ubuntu
  distro_version=24.04
  installed_package_version() { echo 0.7.0; }
  gamescope_binary() { echo /opt/hermes-gamescope/bin/gamescope; }
  release_assets() { echo 'https://example.invalid/gamescope-hermes_0.7.0_ubuntu24.04_amd64.deb'; }
  ask() { return 0; }
  download() { printf 'rolling package' > "$2"; }
  cached_asset_matches() { return 0; }
  verify_gamescope_binary() { return 0; }
  install_local_update_package() { touch "$workdir/unexpected-gamescope-reinstall"; }
  update_gamescope >/dev/null
)
[ ! -e "$workdir/unexpected-gamescope-reinstall" ]

# Updating a stopped service must not enable or start it.
(
  updated_hermes=1
  service_was_active=0
  run() { touch "$workdir/unexpected-service-change"; }
  finish_update_service >/dev/null
)
[ ! -e "$workdir/unexpected-service-change" ]
(
  updated_hermes=1
  service_was_active=1
  ASSUME_YES=1
  run() { touch "$workdir/unexpected-service-restart"; }
  finish_update_service >/dev/null
)
[ ! -e "$workdir/unexpected-service-restart" ]


# Gamescope filename parsing includes the full distro-specific version.
(
  distro=arch
  [ "$(gamescope_asset_version 'https://example.invalid/gamescope-hermes-0.7.0-3-x86_64.pkg.tar.zst')" = 0.7.0-3 ]
  distro=ubuntu
  distro_version=24.04
  [ "$(gamescope_asset_version 'https://example.invalid/gamescope-hermes_0.7.0_ubuntu24.04_amd64.deb')" = 0.7.0 ]
  distro=fedora
  distro_version=44
  [ "$(gamescope_asset_version 'https://example.invalid/gamescope-hermes-0.7.0-3.fc44.x86_64.rpm')" = 0.7.0-3.fc44 ]
)

# KMS repair is opt-in and never mutates DKMS under --yes.
(
  distro=ubuntu
  ASSUME_YES=1
  kms_installed_version() { echo 0.4.1; }
  has_kms_installed() { return 1; }
  pkg_install() { touch "$workdir/unexpected-kms-repair"; }
  update_kms >/dev/null
)
[ ! -e "$workdir/unexpected-kms-repair" ]

# No automatic Gamescope downgrade even if the URL is an explicit rolling
# release selected by the updater.
(
  distro=ubuntu
  distro_version=24.04
  ASSUME_YES=1
  installed_package_version() { echo 0.9.0; }
  gamescope_binary() { echo /usr/lib/hermes-gamescope/bin/gamescope; }
  release_assets() { echo 'https://example.invalid/gamescope-hermes_0.7.0_ubuntu24.04_amd64.deb'; }
  download() { touch "$workdir/unexpected-gamescope-downgrade"; }
  update_gamescope >/dev/null
)
[ ! -e "$workdir/unexpected-gamescope-downgrade" ]

# A newer Gamescope package must use an upgrade transaction rather than
# a same-version reinstall operation.
(
  distro=ubuntu
  distro_version=24.04
  updated_gamescope=0
  installed_package_version() { echo 0.6.0; }
  gamescope_binary() { echo /usr/lib/hermes-gamescope/bin/gamescope; }
  release_assets() { echo 'https://example.invalid/gamescope-hermes_0.7.0_ubuntu24.04_amd64.deb'; }
  download() { printf 'new Gamescope package' > "$2"; }
  ask() { return 0; }
  cached_asset_matches() { return 1; }
  verify_gamescope_binary() { return 0; }
  install_local_update_package() { touch "$workdir/unexpected-gamescope-reinstall-newer"; }
  install_local_package() { touch "$workdir/gamescope-upgrade"; }
  remember_asset() { :; }
  update_gamescope >/dev/null
  [ "$updated_gamescope" = 1 ]
)
[ -e "$workdir/gamescope-upgrade" ]
[ ! -e "$workdir/unexpected-gamescope-reinstall-newer" ]

# Release asset digests: each digest is paired with its own download URL,
# whatever the field order, and assets without a digest stay unverified.
# The uploader object carries a url of its own that must not split an asset.
release_json=$(cat <<'JSON'
{
  "url": "https://api.github.com/repos/Open-Pantheon/Hermes/releases/1",
  "assets": [
    {
      "url": "https://api.github.com/repos/Open-Pantheon/Hermes/releases/assets/11",
      "name": "hermes_0.7.0_ubuntu26.04_amd64.deb",
      "digest": "sha256:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
      "uploader": { "login": "MrOz59", "url": "https://api.github.com/users/MrOz59" },
      "browser_download_url": "https://github.com/Open-Pantheon/Hermes/releases/download/v0.7.0/hermes_0.7.0_ubuntu26.04_amd64.deb"
    },
    {
      "url": "https://api.github.com/repos/Open-Pantheon/Hermes/releases/assets/12",
      "browser_download_url": "https://github.com/Open-Pantheon/Hermes/releases/download/v0.7.0/hermes-streaming-0.7.0-1-x86_64.pkg.tar.zst",
      "digest": "sha256:bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
    },
    {
      "url": "https://api.github.com/repos/Open-Pantheon/Hermes/releases/assets/13",
      "digest": null,
      "browser_download_url": "https://github.com/Open-Pantheon/Hermes/releases/download/v0.7.0/hermes-0.7.0-1.fc44.x86_64.rpm"
    }
  ]
}
JSON
)
(
  rm -f "$workdir/asset-digests"
  record_asset_digests "$release_json"
  [ "$(asset_digest 'https://github.com/Open-Pantheon/Hermes/releases/download/v0.7.0/hermes_0.7.0_ubuntu26.04_amd64.deb')" = "$(printf 'a%.0s' {1..64})" ]
  [ "$(asset_digest 'https://github.com/Open-Pantheon/Hermes/releases/download/v0.7.0/hermes-streaming-0.7.0-1-x86_64.pkg.tar.zst')" = "$(printf 'b%.0s' {1..64})" ]
  [ -z "$(asset_digest 'https://github.com/Open-Pantheon/Hermes/releases/download/v0.7.0/hermes-0.7.0-1.fc44.x86_64.rpm')" ]
  # The same pairing holds for a response on a single line.
  rm -f "$workdir/asset-digests"
  record_asset_digests "$(printf '%s' "$release_json" | tr -d '\n')"
  [ "$(asset_digest 'https://github.com/Open-Pantheon/Hermes/releases/download/v0.7.0/hermes-streaming-0.7.0-1-x86_64.pkg.tar.zst')" = "$(printf 'b%.0s' {1..64})" ]
)

# A download that does not match GitHub's digest is refused; a matching one
# and one with no published digest are accepted.
printf 'hermes package\n' > "$workdir/remote/hermes_0.7.0_ubuntu26.04_amd64.deb"
good_digest=$(sha256sum "$workdir/remote/hermes_0.7.0_ubuntu26.04_amd64.deb")
good_digest=${good_digest%% *}
(
  rm -f "$workdir/asset-digests"
  printf 'file://%s %s\n' "$workdir/remote/hermes_0.7.0_ubuntu26.04_amd64.deb" "$good_digest" > "$workdir/asset-digests"
  download_verified "file://$workdir/remote/hermes_0.7.0_ubuntu26.04_amd64.deb" "$workdir/downloaded/hermes.deb" >/dev/null
  download_verified "file://$workdir/remote/$filename" "$workdir/downloaded/unlisted.deb" >/dev/null 2>&1
)
if (
  printf 'file://%s %s\n' "$workdir/remote/hermes_0.7.0_ubuntu26.04_amd64.deb" "$(printf 'c%.0s' {1..64})" > "$workdir/asset-digests"
  download_verified "file://$workdir/remote/hermes_0.7.0_ubuntu26.04_amd64.deb" "$workdir/downloaded/hermes.deb" >/dev/null 2>&1
); then
  echo "FAIL: a download that does not match GitHub's digest was accepted" >&2
  exit 1
fi
rm -f "$workdir/asset-digests"

# A GitHub token is sent as a header on stdin, never as a curl argument.
(
  GITHUB_TOKEN=secret-token
  curl() {
    printf '%s\n' "$*" > "$workdir/curl-args"
    cat > "$workdir/curl-stdin"
  }
  github_api https://api.github.com/repos/Open-Pantheon/Hermes/releases/latest
)
grep -q -- '-H @-' "$workdir/curl-args"
if grep -q secret-token "$workdir/curl-args"; then
  echo "FAIL: the GitHub token was passed on the command line" >&2
  exit 1
fi
grep -qx 'Authorization: Bearer secret-token' "$workdir/curl-stdin"

# Debug packages published beside the real ones are never selected.
(
  distro=arch
  assets='https://example.invalid/hermes-streaming-debug-0.7.0-1-x86_64.pkg.tar.zst
https://example.invalid/hermes-streaming-0.7.0-1-x86_64.pkg.tar.zst'
  [ "$(release_asset_url "$assets" "$(hermes_package_pattern)")" = 'https://example.invalid/hermes-streaming-0.7.0-1-x86_64.pkg.tar.zst' ]
  if hermes_asset_version 'https://example.invalid/hermes-streaming-debug-0.7.0-1-x86_64.pkg.tar.zst' >/dev/null; then
    echo "FAIL: a debug package was parsed as Hermes" >&2
    exit 1
  fi
  assets='https://example.invalid/gamescope-hermes-debug-3.17.0.r1.gabc1234-1-x86_64.pkg.tar.zst
https://example.invalid/gamescope-hermes-3.17.0.r1.gabc1234-1-x86_64.pkg.tar.zst'
  [ "$(release_asset_url "$assets" "$(gamescope_package_pattern)")" = 'https://example.invalid/gamescope-hermes-3.17.0.r1.gabc1234-1-x86_64.pkg.tar.zst' ]
  distro=fedora
  distro_version=44
  assets='https://example.invalid/hermes-debuginfo-0.7.0-1.fc44.x86_64.rpm
https://example.invalid/hermes-0.7.0-1.fc44.x86_64.rpm'
  [ "$(release_asset_url "$assets" "$(hermes_package_pattern)")" = 'https://example.invalid/hermes-0.7.0-1.fc44.x86_64.rpm' ]
)

# Fedora's noarch Hermes-KMS packages: the exact release when published,
# otherwise another Fedora build of the same version, never the other kind.
kms_assets='https://example.invalid/hermes-kms-seatd-0.4.1-1.fc44.noarch.rpm
https://example.invalid/hermes-kms-dkms-0.4.1-1.fc44.noarch.rpm
https://example.invalid/hermes-kms-dkms_0.4.1-1_all.deb
https://example.invalid/hermes-kms-seatd_0.4.1-1_all.deb
https://example.invalid/hermes-kms-dkms-git-0.4.1.r284.gab12cd3-1-any.pkg.tar.zst
https://example.invalid/hermes-kms-seatd-git-0.4.1.r284.gab12cd3-1-any.pkg.tar.zst
https://example.invalid/SHA256SUMS'
(
  distro=fedora
  distro_version=44
  [ "$(kms_package_url "$kms_assets" core)" = 'https://example.invalid/hermes-kms-dkms-0.4.1-1.fc44.noarch.rpm' ]
  [ "$(kms_package_url "$kms_assets" broker)" = 'https://example.invalid/hermes-kms-seatd-0.4.1-1.fc44.noarch.rpm' ]
  distro_version=45
  [ "$(kms_package_url "$kms_assets" core 2>/dev/null)" = 'https://example.invalid/hermes-kms-dkms-0.4.1-1.fc44.noarch.rpm' ]
  [ "$(kms_package_url "$kms_assets" broker 2>/dev/null)" = 'https://example.invalid/hermes-kms-seatd-0.4.1-1.fc44.noarch.rpm' ]
  distro=ubuntu
  [ "$(kms_package_url "$kms_assets" core)" = 'https://example.invalid/hermes-kms-dkms_0.4.1-1_all.deb' ]
  [ "$(kms_package_url "$kms_assets" broker)" = 'https://example.invalid/hermes-kms-seatd_0.4.1-1_all.deb' ]
  distro=arch
  [ "$(kms_package_url "$kms_assets" core)" = 'https://example.invalid/hermes-kms-dkms-git-0.4.1.r284.gab12cd3-1-any.pkg.tar.zst' ]
  [ "$(kms_package_url "$kms_assets" broker)" = 'https://example.invalid/hermes-kms-seatd-git-0.4.1.r284.gab12cd3-1-any.pkg.tar.zst' ]
)

# Config reads follow Hermes: the last assignment wins, booleans as it parses.
(
  XDG_CONFIG_HOME="$workdir/config-read"
  conf=$(config_file)
  mkdir -p "$(dirname "$conf")"
  printf 'isolation_method = gamescope\n  isolation_method =  kwin_virtual  \nhermes_kms_isolated_sessions = Enabled\n' > "$conf"
  [ "$(config_value isolation_method)" = kwin_virtual ]
  config_flag_enabled hermes_kms_isolated_sessions
  printf 'hermes_kms_isolated_sessions = false\n' > "$conf"
  if config_flag_enabled hermes_kms_isolated_sessions; then
    echo "FAIL: a disabled flag was read as enabled" >&2
    exit 1
  fi
  [ -z "$(config_value isolation_method)" ]
)

# Without a working Gamescope, a build that reads isolation_method gets
# kwin_virtual; with one, the default is left alone; 0.7.0 gets neither.
isolation_case() {
  # $1 = supports isolation_method, $2 = Gamescope ready, $3 = existing value
  (
    supports=$1 ready=$2
    XDG_CONFIG_HOME="$workdir/config-isolation-$1-$2-$3"
    config_backed_up=0
    conf=$(config_file)
    mkdir -p "$(dirname "$conf")"
    : > "$conf"
    [ "$3" = none ] || printf 'isolation_method = %s\n' "$3" > "$conf"
    hermes_supports_isolation_method() { [ "$supports" = yes ]; }
    gamescope_isolation_ready() { [ "$ready" = yes ]; }
    did_isolated=0
    [ "$ready" = yes ] && did_isolated=1
    ASSUME_YES=1
    configure_isolation_method >/dev/null
    config_value isolation_method
  )
}
[ "$(isolation_case yes no none)" = kwin_virtual ]
[ "$(isolation_case yes no gamescope)" = kwin_virtual ]
[ "$(isolation_case yes yes none)" = "" ]
[ "$(isolation_case yes no kwin_virtual)" = kwin_virtual ]
[ "$(isolation_case yes yes kwin_virtual)" = gamescope ]
[ "$(isolation_case no no none)" = "" ]

# After an update, a broken gamescope method is reported but --yes does not
# change the configuration.
(
  XDG_CONFIG_HOME="$workdir/config-update-isolation"
  conf=$(config_file)
  mkdir -p "$(dirname "$conf")"
  printf 'hermes_kms_isolated_sessions = enabled\n' > "$conf"
  hermes_supports_isolation_method() { return 0; }
  gamescope_isolation_ready() { return 1; }
  ASSUME_YES=1
  notes=()
  update_isolation_method >/dev/null
  [ -z "$(config_value isolation_method)" ]
  [ "${#notes[@]}" -eq 1 ]
)
(
  XDG_CONFIG_HOME="$workdir/config-update-isolation-ok"
  conf=$(config_file)
  mkdir -p "$(dirname "$conf")"
  printf 'hermes_kms_isolated_sessions = enabled\nisolation_method = kwin_virtual\n' > "$conf"
  hermes_supports_isolation_method() { return 0; }
  gamescope_isolation_ready() { return 1; }
  if isolation_method_broken; then
    echo "FAIL: kwin_virtual was reported as a broken isolation method" >&2
    exit 1
  fi
)

# Broker allow files keep their entries, gain the user once, stay root-owned.
(
  USER=streamer
  mkdir -p "$workdir/etc"
  existing="$workdir/etc/card-broker.allow"
  printf '# comment\nother\n' > "$existing"
  as_root() { printf '%s\n' "$*" > "$workdir/broker-install"; }
  grant_broker_user "$existing" >/dev/null
  grep -q -- '-m 0644 -o root -g root' "$workdir/broker-install"
  grep -qx other "$workdir/card-broker.allow"
  [ "$(tail -n1 "$workdir/card-broker.allow")" = streamer ]
  printf 'other\n  streamer  # Hermes\n' > "$existing"
  rm -f "$workdir/broker-install"
  grant_broker_user "$existing" >/dev/null
  [ ! -e "$workdir/broker-install" ]
)

# Both brokers stay off under --yes.
(
  ASSUME_YES=1
  DRY_RUN=0
  grant_broker_user() { touch "$workdir/unexpected-broker"; }
  as_root() { touch "$workdir/unexpected-broker"; }
  setup_optional_brokers >/dev/null
)
[ ! -e "$workdir/unexpected-broker" ]

# GitHub writes the "+" of a nightly version as %2B in download URLs; the
# installed package reports it with "+", and both must compare as the same.
(
  distro=fedora
  distro_version=45
  candidate=$(hermes_asset_version 'https://example.invalid/hermes-0.7.0%2B38c8825-1.fc45.x86_64.rpm')
  [ "$candidate" = '0.7.0+38c8825-1.fc45' ]
  [ "$(candidate_relation '0.7.0+38c8825-1.fc45' "$candidate")" = same ]
  distro=ubuntu
  distro_version=24.04
  candidate=$(hermes_asset_version 'https://example.invalid/hermes_0.7.0%2B38c8825_ubuntu24.04_amd64.deb')
  [ "$candidate" = '0.7.0+38c8825' ]
  [ "$(url_basename 'https://example.invalid/hermes_0.7.0%2B38c8825_ubuntu24.04_amd64.deb')" = 'hermes_0.7.0+38c8825_ubuntu24.04_amd64.deb' ]
)

# A release lookup that fails (offline, rate limited) aborts; it is not a
# missing package and never offers the nightly channel.
if (
  CHANNEL=release
  distro=ubuntu
  distro_version=24.04
  release_assets() {
    [ "$2" != nightly ] || touch "$workdir/nightly-after-api-failure"
    return 1
  }
  ask() { touch "$workdir/asked-after-api-failure"; return 0; }
  install_hermes >/dev/null 2>&1
); then
  echo "FAIL: a failed release lookup did not abort" >&2
  exit 1
fi
[ ! -e "$workdir/nightly-after-api-failure" ]
[ ! -e "$workdir/asked-after-api-failure" ]

# Pre-login setup is optional and stages only a read-only host render rule.
(
  DRY_RUN=1
  ASSUME_YES=1
  kms_ready=1
  as_root() { touch "$workdir/unexpected-prelogin-command"; }
  setup_prelogin >/dev/null
  [ "$did_prelogin" = 0 ]
  [ ! -e "$workdir/99-hermes-kms-prelogin-access.rules" ]

  configure_prelogin_render_access >/dev/null
  rule="$workdir/99-hermes-kms-prelogin-access.rules"
  [ "$(grep -c '^ACTION' "$rule")" -eq 2 ]
  [ "$(grep -c 'ATTRS{hermes_kms_access_uid}=="", GROUP:="hermes-kms-prelogin", MODE:="0640"$' "$rule")" -eq 2 ]
  grep -Fq 'ATTRS{hermes_kms_role}=="host"' "$rule"
  grep -Fq 'DEVPATH=="*/platform/hermes-kms/drm/renderD*", ATTRS{hermes_kms_role}=="general"' "$rule"
)
[ ! -e "$workdir/unexpected-prelogin-command" ]

# The access-only entrypoint uses the same rule without installer preflight.
(
  output="$workdir/prelogin-access-only"
  id() {
    case "$1" in
      -u) printf '%s\n' 1000 ;;
      -un) printf '%s\n' hermes-test ;;
      *) return 1 ;;
    esac
  }
  preflight() { exit 1; }
  as_root() { exit 1; }
  trap on_exit EXIT
  main --prelogin-access --dry-run > "$output" 2>&1
  grep -Fq 'read-only access to the Hermes-KMS host render node' "$output"
  [ -f "$workdir/99-hermes-kms-prelogin-access.rules" ]
)

# The pre-login CLI returns 1 when a valid enable is pending a reboot. Keep
# going only when systemd confirms that the boot unit and lingering are set.
for scenario in ready pending failed signing-blocked; do
  (
    kms_ready=1
    did_prelogin=0
    need_reboot=0
    notes=()
    XDG_CONFIG_HOME="$workdir/prelogin-$scenario"
    actions="$workdir/prelogin-actions-$scenario"
    ask() { return 0; }
    kms_secure_boot_problem() {
      [ "$scenario" = signing-blocked ] || return 1
      printf '%s\n' 'The installed driver is unsigned.'
    }
    configure_prelogin_render_access() { printf '%s\n' access >> "$actions"; }
    refresh_kms_boot_image() { printf '%s\n' initramfs >> "$actions"; }
    hermes() {
      case "$1" in
        --help) printf '%s\n' '--prelogin' ;;
        --prelogin)
          printf '%s\n' enable >> "$actions"
          [ "$scenario" = ready ]
          ;;
      esac
    }
    systemctl() {
      case "$*" in
        '--user is-enabled --quiet hermes.service') [ "$scenario" = pending ] ;;
        '--user cat hermes.service') printf '%s\n' 'WantedBy=default.target' ;;
        *) return 1 ;;
      esac
    }
    loginctl() { printf '%s\n' yes; }
    as_root() { printf '%s\n' input >> "$actions"; }
    setup_prelogin > /dev/null 2>&1
    if [ "$scenario" = signing-blocked ]; then
      [ ! -e "$actions" ]
      [ "$did_prelogin" = 0 ]
      [ "${#notes[@]}" -eq 1 ]
      exit 0
    fi
    [ "$(head -n2 "$actions")" = $'access\ninitramfs' ]
    [ "$(tail -n1 "$actions")" = enable ]
    [ "$(config_value virtual_display_backend)" = hermes_kms ]
    if [ "$scenario" = failed ]; then
      [ "$did_prelogin" = 0 ]
      [ "${#notes[@]}" -eq 1 ]
    else
      [ "$did_prelogin" = 1 ]
      [ "$need_reboot" = 1 ]
    fi
  )
done

(
  mokutil() { printf '%s\n' 'SecureBoot enabled'; }
  modinfo() {
    case "$2" in
      filename) printf '%s\n' /test/hermes_kms.ko ;;
      signer) return 0 ;;
    esac
  }
  signing_problem=$(kms_secure_boot_problem)
  grep -Fq 'installed Hermes-KMS module is unsigned' <<<"$signing_problem"
  DRY_RUN=1
  ! kms_secure_boot_problem
)

# Use temp files as stand-ins for the boot images. The working image must
# survive a failed build or a replacement without the expected options.
for scenario in matching no-driver refreshed wrong-options missing-driver failed-build; do
  (
    boot="$workdir/boot-$scenario"
    mkdir -p "$boot"
    image="$boot/initramfs-test.img"
    options="$boot/hermes-kms.conf"
    printf '%s\n' 'options hermes_kms session_devices=4' >"$options"
    printf '%s\n' 'old options' >"$image"
    if [ "$scenario" = matching ]; then
      cp -- "$options" "$image"
    fi
    sudo() {
      case "$1 $2 $3" in
        'mktemp -d --') shift; command mktemp "$@" ;;
        "lsinitrd -f $options") cat -- "$4" ;;
        "lsinitrd $image ")
          if [ "$scenario" != no-driver ]; then
            printf '%s\n' 'usr/lib/modules/test/extra/hermes_kms.ko.xz'
          fi
          ;;
        lsinitrd*)
          if [ "$scenario" != missing-driver ]; then
            printf '%s\n' 'usr/lib/modules/test/extra/hermes_kms.ko.xz'
          fi
          ;;
        *) return 1 ;;
      esac
    }
    as_root() {
      case "$1" in
        dracut)
          touch "$boot/built"
          case "$scenario" in
            failed-build) return 1 ;;
            wrong-options) printf '%s\n' 'wrong options' >"$3" ;;
            *) cp -- "$options" "$3" ;;
          esac
          ;;
        chown | chcon) return 0 ;;
        chmod | mv | rm) command "$@" ;;
        *) return 1 ;;
      esac
    }
    result=0
    refresh_fedora_kms_image test "$image" "$options" >/dev/null 2>&1 || result=$?
    case "$scenario" in
      matching | no-driver) [ "$result" = 0 ] && [ ! -e "$boot/built" ] ;;
      refreshed) [ "$result" = 0 ] && [ -e "$boot/built" ] && cmp -s -- "$options" "$image" ;;
      *) [ "$result" = 1 ] && [ -e "$boot/built" ] && grep -Fxq 'old options' "$image" ;;
    esac
    ! compgen -G "$boot/.hermes-kms-initramfs.*" >/dev/null
  )
done

# The stable package remains the default even when main source is available.
# Selecting main bypasses the release lookup instead of falling back to it.
for scenario in package main tag already-main; do
  (
    DRY_RUN=1
    distro=fedora
    distro_version=45
    events="$workdir/kms-route-$scenario"
    : >"$events"
    ask() {
      case "$1" in
        'Install Hermes-KMS?' | 'Make Hermes-KMS Hermes'*) return 0 ;;
        'Build Hermes-KMS from upstream main (experimental)?') [ "$scenario" = main ] ;;
        'Build Hermes-KMS from its stable release tag?') [ "$scenario" = tag ] ;;
        *) return 1 ;;
      esac
    }
    keep_installed_kms_main() { [ "$scenario" = already-main ]; }
    installed_package_version() { return 1; }
    pkg_install() { :; }
    release_assets() {
      printf 'release\n' >>"$events"
      kms_release_files v0.5.0 SHA256SUMS
      if [ "$scenario" = package ]; then
        kms_release_files v0.5.0 hermes-kms-dkms-0.5.0-1.fc45.noarch.rpm
      fi
    }
    download_checked_kms() { printf 'checksum\n' >>"$events"; }
    install_local_package() { printf 'package\n' >>"$events"; }
    run() { printf '%s\n' "$*" >>"$events"; }
    as_root() { printf '%s\n' "$*" >>"$events"; }
    set_config() { :; }
    install_kms >/dev/null 2>&1
    case "$scenario" in
      package) [ "$(cat "$events")" = $'release\nchecksum\npackage' ] ;;
      main | tag)
        ref=$KMS_DEVELOPMENT_BRANCH
        if [ "$scenario" = tag ]; then ref=v0.5.0; fi
        grep -Fq -- "--branch $ref " "$events"
        grep -Fq 'dkms-install' "$events"
        ! grep -Fxq 'package' "$events"
        if [ "$scenario" = main ]; then ! grep -Fxq 'release' "$events"; fi
        ;;
      already-main) [ ! -s "$events" ] ;;
    esac
  )
done

(
  DRY_RUN=0
  distro=ubuntu
  installed_package_version() { printf '0.4.1-1\n'; }
  pkg_install() { exit 91; }
  run() { exit 92; }
  ! install_kms_from_source main >/dev/null 2>&1
)

(
  DRY_RUN=0
  distro=ubuntu
  workdir="$workdir/kms-development"
  source_dir="$workdir/Hermes-KMS"
  expected_commit=0123456789abcdef0123456789abcdef01234567
  installed_package_version() { return 1; }
  pkg_install() { :; }
  run() {
    [ "$1" = git ] && [ "$2" = clone ]
    mkdir -p "$source_dir/kernel/hermes-kms"
    cat >"$source_dir/kernel/hermes-kms/hermes_kms.c" <<'EOF'
#define HERMES_KMS_DRIVER_MAJOR 0
#define HERMES_KMS_DRIVER_MINOR 5
#define HERMES_KMS_DRIVER_PATCH 2
EOF
  }
  git() { printf '%s\n' "$expected_commit"; }
  as_root() {
    [ "$*" = "make -C $source_dir dkms-install" ]
    mkdir -p "$workdir/usr-src/hermes-kms-0.5.2"
    cp -r "$source_dir/kernel" "$workdir/usr-src/hermes-kms-0.5.2/"
  }
  install_kms_from_source main >/dev/null
  [ "$kms_expected_version:$broker_from_source:$kms_source_dir" = "0.5.2:1:$source_dir" ]
  dkms() { printf 'hermes-kms/0.5.2, %s, x86_64: installed\n' "$(uname -r)"; }
  verify_kms_installed >/dev/null
  # The implementation was loaded from install.sh at the top of the file.
  # shellcheck disable=SC2218
  provenance=$(kms_main_provenance "$workdir/usr-src")
  [ "$provenance" = "0.5.2 $expected_commit" ]

  # The updater must stop before the release lookup even if main and the
  # stable source tag advertise the same DKMS version.
  kms_main_provenance() { printf '0.4.1 %s\n' "$expected_commit"; }
  dkms() { printf 'hermes-kms/0.4.1, %s, x86_64: installed\n' "$(uname -r)"; }
  kms_installed_version() { exit 93; }
  release_assets() { exit 94; }
  update_kms >/dev/null
  [ "$kms_ready" = 1 ]
)

# Fedora's package-managed source path never erases the native driver before
# a replacement is built. Verify failure and optional-broker behavior without
# touching RPM, DKMS, or system files.
for scenario in upgrade core-only dry-run mismatch build-fail downgraded package-rejected module-mismatch; do
  (
    distro=fedora
    DRY_RUN=0
    kms_expected_version=0.4.1
    workdir="$workdir/fedora-source-$scenario"
    src="$workdir/source"
    events="$workdir/events"
    expected_commit=0123456789abcdef0123456789abcdef01234567
    new_version=0.4.1-90.git.123456789.0123456789ab.fc45
    mkdir -p "$src/packaging/rpm"
    : >"$events"
    cat >"$src/packaging/rpm/hermes-kms.spec" <<'EOF'
Release: 1%{?dist}
%install
%posttrans
        if ! dkms build -m hermes-kms -v %{version} \
             -k "$(uname -r)" ||
           ! dkms install -m hermes-kms -v %{version} --force; then
            echo no
        fi
EOF
    if [ "$scenario" = dry-run ]; then DRY_RUN=1; fi
    installed_package_version() {
      if [ "$scenario" = core-only ] && [ "$1" = hermes-kms-seatd ]; then return 1; fi
      if [ "$scenario" = mismatch ]; then printf '%s\n' 0.4.2-1.fc45
      elif grep -Fxq transaction "$events"; then printf '%s\n' "$new_version"
      else printf '%s\n' 0.4.1-1.fc45; fi
    }
    pkg_install() { [ "$*" = rpm-build ]; }
    git() {
      case "$3" in
        show) printf '%s\n' 123456789 ;;
        archive) printf 'archive\n' >>"$events" ;;
        *) return 1 ;;
      esac
    }
    rpm() {
      case "$1" in
        -q) printf '0\n' ;;
        -qp) printf '%s\n' "$new_version" ;;
        --eval) if [ "$scenario" = downgraded ]; then printf '%s\n' -1; else printf '1\n'; fi ;;
        *) return 1 ;;
      esac
    }
    run() {
      case "$1" in
        make)
          [ "$*" = "make -C $src modules" ]
          printf 'compile\n' >>"$events"
          [ "$scenario" != build-fail ]
          ;;
        rpmbuild)
          out="$workdir/hermes-kms-rpm/RPMS"
          printf 'rpm-build\n' >>"$events"
          grep -Fq 'dkms build --force' "$workdir/hermes-kms-rpm/SPECS/hermes-kms.spec"
          grep -Fq '! hermes_kms_replacement_key_matches ||' "$workdir/hermes-kms-rpm/SPECS/hermes-kms.spec"
          grep -Fq "$expected_commit" "$workdir/hermes-kms-rpm/SPECS/hermes-kms.spec"
          touch "$out/hermes-kms-dkms-$new_version.noarch.rpm" "$out/hermes-kms-seatd-$new_version.noarch.rpm"
          ;;
        rpm)
          [ "$2 $3" = '--checksig --nosignature' ]
          printf 'digests\n' >>"$events"
          ;;
        *) return 1 ;;
      esac
    }
    install_local_package() {
      if [ "$scenario" = package-rejected ]; then return 1; fi
      if [ "$scenario" = core-only ]; then [ "$#" = 1 ] || return 86; else [ "$#" = 2 ] || return 87; fi
      printf 'transaction\n' >>"$events"
    }
    modinfo() { printf '%s\n' /lib/modules/test/hermes_kms.ko.xz; }
    cmp() { [ "$scenario" != module-mismatch ]; }
    result=0
    install_fedora_kms_source_packages "$src" "$expected_commit" >/dev/null 2>&1 || result=$?
    case "$scenario" in
      upgrade | core-only)
        [ "$result" = 0 ]
        [ "$(cat "$events")" = $'compile\narchive\nrpm-build\ndigests\ntransaction' ]
        [ -n "$kms_fedora_broker_rpm" ]
        ;;
      dry-run) [ "$result" = 0 ] && [ ! -s "$events" ] ;;
      mismatch) [ "$result" = 1 ] && [ ! -s "$events" ] ;;
      build-fail) [ "$result" = 1 ] && [ "$(cat "$events")" = compile ] ;;
      downgraded | package-rejected)
        [ "$result" = 1 ] && ! grep -Fxq transaction "$events"
        ;;
      module-mismatch) [ "$result" = 1 ] && grep -Fxq transaction "$events" ;;
    esac
  )
done

# On a Fedora host with package-managed KMS, development-source dry runs
# take the native RPM path instead of invoking the unmanaged install target.
(
  DRY_RUN=1
  distro=fedora
  installed_package_version() { printf '0.4.1-1.fc45\n'; }
  pkg_install() { :; }
  run() { [ "$1 $2" = 'git clone' ] && [ "$7" = main ]; }
  as_root() { exit 92; }
  install_kms_from_source main >"$workdir/fedora-managed-dry-run"
  grep -Fq 'upgrade the installed core and any installed broker together' "$workdir/fedora-managed-dry-run"
)

# An already installed matching Fedora broker remains usable on a new
# invocation even when the original cloned source/artifact has been cleaned up.
(
  distro=fedora
  DRY_RUN=1
  broker_from_source=1
  kms_source_dir=""
  kms_fedora_broker_rpm=""
  installed_package_version() { printf '0.4.1-90.git.123456789.0123456789ab.fc45\n'; }
  pkg_install() { :; }
  as_root() { [ "$1 $2" = '/usr/lib/hermes-kms/hermes-kms-setup configure' ]; }
  install_local_package() { exit 91; }
  install_kms_broker >/dev/null
  [ "$did_broker" = 1 ]
)

# Which systems count as tested, which have a package of their own, and the
# package family and release of the others.
detect() {
  local release=$1 family=${2:-}
  printf '%b' "$release" >"$workdir/os-release"
  (
    os_release_file() { printf '%s\n' "$workdir/os-release"; }
    package_database_family() { [ -n "$family" ] && printf '%s\n' "$family"; }
    # Not from the host this test runs on.
    rpm() { :; }
    detect_distro
    printf '%s|%s|%s|%s|%s\n' "$distro" "$distro_version" "$distro_tested" "$distro_packaged" "${apt_guard[*]-}"
  )
}
[ "$(detect 'ID=arch\n')" = 'arch||1|1|' ]
[ "$(detect 'ID=cachyos\nID_LIKE=arch\n')" = 'arch||1|1|' ]
[ "$(detect 'ID=ubuntu\nVERSION_ID="26.04"\n')" = 'ubuntu|26.04|1|1|' ]
[ "$(detect 'ID=fedora\nVERSION_ID=45\n')" = 'fedora|45|1|1|' ]
[ "$(detect 'ID=ubuntu\nVERSION_ID="26.10"\n')" = 'ubuntu|26.10|0|0|--no-remove' ]
[ "$(detect 'ID=linuxmint\nID_LIKE="ubuntu debian"\nVERSION_ID="22.2"\nUBUNTU_CODENAME=noble\n')" = 'ubuntu|24.04|0|0|--no-remove' ]
[ "$(detect 'ID=nobara\nID_LIKE="rhel centos fedora"\nVERSION_ID=44\n')" = 'fedora|44|0|0|--no-remove' ]
# These need no question, but the package was built for Ubuntu: it is checked.
[ "$(detect 'ID=pika\nID_LIKE=debian\nVERSION_ID="4"\n' ubuntu)" = 'ubuntu|4|1|0|--no-remove' ]
[ "$(detect 'ID=debian\nVERSION_CODENAME=forky\n' ubuntu)" = 'ubuntu||1|0|--no-remove' ]
# Debian's releases have libraries older than the packages need.
[ "$(detect 'ID=debian\nVERSION_ID="13"\n' ubuntu)" = 'ubuntu|13|0|0|--no-remove' ]
[ "$(detect 'ID=somethingnew\n' arch)" = 'arch||0|0|--no-remove' ]
# Values in the caller's environment are not taken for the system's.
[ "$(ID=arch VERSION_ID=1 detect 'NAME=x\n' ubuntu)" = 'ubuntu||0|0|--no-remove' ]

# An untested system is confirmed by a person: --yes does not answer, and
# without a terminal nothing is changed and no issue is asked for.
confirm() (
  trap on_exit EXIT
  workdir=""
  ASSUME_YES=1
  distro=ubuntu
  distro_label="Some OS"
  distro_checked=1
  distro_tested=${3:-0}
  terminal=$1
  has_terminal() { "$terminal"; }
  ask_terminal() { printf 'asked: %s\n' "$*"; [ "$2" = "$answer" ]; }
  answer=$2
  confirm_untested_system
  echo "went on"
)
confirm true y >"$workdir/confirm-yes" 2>&1
grep -Fxq 'asked: Continue on this untested system? y n' "$workdir/confirm-yes"
grep -Fxq 'went on' "$workdir/confirm-yes"
confirm true n >"$workdir/confirm-no" 2>&1
grep -Fq 'Nothing was changed' "$workdir/confirm-no"
if grep -Fxq 'went on' "$workdir/confirm-no"; then exit 1; fi
if confirm false y >"$workdir/confirm-none" 2>&1; then
  echo "FAIL: an untested system was accepted with nobody to ask" >&2
  exit 1
fi
grep -Fq 'no terminal to ask in' "$workdir/confirm-none"
if grep -Eq 'asked:|went on|open an issue' "$workdir/confirm-none"; then exit 1; fi
[ "$(confirm false n 1)" = 'went on' ]

# Without a package manager it knows, the installer stops, names what it
# found, and does not call Hermes incompatible.
if (
  trap on_exit EXIT
  workdir=""
  os_release_file() { return 1; }
  package_database_family() { return 1; }
  other_package_managers() { echo zypper; }
  detect_distro
) >"$workdir/no-manager" 2>&1; then
  echo "FAIL: a system without apt, dnf or pacman was accepted" >&2
  exit 1
fi
grep -Fq 'found zypper on this distribution' "$workdir/no-manager"
grep -Fq 'does not mean that Hermes is incompatible' "$workdir/no-manager"
grep -Fq 'issues/new?template=04-install-build.yml' "$workdir/no-manager"
[ -f "$repo_dir/.github/ISSUE_TEMPLATE/04-install-build.yml" ]

# The named base comes first when it has a package, then the newest.
hermes_assets='https://example.invalid/hermes_0.9.0_ubuntu24.04_amd64.deb
https://example.invalid/hermes_0.9.0_ubuntu28.04_amd64.deb
https://example.invalid/hermes_0.9.0_ubuntu26.04_amd64.deb
https://example.invalid/hermes-debuginfo-0.9.0-1.fc46.x86_64.rpm
https://example.invalid/hermes-0.9.0-1.fc44.x86_64.rpm
https://example.invalid/hermes-0.9.0-1.fc45.x86_64.rpm'
(
  distro_packaged=0
  distro=ubuntu
  distro_version=4
  order_package_releases "$hermes_assets"
  [ "${release_candidates[*]}:$distro_version" = '28.04 26.04 24.04:28.04' ]
  distro_version=24.04
  order_package_releases "$hermes_assets"
  [ "${release_candidates[*]}:$distro_version" = '24.04 28.04 26.04:24.04' ]
  distro=fedora
  distro_version=10
  order_package_releases "$hermes_assets"
  [ "${release_candidates[*]}" = '45 44' ]
  # A system with a package of its own never gets another.
  distro_packaged=1
  release_candidates=()
  distro=ubuntu
  distro_version=26.04
  order_package_releases "$hermes_assets"
  [ "${#release_candidates[@]}:$distro_version" = 0:26.04 ]
)

# The first package that fits is installed; when none does, nothing is.
for fitting in 26.04 none; do
  (
    trap on_exit EXIT
    distro=ubuntu
    distro_version=4
    distro_packaged=0
    distro_checked=1
    distro_label="Some OS"
    apt_guard=(--no-remove)
    workdir="$workdir/fit-$fitting"
    mkdir -p "$workdir"
    log="$workdir/../fit-$fitting.log"
    release_assets() { printf '%s\n' "$hermes_assets"; }
    download() { : >"$2"; }
    package_fits() { [[ "$1" == *"ubuntu${fitting}_"* ]]; }
    as_root() { printf '%s\n' "$*" >>"$log"; }
    install_hermes >/dev/null
  ) 2>"$workdir/fit-$fitting.err" || [ "$fitting" = none ]
done
grep -Eq '^apt-get install -y --no-remove .*/hermes_0[.]9[.]0_ubuntu26[.]04_amd64[.]deb$' "$workdir/fit-26.04.log"
[ "$(wc -l <"$workdir/fit-26.04.log")" -eq 1 ]
[ ! -e "$workdir/fit-none.log" ]
grep -Fq 'nothing was installed' "$workdir/fit-none.err"
grep -Fq 'does not mean that Hermes is incompatible with Some OS' "$workdir/fit-none.err"

# An error for a recommended package does not undo an installed Hermes.
(
  distro=ubuntu
  notes=()
  dpkg-query() {
    case "$*" in
      *hermes) printf 'installed 0.9.0' ;;
      *) printf 'installed bash\nhalf-configured evdi-dkms\n' ;;
    esac
  }
  keep_hermes_after_error 0.9.0 2>/dev/null
  [[ "${notes[0]}" == *'apt-get remove evdi-dkms' ]]
  if (keep_hermes_after_error 0.9.1) 2>/dev/null; then
    echo "FAIL: an old Hermes was taken for the new one" >&2
    exit 1
  fi
)

# Missing kernel headers skip the driver; the installation goes on.
(
  distro=ubuntu
  notes=()
  kms_ready=0
  ask() { [ "$2" = y ]; }
  keep_installed_kms_main() { return 1; }
  kernel_headers_present() { return 1; }
  pkg_install() { return 100; }
  release_assets() { exit 95; }
  install_kms >/dev/null 2>&1
  [ "$kms_ready" = 0 ]
  [[ "${notes[0]}" == *'install the headers for kernel'* ]]
)
# Headers that are already there do not need their package.
(
  distro=ubuntu
  kernel_headers_present() { return 0; }
  pkg_install() { [[ "$*" != *linux-headers* ]]; }
  install_driver_build_tools >/dev/null
)

# A command that ends the run is named, instead of the output just stopping.
if (
  trap on_exit EXIT
  workdir=""
  distro_checked=1
  step "Some step"
  run false
) >"$workdir/unexplained" 2>&1; then
  exit 1
fi
grep -Fq 'the installer stopped during "Some step"' "$workdir/unexplained"
grep -Fq 'last command it ran was: false' "$workdir/unexplained"

echo "Installer offline helper tests passed."
