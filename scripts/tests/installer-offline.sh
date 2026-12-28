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


# The other tests run on an installed kernel, also in a container.
kernel_modules_dir="$workdir/modules"
mkdir -p "$kernel_modules_dir/$(uname -r)/kernel"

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

# A newer package is installed after a backup of the configuration.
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
  update_hermes >/dev/null
  [ "$updated_hermes" = 1 ]
)
[ -f "$workdir/update-installed" ]
[ -f "$workdir/update-backup" ]

# A nightly of the installed stable version is an update on Fedora too.
while read -r expected installed candidate; do
  result=$(distro=fedora; candidate_relation "$installed" "$candidate")
  [ "$result" = "$expected" ] || { echo "FAIL: candidate_relation $installed $candidate: $result" >&2; exit 1; }
done <<'EOF'
newer 0.8.1-1.fc44 0.8.1+abcdef1-1.fc44
older 0.8.1+abcdef1-1.fc44 0.8.1-1.fc44
newer 0.8.1+abcdef1-1.fc44 0.8.2-1.fc44
newer 0.8.1-1.fc44 0.8.1-2.fc44
older 0.10.0-1.fc44 0.9.9-1.fc44
same 0.8.1-1.fc44 0.8.1-1.fc44
EOF

# The commit in a nightly's version does not order builds: --yes must update to
# one that sorts lower, and apt must be told to accept it. The time in newer ones
# does order them.
while read -r expected first second; do
  if unordered_builds "$first" "$second"; then result=yes; else result=no; fi
  [ "$result" = "$expected" ] || { echo "FAIL: unordered_builds $first $second: $result" >&2; exit 1; }
done <<'EOF'
yes 0.8.1+733a73f-1 0.8.1+18f9c58-1
yes 0.8.1+733a73f-1.fc45 0.8.1+18f9c58-1.fc44
yes 0.8.1+733a73f 0.8.1+18f9c58
no 0.8.1+18f9c58-1 0.8.1+18f9c58-1
no 0.9.0+733a73f-1 0.8.1+18f9c58-1
no 0.8.1-1 0.8.1+18f9c58-1
yes 0.8.1+20261224105536.3220e5b-1 0.8.1+fc9c58a-1
yes 0.8.1+fc9c58a-1 0.8.1+20261224105536.3220e5b-1
no 0.8.1+20261224105536.3220e5b-1 0.8.1+20261225105536.18f9c58-1
no 0.8.1+20261225105536.18f9c58-1 0.8.1+20261224105536.3220e5b-1
no 0.8.1+20261201.rc1.733a73f 0.8.1+18f9c58
EOF
for scenario in update install stable newer-version; do
  (
    distro=ubuntu
    distro_version=24.04
    CHANNEL=nightly
    ASSUME_YES=1
    current=0.8.1+733a73f
    [ "$scenario" != stable ] || CHANNEL=release
    [ "$scenario" != newer-version ] || current=0.9.0+733a73f
    installed_package_version() { echo "$current"; }
    release_assets() { echo 'https://example.invalid/hermes_0.8.1%2B18f9c58_ubuntu24.04_amd64.deb'; }
    download() { printf 'nightly' > "$2"; }
    backup_config_for_update() { :; }
    install_local_package() { printf '%s\n' "$*" > "$workdir/nightly-$scenario"; }
    if [ "$scenario" = install ]; then install_hermes; else update_hermes; fi >/dev/null
  )
done
for scenario in update install; do
  grep -q -- '^--allow-downgrades .*hermes_0.8.1+18f9c58_' "$workdir/nightly-$scenario"
done
[ ! -e "$workdir/nightly-stable" ]
[ ! -e "$workdir/nightly-newer-version" ]

# Running the installer again, or updating, does not replace Hermes with an older
# build unasked, on any package manager. "no" and --yes keep it and the run goes
# on, "yes" copies the configuration and installs. $older gets the question, a
# line for the copy and the command of the package manager.
older="$workdir/older"
older_build() {
  local run=$1 system=$2 answer=$3 stage=$4 have=$5 offered=$6 status
  rm -f "$older"
  # Not in a condition: that would turn off "set -e" inside, which main() has.
  set +e
  (
    set -e
    distro=$system distro_version=44 CHANNEL=$stage updated_hermes=0
    case "$system" in
      arch) offered="hermes-streaming-$offered-1-x86_64.pkg.tar.zst" ;;
      fedora) offered="hermes-$offered-1.fc44.x86_64.rpm" ;;
      ubuntu) offered="hermes_${offered}_ubuntu44_amd64.deb" ;;
    esac
    if [ "$answer" = --yes ]; then
      ASSUME_YES=1
    else
      ask() { printf '%s [%s]\n' "$1" "$2" >> "$older"; [ "$answer" = y ]; }
    fi
    installed_package_version() { echo "$have"; }
    dpkg-query() { printf '%s' "${dpkg_state:-installed}"; }
    release_assets() { echo "https://example.invalid/${offered/+/%2B}"; }
    download() { echo package > "$2"; }
    backup_config_for_update() { echo backup >> "$older"; }
    as_root() { printf '%s\n' "${*//"$workdir/"/}" >> "$older"; }
    "$run"
  ) > "$older.output" 2>&1
  status=$?
  set -e
  [ "$status" = 0 ] || { echo "FAIL: $*: exit $status" >&2; cat "$older.output" >&2; exit 1; }
}
older_did() {
  [ "$(cat "$older" 2>/dev/null || true)" = "$1" ] && return 0
  printf 'FAIL: older build, expected:\n%s\ngot:\n' "$1" >&2
  cat "$older" "$older.output" >&2
  exit 1
}
newer_nightly=0.8.1+20261227120000.1234567
older_nightly=0.8.1+20261226005222.7daf26d
while read -r system command; do
  case "$system" in arch) suffix=-1 ;; fedora) suffix=-1.fc44 ;; ubuntu) suffix="" ;; esac
  for run in install_hermes update_hermes; do
    for stage in release nightly; do
      offered=$older_nightly
      [ "$stage" = nightly ] || offered=0.8.1
      question="Explicitly downgrade Hermes $newer_nightly$suffix to $offered$suffix? [n]"
      older_build "$run" "$system" --yes "$stage" "$newer_nightly$suffix" "$offered"
      older_did ''
      grep -Fq "Installed: Hermes $newer_nightly$suffix" "$older.output"
      grep -Fq "Available: Hermes $offered$suffix ($stage)" "$older.output"
      older_build "$run" "$system" n "$stage" "$newer_nightly$suffix" "$offered"
      older_did "$question"
      older_build "$run" "$system" y "$stage" "$newer_nightly$suffix" "$offered"
      older_did "$question
backup
${command//VERSION/$offered}"
    done
  done
  # Not a downgrade: the first stable release after the nightly, the same
  # version again, and a nightly that cannot be put in order.
  older_build install_hermes "$system" --yes release "$older_nightly$suffix" 0.8.2
  command=${command/ --allow-downgrades/}
  older_did "${command//VERSION/0.8.2}"
  older_build install_hermes "$system" --yes release "0.8.1$suffix" 0.8.1
  older_did "${command//VERSION/0.8.1}"
  older_build install_hermes "$system" --yes nightly "0.8.1+fc9c58a$suffix" "$older_nightly"
  grep -Fq "$older_nightly" "$older"
done <<'EOF'
arch pacman -U --noconfirm hermes-streaming-VERSION-1-x86_64.pkg.tar.zst
fedora dnf install -y hermes-VERSION-1.fc44.x86_64.rpm
ubuntu apt-get install -y --allow-downgrades hermes_VERSION_ubuntu44_amd64.deb
EOF
# A nightly that was removed, but not purged, is no longer installed.
dpkg_state=config-files older_build install_hermes ubuntu --yes release "$newer_nightly" 0.8.1
older_did 'apt-get install -y hermes_0.8.1_ubuntu44_amd64.deb'
# A configuration that could not be copied is not reported as copied.
(
  config_file() { echo "$script"; }
  mktemp() { return 1; }
  if backup_config_for_update > "$older.output" 2>&1; then
    echo "FAIL: a failed copy of the configuration went unnoticed" >&2
    exit 1
  fi
  ! grep -Fq Preserved "$older.output"
)

# The check whether a package fits must accept the same downgrade.
(
  distro=ubuntu
  apt-get() { [[ " $* " == *' --allow-downgrades '* ]]; }
  if package_fits nightly.deb >/dev/null; then
    echo "FAIL: package_fits allows a downgrade nobody asked for" >&2
    exit 1
  fi
  allow_hermes_downgrade
  package_fits nightly.deb
)

# A running kernel that is no longer installed needs a restart, not a repair,
# and the note names the kernels without the driver.
for scenario in ready lts-only none newer-release development dry-run current; do
  (
    MODE=update
    DRY_RUN=0
    distro=arch
    notes=()
    [ "$scenario" != dry-run ] || DRY_RUN=1
    kernel_modules_dir="$workdir/modules-$scenario"
    mkdir -p "$kernel_modules_dir/7.3.10-1-cachyos/kernel" "$kernel_modules_dir/6.18.69-1-lts/kernel"
    [ "$scenario" != current ] || mkdir -p "$kernel_modules_dir/7.3.9-2-cachyos/kernel"
    uname() { echo 7.3.9-2-cachyos; }
    dkms() {
      case "$scenario:$*" in
        none:* | current:*) ;;
        lts-only:*7.3.10*) ;;
        *'-k '*) printf 'hermes-kms/0.5.0, %s, x86_64: installed\n' "${*: -1}" ;;
      esac
    }
    keep_installed_kms_main() { [ "$scenario" = development ] && touch "$workdir/kept-development"; }
    kms_installed_version() { echo 0.5.0; }
    find_kms_release() {
      KMS_RELEASE=v0.5.0
      [ "$scenario" != newer-release ] || KMS_RELEASE=v0.6.0
      kms_expected_version=${KMS_RELEASE#v}
    }
    ask() { touch "$workdir/asked-$scenario"; return 1; }
    as_root() { touch "$workdir/changed-$scenario"; }
    update_kms > "$workdir/kernel-$scenario" 2>&1
    [ "$scenario" = current ] || [ "$restart_pending" = 1 ]
    printf '%s\n' "${notes[@]}" >> "$workdir/kernel-$scenario"
  )
done
for scenario in ready newer-release development dry-run; do
  grep -Fq 'It is ready for: 6.18.69-1-lts, 7.3.10-1-cachyos.' "$workdir/kernel-$scenario"
done
grep -Fq 'It is ready for: 6.18.69-1-lts. It is missing for: 7.3.10-1-cachyos.' "$workdir/kernel-lts-only"
grep -Fq 'It is missing for: 6.18.69-1-lts, 7.3.10-1-cachyos.' "$workdir/kernel-none"
for scenario in ready lts-only none newer-release development dry-run; do
  [ ! -e "$workdir/asked-$scenario" ]
  [ ! -e "$workdir/changed-$scenario" ]
done
[ ! -e "$workdir/kept-development" ]
[ -e "$workdir/asked-current" ]

# A dry run sees a driver that is in place.
(
  MODE=update
  DRY_RUN=1
  mkdir -p "$workdir/modules-dry/$(uname -r)/kernel"
  kernel_modules_dir="$workdir/modules-dry"
  dkms() { printf 'hermes-kms/0.5.0, %s, x86_64: installed\n' "$(uname -r)"; }
  keep_installed_kms_main() { return 1; }
  kms_installed_version() { echo 0.5.0; }
  find_kms_release() { KMS_RELEASE=v0.5.0; kms_expected_version=0.5.0; }
  ask() { exit 1; }
  update_kms | grep -Fq 'Hermes-KMS 0.5.0 is up to date and installed for this kernel.'
)

# EVDI counts as updated only when its version changed.
for scenario in same new failed; do
  (
    MODE=update
    DRY_RUN=0
    distro=ubuntu
    notes=()
    updated_evdi=0
    need_reboot=0
    installed_package_version() { cat "$workdir/evdi-version"; }
    offered_version() { echo 1.14.2; }
    echo 1.14.1 > "$workdir/evdi-version"
    ask() { return 0; }
    pkg_install() {
      [ "$scenario" != failed ] || return 1
      [ "$scenario" != new ] || echo 1.14.2 > "$workdir/evdi-version"
    }
    update_evdi >/dev/null
    printf '%s %s %s\n' "$updated_evdi" "$need_reboot" "${#notes[@]}" > "$workdir/evdi-$scenario"
  )
done
[ "$(cat "$workdir/evdi-same")" = '0 0 0' ]
[ "$(cat "$workdir/evdi-new")" = '1 1 0' ]
[ "$(cat "$workdir/evdi-failed")" = '0 0 1' ]

# A Gamescope that was installed counts as updated even if its check fails, and
# a failed install does not end the run.
for scenario in unverified failed other-error; do
  (
    MODE=update
    DRY_RUN=0
    distro=ubuntu
    distro_version=24.04
    notes=()
    updated_gamescope=0
    installed_package_version() { cat "$workdir/gamescope-version"; }
    echo 0.9.0 > "$workdir/gamescope-version"
    gamescope_binary() { echo /usr/bin/true; }
    release_assets() { echo 'https://example.invalid/gamescope-hermes_0.7.0_ubuntu24.04_amd64.deb'; }
    ask() { return 0; }
    download_verified() { echo gamescope > "$2"; }
    verify_gamescope_binary() { return 1; }
    install_local_package() { printf '%s\n' "$*" > "$workdir/gamescope-args"
      [ "$scenario" = failed ] || echo 0.7.0 > "$workdir/gamescope-version"
      [ "$scenario" = unverified ]
    }
    update_gamescope >/dev/null
    printf '%s %s\n' "$updated_gamescope" "${#notes[@]}" > "$workdir/gamescope-$scenario"
  )
done
[ "$(cat "$workdir/gamescope-unverified")" = '1 1' ]
[ "$(cat "$workdir/gamescope-failed")" = '0 1' ]
[ "$(cat "$workdir/gamescope-other-error")" = '1 2' ]
grep -q '^--allow-downgrades ' "$workdir/gamescope-args"

# A restart counts only when Hermes keeps running, and a Hermes that was
# stopped before the update is not reported as a fault.
for scenario in runs crashes; do
  (
    MODE=update
    DRY_RUN=0
    updated_hermes=1
    service_was_active=1
    ask() { return 0; }
    sleep() { :; }
    systemctl() { [ "$scenario" = runs ] || [[ "$*" != *is-active* ]]; }
    finish_update_service > "$workdir/restart-$scenario" 2>&1
  )
done
grep -Fq 'Hermes restarted with the new executable.' "$workdir/restart-runs"
grep -Fq 'Hermes is not running after the restart' "$workdir/restart-crashes"

# An update that installs nothing still says when the running Hermes is not
# the installed one, or does not use the configuration it just changed.
# replaced: updated earlier, not restarted. config: the isolation method was
# changed. stopped: nothing runs. dry: a dry run looks at nothing.
for scenario in replaced config both current stopped dry; do
  for answer in y n; do
    (
      MODE=update
      DRY_RUN=0
      notes=()
      updated_hermes=0
      config_changed=0
      service_was_active=1
      main_pid=4242
      link=/usr/bin/hermes
      case "$scenario" in
        replaced) link+=' (deleted)' ;;
        config) config_changed=1 ;;
        both) link+=' (deleted)' config_changed=1 ;;
        stopped) service_was_active=0 main_pid=0 config_changed=1 ;;
        dry) link+=' (deleted)' DRY_RUN=1 ;;
      esac
      sudo() { [ "$*" = "readlink /proc/$main_pid/exe" ] && echo "$link"; }
      systemctl() {
        case "$*" in
          *MainPID*) echo "$main_pid" ;;
          *restart*) echo RESTARTED ;;
        esac
      }
      sleep() { :; }
      ask() { echo "ASKED $1 [$2]"; [ "$answer" = y ]; }
      finish_update_service
      for note in ${notes[@]+"${notes[@]}"}; do echo "note: $note"; done
    ) > "$workdir/hint-$scenario-$answer" 2>&1
  done
done
hint() {
  grep -Fq -- "$2" "$workdir/hint-$1" || {
    echo "FAIL: the updater did not say for $1: $2" >&2
    cat "$workdir/hint-$1" >&2
    exit 1
  }
}
for scenario in replaced both; do
  hint "$scenario-y" 'still running its old executable'
  hint "$scenario-y" 'ASKED Restart the existing Hermes service now? [n]'
  hint "$scenario-y" 'Hermes restarted with the new executable.'
  hint "$scenario-n" 'note: Hermes still runs the version from before the last update.'
done
hint config-y 'The configuration was changed, but Hermes is still running with the old one.'
hint config-y 'ASKED Restart the existing Hermes service now? [n]'
hint config-y 'Hermes restarted with the new configuration.'
hint config-n 'note: The configuration was changed, but Hermes uses it only after a restart.'
if grep -q RESTARTED "$workdir"/hint-*-n; then
  echo "FAIL: Hermes was restarted without consent" >&2
  exit 1
fi
if grep -Hq . "$workdir"/hint-{current,stopped,dry}-[yn]; then
  echo "FAIL: the updater talks about a restart that is not needed" >&2
  exit 1
fi

for state in inactive failed activating; do
  (
    MODE=update
    DRY_RUN=0
    service_was_active=0
    hermes() { :; }
    check_hermes_libraries() { :; }
    check_isolation_method() { :; }
    systemctl() { echo "$state"; return 3; }
    restart_pending=1
    post_install_checks > "$workdir/state-$state" 2>&1
  )
done
grep -Fq 'Service not active' "$workdir/state-failed"
grep -Fq 'Service not active' "$workdir/state-activating"
mv "$workdir/state-inactive" "$workdir/stopped"
grep -Fq 'stopped, as it was before the update' "$workdir/stopped"
grep -Fq 'After a reboot, use' "$workdir/stopped"
if grep -Fq 'Service not active' "$workdir/stopped"; then
  echo "FAIL: a service stopped on purpose is reported as a fault" >&2
  exit 1
fi

# An update says what it updated, and does not ask for a first login.
(
  MODE=update
  DRY_RUN=0
  notes=()
  updated_hermes=1 updated_kms=0 updated_gamescope=1 updated_evdi=0
  summary > "$workdir/summary-some"
  updated_hermes=0 updated_gamescope=0
  summary > "$workdir/summary-none"
  MODE=install
  summary > "$workdir/summary-install"
  distro=arch distro_version='' distro_packaged=1
  [ "$(system_name)" = arch ]
  distro=ubuntu distro_version=24.04
  [ "$(system_name)" = 'ubuntu 24.04' ]
)
grep -Fq 'Updated: Hermes, Gamescope.' "$workdir/summary-some"
grep -Fq 'Updated: nothing.' "$workdir/summary-none"
if grep -q 'create a username' "$workdir/summary-some"; then
  echo "FAIL: an update asks for a first login" >&2
  exit 1
fi
grep -q 'create a username' "$workdir/summary-install"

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

# An optional part that cannot be downloaded, checked or built is skipped with
# a note, and the run goes on. Nothing may reach the package manager then: "$log"
# gets a line for each package and for each command after the failed one.
log="$workdir/optional"
optional_part() {
  local system=$1 scenario=$2 check=$3 status
  : > "$log"
  rm -f "$log.failed"
  # Not in a condition: that would turn off "set -e" inside, which main() has.
  set +e
  (
    set -e
    distro=$system distro_version=26.04
    notes=() kms_ready=0 KMS_RELEASE="" service_was_active=1
    ask() { return 0; }
    paru() { :; }
    apt-cache() { :; }
    dkms() { :; }
    kernel_headers_present() { return 0; }
    keep_installed_kms_main() { return 1; }
    kms_installed_version() { return 1; }
    installed_package_version() { return 1; }
    has_evdi_installed() { return 1; }
    gamescope_binary() { return 1; }
    install_driver_package() { echo "installed ${*##*/}" >> "$log"; }
    install_local_package() { echo "installed ${*##*/}" >> "$log"; }
    as_root() { run "$@"; }
    run() {
      if [ -e "$log.failed" ]; then echo "went on with: $*" >> "$log"; fi
      if [ "$1" = "$scenario" ]; then : > "$log.failed"; return 1; fi
      if [ "$1" = git ]; then mkdir -p "${!#}/packaging/hermes"; fi
    }
    release_assets() {
      case "$scenario:$1" in
        make:*Hermes-KMS | git:*Hermes-KMS) kms_release_files v0.5.0 SHA256SUMS ;;
        no-sums:*Hermes-KMS) kms_release_files v0.5.0 hermes-kms-dkms_0.5.0-1_all.deb hermes-kms-seatd_0.5.0-1_all.deb ;;
        *Hermes-KMS) kms_release_files v0.5.0 hermes-kms-dkms_0.5.0-1_all.deb hermes-kms-seatd_0.5.0-1_all.deb SHA256SUMS ;;
        offline:* | mismatch:*) echo https://example.invalid/gamescope-hermes_0.7.0_ubuntu26.04_amd64.deb ;;
        *) return 1 ;;
      esac
    }
    # What arrives has neither the checksum of the release nor GitHub's digest.
    asset_digest() { printf '%064d\n' 0; }
    download() {
      case "$scenario:$1" in
        offline:* | no-package:*.deb | sums-offline:*SHA256SUMS) return 22 ;;
        unlisted:*SHA256SUMS) echo > "$2" ;;
        *SHA256SUMS) printf '%064d  %s\n' 0 hermes-kms-dkms_0.5.0-1_all.deb 0 hermes-kms-seatd_0.5.0-1_all.deb > "$2" ;;
        *) echo package > "$2" ;;
      esac
    }
    "$check"
  ) > "$log.output" 2>&1
  status=$?
  set -e
  if [ "$status" != 0 ] || [ -s "$log" ]; then
    echo "FAIL: $check on $system, $scenario: exit $status" >&2
    cat "$log.output" "$log" >&2
    exit 1
  fi
}
has_note() { [[ "${notes[*]}" == *"$1"* ]]; }

new_driver() {
  install_kms
  [ "$kms_ready" = 0 ]
  has_note 'Hermes-KMS 0.5.0 was not installed'
}
# The driver from before stays, and is not reported as missing.
older_driver() {
  kms_installed_version() { echo 0.4.1; }
  dkms() { printf 'hermes-kms/0.4.1, %s, x86_64: installed\n' "$(uname -r)"; }
}
rerun_driver() {
  older_driver
  ask() { [ "$2" = y ]; }
  install_kms
  [ "$kms_ready" = 1 ]
  has_note 'Hermes-KMS 0.5.0 was not installed'
}
update_driver() {
  older_driver
  update_kms
  [ "$kms_ready" = 1 ]
  [ "$updated_kms" = 0 ]
  has_note '0.4.1 stays installed'
}
new_broker() {
  if install_kms_broker; then return 1; fi
}
new_gamescope() {
  install_gamescope
  [ "$did_gamescope" = 0 ]
  has_note "Hermes' Gamescope was not installed"
}
update_gamescope_package() {
  installed_package_version() { echo 0.6.0; }
  update_gamescope
  [ "$updated_gamescope" = 0 ]
  has_note 'Gamescope was not updated'
}
for scenario in offline no-package sums-offline no-sums unlisted mismatch; do
  for check in rerun_driver update_driver new_broker; do optional_part ubuntu "$scenario" "$check"; done
done
new_driver_default() {
  ask() { [ "$2" = y ]; }
  new_driver
}
for scenario in offline mismatch; do
  for check in new_driver_default new_gamescope update_gamescope_package; do optional_part ubuntu "$scenario" "$check"; done
done

# Hermes itself is not optional: the same failures end the run, also where the
# caller's "||" turned off "set -e".
hermes_package() {
  local output
  release_candidates=()
  if output=$( { fetch_hermes_package https://example.invalid/hermes_0.9.0_ubuntu26.04_amd64.deb || true; } 2>&1); then return 1; fi
  [[ "$output" == *'Hermes was not changed'* ]]
}
optional_part ubuntu offline hermes_package
optional_part ubuntu mismatch hermes_package

# A build that fails. Independent sessions then use the KWin virtual desktop.
built_gamescope() {
  export XDG_CONFIG_HOME="$workdir/optional-config"
  rm -rf -- "$XDG_CONFIG_HOME"
  pkg_install() { :; }
  hermes_supports_isolation_method() { return 0; }
  gamescope_isolation_ready() { return 1; }
  kms_ready=1
  install_isolated
  has_note "Hermes' Gamescope was not built"
  [ "$(config_value isolation_method)" = kwin_virtual ]
}
built_driver() {
  older_driver
  pkg_install() { :; }
  update_kms
  [ "$updated_kms" = 0 ]
  has_note 'Hermes-KMS update incomplete'
}
built_evdi() {
  install_evdi_if_needed
  has_note 'EVDI was not installed completely'
}
for scenario in git meson ninja; do optional_part fedora "$scenario" built_gamescope; done
for scenario in git makepkg; do optional_part arch "$scenario" built_gamescope; done
for scenario in git make; do optional_part ubuntu "$scenario" built_driver; done
optional_part arch paru built_evdi
optional_part ubuntu apt-get built_evdi

# Every component is compared first. The same version is up to date: nothing is
# asked or downloaded. Otherwise both versions are shown before the question.
update_case() {
  # $1 = component, $2 = installed, $3 = available, $4 = answer, $5 = Gamescope works
  # Not named like the variables of the functions under test, which would hide them.
  local component=$1 have=$2 offered=$3 answer=$4 works=${5:-yes}
  rm -f "$workdir/asked" "$workdir/changed"
  (
    MODE=update CHANNEL=nightly distro=arch DRY_RUN=${dry:-0}
    KMS_RELEASE="" kms_ready=0 did_gamescope=0 notes=()
    updated_hermes=0 updated_gamescope=0 updated_evdi=0
    installed_package_version() { echo "$have"; }
    keep_installed_kms_main() { return 1; }
    running_kernel_replaced() { return 1; }
    kernel_headers_present() { return 0; }
    dkms() { printf 'hermes-kms/%s, %s, x86_64: installed\n' "${have%-1}" "$(uname -r)"; }
    paru() { :; }
    offered_version() { echo "$offered"; }
    release_assets() {
      case "$component" in
        hermes) echo "https://example.invalid/hermes-streaming-${offered/+/%2B}-x86_64.pkg.tar.zst" ;;
        gamescope) echo "https://example.invalid/gamescope-hermes-$offered-x86_64.pkg.tar.zst" ;;
        kms) kms_release_files "v${offered%%.r*}" "hermes-kms-dkms-git-$offered-any.pkg.tar.zst" SHA256SUMS ;;
      esac
    }
    gamescope_binary() { echo "$workdir/gamescope-$works"; }
    ask() { printf '%s [%s]\n' "$1" "$2" | tee -a "$workdir/asked"; [ "$answer" = y ]; }
    download() { echo "download ${2##*/}" >> "$workdir/changed"; echo package > "$2"; }
    download_checked_kms() { echo "download ${3##*/}" >> "$workdir/changed"; }
    run() { echo "run $*" >> "$workdir/changed"; }
    as_root() { echo "root $*" >> "$workdir/changed"; }
    pkg_install() { echo "install $*" >> "$workdir/changed"; }
    backup_config_for_update() { :; }
    "update_$component"
    echo "flags kms_ready=$kms_ready did_gamescope=$did_gamescope updated=$updated_hermes$updated_gamescope$updated_evdi"
  ) > "$workdir/update-output" 2>&1
}
printed() {
  local line
  for line in "$@"; do
    grep -Fq -- "$line" "$workdir/update-output" || {
      echo "FAIL: an update did not print: $line" >&2
      cat "$workdir/update-output" >&2
      exit 1
    }
  done
}
untouched() {
  if [ -e "$workdir/changed" ]; then echo "FAIL: an update changed something: $(cat "$workdir/changed")" >&2; exit 1; fi
}
not_asked() {
  untouched
  if [ -e "$workdir/asked" ]; then echo "FAIL: an update asked: $(cat "$workdir/asked")" >&2; exit 1; fi
}
printf '#!/bin/sh\necho "  --prefer-drm"\n' > "$workdir/gamescope-yes"
printf '#!/bin/sh\nexit 127\n' > "$workdir/gamescope-no"
chmod +x "$workdir/gamescope-yes" "$workdir/gamescope-no"

nightly=0.8.1+20261226005222.7daf26d-1
scope=3.17.3.r3011.gd6e056c-1
for dry in 0 1; do
  update_case hermes "$nightly" "$nightly" y
  printed "Hermes $nightly is up to date (latest nightly)."; not_asked
  # Builds from before the time was added name their commit as well.
  update_case hermes 0.8.1+3220e5b-1 0.8.1+3220e5b-1 y
  printed 'Hermes 0.8.1+3220e5b-1 is up to date'; not_asked
  update_case gamescope "$scope" "$scope" y
  printed "Hermes Gamescope $scope is up to date." did_gamescope=1 updated=000; not_asked
  update_case kms 0.5.0.r213.g18b3b8c-1 0.5.0.r213.g18b3b8c-1 y
  printed 'Hermes-KMS 0.5.0.r213.g18b3b8c-1 is up to date' kms_ready=1; not_asked
  # Another commit with the release's version number is not called the release.
  update_case kms 0.5.0.r220.gabcdef1-1 0.5.0.r213.g18b3b8c-1 y
  printed 'installed for this kernel and newer than the latest release, 0.5.0.r213.g18b3b8c-1.' kms_ready=1; not_asked
  update_case kms 0.5.0.r213.gabcdef1-1 0.5.0.r213.g18b3b8c-1 y
  printed 'The latest release, 0.5.0.r213.g18b3b8c-1, has the same driver version.' kms_ready=1; not_asked
  if grep -q 'up to date' "$workdir/update-output"; then echo "FAIL: a development build was called up to date" >&2; exit 1; fi
  update_case evdi 1.14.11-1 1.14.11-1 y
  printed 'EVDI 1.14.11-1 is up to date; paru has no newer version.'; not_asked
  update_case evdi 1.14.12-1 1.14.11-1 y
  printed 'EVDI 1.14.12-1 is up to date'; not_asked
done
dry=0

# Something newer: both versions, then the question; "no" changes nothing.
update_case hermes 0.8.1+3220e5b-1 "$nightly" n
printed 'Installed: Hermes 0.8.1+3220e5b-1' "Available: Hermes $nightly (nightly)" "Update Hermes to $nightly (nightly)? [y]" updated=000; untouched
update_case gamescope 3.17.3.r3000.gb2beab3-1 "$scope" n
printed 'Installed: Hermes Gamescope 3.17.3.r3000.gb2beab3-1' "Available: Hermes Gamescope $scope" 'Update Hermes Gamescope? [y]' updated=000; untouched
update_case gamescope "$scope" 3.17.3.r3000.gb2beab3-1 n
printed "Installed: Hermes Gamescope $scope" 'Available: Hermes Gamescope 3.17.3.r3000.gb2beab3-1' 'Explicitly downgrade Gamescope? [n]'; untouched
update_case kms 0.5.0.r213.g18b3b8c-1 0.6.0.r300.g1234567-1 n
printed 'Installed: Hermes-KMS 0.5.0.r213.g18b3b8c-1' 'Available: Hermes-KMS 0.6.0' 'Update Hermes-KMS? [y]'; untouched
# A build from before the release has its driver version, but is older.
update_case kms 0.5.0.r100.gaaaaaaa-1 0.5.0.r213.g18b3b8c-1 n
printed 'Installed: Hermes-KMS 0.5.0.r100.gaaaaaaa-1' 'Available: Hermes-KMS 0.5.0.r213.g18b3b8c-1' 'Update Hermes-KMS? [y]' kms_ready=1; untouched
update_case kms 0.5.0.r100.gaaaaaaa-1 0.5.0.r213.g18b3b8c-1 y
grep -Fxq 'download hermes-kms-dkms-git-0.5.0.r213.g18b3b8c-1-any.pkg.tar.zst' "$workdir/changed"
update_case evdi 1.14.11-1 1.14.12-1 n
printed 'Installed: EVDI 1.14.11-1' 'Available: EVDI 1.14.12-1' 'Update EVDI? [n]' updated=000; untouched
update_case evdi 1.14.11-1 1.14.12-1 y
grep -Fxq 'run paru -S --noconfirm evdi' "$workdir/changed"
# Without an answer from the package manager the question stays.
update_case evdi 1.14.11-1 '' n
printed 'Could not find out whether there is a newer EVDI than the installed 1.14.11-1.' 'Update the already installed EVDI package? [n]'; untouched

# The latest Gamescope that does not start is offered again, and only then.
update_case gamescope "$scope" "$scope" n no
printed "Hermes Gamescope $scope is the latest version, but the installed one does not work." "Reinstall Hermes Gamescope $scope? [y]" did_gamescope=0; untouched
update_case gamescope "$scope" "$scope" y no
grep -Fxq "download gamescope-hermes-$scope-x86_64.pkg.tar.zst" "$workdir/changed"
grep -Fq 'root pacman -U --noconfirm ' "$workdir/changed"

# The rolling Gamescope is rebuilt under the same version. An older record of
# another file, which former installers kept, does not bring the question back.
(
  XDG_STATE_HOME="$workdir/state"
  mkdir -p "$XDG_STATE_HOME/hermes/installer"
  printf 'a%.0s' {1..64} > "$XDG_STATE_HOME/hermes/installer/gamescope.sha256"
  printf 'https://example.invalid/gamescope-hermes-%s-x86_64.pkg.tar.zst %s\n' "$scope" "$(printf 'b%.0s' {1..64})" > "$workdir/asset-digests"
  update_case gamescope "$scope" "$scope" y
)
printed "Hermes Gamescope $scope is up to date."; not_asked
rm -f "$workdir/asset-digests"

# The available EVDI is read from what apt and the AUR helpers print. A tool
# that fails or knows no version gives nothing, and does not end the run.
mkdir -p "$workdir/evdi-bin"
printf '#!/bin/sh\n[ "$1" = policy ] || exit 1\nprintf "%%s:\\n  Installed: 1.14.1\\n  Candidate: ${CANDIDATE}\\n  Version table:\\n *** 1.14.1 100\\n" "$2"\n' > "$workdir/evdi-bin/apt-cache"
printf '#!/bin/sh\n[ "$1" = -Si ] || exit 1\nprintf "Repository      : aur\\nName            : %%s\\nVersion         : 1.14.11-1\\nDescription     : Version : 9\\n" "$2"\n' > "$workdir/evdi-bin/paru"
printf '#!/bin/sh\necho "error: no such package" >&2\nexit 1\n' > "$workdir/evdi-bin/yay"
chmod +x "$workdir/evdi-bin/"*
(
  PATH="$workdir/evdi-bin:$PATH"
  export CANDIDATE=1.14.2+dfsg-1
  [ "$(offered_version apt evdi-dkms)" = 1.14.2+dfsg-1 ]
  CANDIDATE='(none)'
  [ -z "$(offered_version apt evdi-dkms)" ]
  [ "$(offered_version paru evdi)" = 1.14.11-1 ]
  version=$(offered_version yay evdi)
  [ -z "$version" ]
)

# The plain installer does not offer an installed Gamescope or Hermes-KMS
# again either. It still offers the development driver and the backend choice.
(
  distro=arch did_gamescope=0 kms_ready=0 KMS_RELEASE="" notes=()
  XDG_CONFIG_HOME="$workdir/config-plain"
  installed_package_version() {
    case "$1" in gamescope-hermes) echo "$scope" ;; *) echo 0.5.0.r213.g18b3b8c-1 ;; esac
  }
  dkms() { printf 'hermes-kms/0.5.0.r213.g18b3b8c, %s, x86_64: installed\n' "$(uname -r)"; }
  kms_main_provenance() { return 1; }
  gamescope_binary() { echo "$workdir/gamescope-yes"; }
  release_assets() {
    case "$1" in
      "$KMS_REPO") kms_release_files v0.5.0 hermes-kms-dkms-git-0.5.0.r213.g18b3b8c-1-any.pkg.tar.zst ;;
      *) echo "https://example.invalid/gamescope-hermes-$scope-x86_64.pkg.tar.zst" ;;
    esac
  }
  ask() { echo "$1" >> "$workdir/plain-asked"; [ "$2" = y ]; }
  download() { exit 96; }
  as_root() { exit 97; }
  install_gamescope
  install_kms
  [ "$did_gamescope:$kms_ready:$need_reboot" = 1:1:0 ]
  [ "$(config_value virtual_display_backend)" = hermes_kms ]
  install_kms
) > "$workdir/plain-output" 2>&1 || { cat "$workdir/plain-output" >&2; exit 1; }
[ "$(cat "$workdir/plain-asked")" = "Build Hermes-KMS from upstream main (experimental)?
Make Hermes-KMS Hermes' virtual display backend?
Build Hermes-KMS from upstream main (experimental)?" ]
# The other states of an installed driver: a newer release is offered with both
# versions, a missing build is named, and a newer driver is never replaced.
plain_kms() {
  # $1 = installed, $2 = kernel DKMS built it for, $3 = answer, $4 = distribution
  local have=$1 kernel=$2 answer=$3 family=${4:-arch} file
  rm -f "$workdir/asked" "$workdir/changed"
  case "$family" in
    arch) file=hermes-kms-dkms-git-0.5.0.r213.g18b3b8c-1-any.pkg.tar.zst ;;
    ubuntu) file=hermes-kms-dkms_0.5.0-1_all.deb ;;
    fedora) file=hermes-kms-dkms-0.5.0-1.fc44.noarch.rpm ;;
  esac
  (
    distro=$family distro_version=45 kms_ready=0 KMS_RELEASE="" notes=()
    installed_package_version() { case "$1" in hermes-kms-dkms*) echo "$have" ;; *) return 1 ;; esac; }
    dkms() { printf 'hermes-kms/%s, %s, x86_64: installed\n' "${have%%-*}" "$kernel"; }
    kms_main_provenance() { return 1; }
    config_value() { echo hermes_kms; }
    release_assets() { kms_release_files v0.5.0 "$file"; }
    install_driver_build_tools() { return 0; }
    kernel_headers_present() { return 0; }
    choose_kms_backend() { :; }
    ask() { printf '%s [%s]\n' "$1" "$2" | tee -a "$workdir/asked"; [ "$2$answer" = yy ]; }
    download_checked_kms() { echo "download ${3##*/}" >> "$workdir/changed"; }
    as_root() { echo "root $*" >> "$workdir/changed"; }
    install_kms
    echo "flags kms_ready=$kms_ready"
    printf '%s\n' ${notes[@]+"${notes[@]}"}
  ) > "$workdir/update-output" 2>&1
}
not_offered() {
  untouched
  [ "$(cat "$workdir/asked")" = 'Build Hermes-KMS from upstream main (experimental)? [n]' ] ||
    { echo "FAIL: Hermes-KMS was offered: $(cat "$workdir/asked")" >&2; exit 1; }
}
running=$(uname -r)
plain_kms 0.5.0.r100.gaaaaaaa-1 "$running" n
printed 'Installed: Hermes-KMS 0.5.0.r100.gaaaaaaa-1' 'Available: Hermes-KMS 0.5.0.r213.g18b3b8c-1' 'Update Hermes-KMS? [y]' kms_ready=1; untouched
plain_kms 0.5.0.r100.gaaaaaaa-1 "$running" y
grep -Fxq 'download hermes-kms-dkms-git-0.5.0.r213.g18b3b8c-1-any.pkg.tar.zst' "$workdir/changed"
plain_kms 0.5.0.r213.g18b3b8c-1 other-kernel n
printed "is the latest version, but it is not installed for the running kernel $running." 'Reinstall Hermes-KMS 0.5.0.r213.g18b3b8c-1? [y]' kms_ready=0; untouched
if grep -q 'Available:' "$workdir/update-output"; then echo "FAIL: a missing driver build was shown as an update" >&2; exit 1; fi
plain_kms 0.5.0.r213.g18b3b8c-1 other-kernel y
grep -Fq 'root pacman -U --noconfirm ' "$workdir/changed"
for have in 0.6.0.r300.gbbbbbbb-1 0.5.0.r220.gabcdef1-1; do
  plain_kms "$have" "$running" y
  printed "Hermes-KMS $have is installed for this kernel and newer than the latest release, 0.5.0.r213.g18b3b8c-1." kms_ready=1; not_offered
  plain_kms "$have" other-kernel y
  printed 'not downgrading.' "Hermes-KMS $have was kept, but is not installed for $running" kms_ready=0; not_offered
done
plain_kms 0.5.0-1 "$running" y ubuntu
printed 'Hermes-KMS 0.5.0-1 is up to date' kms_ready=1; not_offered
# The release's Fedora 44 package is the same one on Fedora 45.
plain_kms 0.5.0-1.fc45 "$running" y fedora
printed 'Hermes-KMS 0.5.0-1.fc45 is up to date' kms_ready=1; not_offered

# Declining a newer Gamescope keeps the installed one in use.
(
  distro=arch did_gamescope=0 notes=()
  installed_package_version() { echo 3.17.3.r3000.gb2beab3-1; }
  gamescope_binary() { echo "$workdir/gamescope-yes"; }
  release_assets() { echo "https://example.invalid/gamescope-hermes-$scope-x86_64.pkg.tar.zst"; }
  ask() { return 1; }
  download() { exit 96; }
  install_gamescope >/dev/null
  [ "$did_gamescope" = 1 ]
)

# The Arch package's own messages: advice on a fresh install, only faults on an
# update, and the moved configuration only when coming from before 0.5.0.
package_hook() {
  # $1 = EVDI status, then the hook and its arguments
  local evdi=$1
  shift
  (
    # shellcheck disable=SC1091
    source "$repo_dir/hermes.install"
    do_setcap() { :; }
    do_udev_reload() { :; }
    fix_asset_permissions() { :; }
    hermes_kms_present() { [ "$evdi" != none ]; }
    load_evdi() { case "$evdi" in loaded) return 0 ;; broken) return 1 ;; *) return 2 ;; esac; }
    vercmp() { case "$1" in 0.[0-4].*) echo -1 ;; *) echo 1 ;; esac; }
    "$@"
  ) > "$workdir/hook" 2>&1
}
package_hook missing post_install 0.8.1-1
grep -Fq 'Choose Hermes-KMS in Hermes under Audio/Video' "$workdir/hook"
for evdi in missing loaded; do
  package_hook "$evdi" post_upgrade "$nightly" 0.8.1+3220e5b-1
  grep -Fq 'Hermes updated successfully!' "$workdir/hook"
  if grep -Eiq 'choose|\.config|EVDI' "$workdir/hook"; then
    echo "FAIL: an update repeats advice for new installations" >&2
    cat "$workdir/hook" >&2
    exit 1
  fi
done
package_hook broken post_upgrade "$nightly" 0.8.1-1
grep -Fq 'EVDI is installed but did not load' "$workdir/hook"
package_hook none post_upgrade "$nightly" 0.8.1-1
grep -Fq 'No virtual display driver was found' "$workdir/hook"
package_hook missing post_upgrade "$nightly" 0.4.0-1
grep -Fq "configuration now lives in ~/.config/hermes" "$workdir/hook"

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
  verify_gamescope_binary() { return 0; }
  install_local_update_package() { touch "$workdir/unexpected-gamescope-reinstall-newer"; }
  install_local_package() { touch "$workdir/gamescope-upgrade"; }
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
    kms_installed_version() { return 1; }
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
  kms_installed_version() { return 1; }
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
