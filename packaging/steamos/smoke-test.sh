#!/usr/bin/env bash
# smoke-test.sh TARBALL
#
# Run as root in a SteamOS root (rootfs.sh) that holds the packages
# check-libraries.py listed for that release. Unpacks the hermes-steamos
# TARBALL into /opt/hermes, as scripts/install.sh does, and checks that every
# executable and bundled library loads there with all its symbols, and that
# Hermes reads its assets from /opt/hermes.
set -euo pipefail

tarball=${1:?usage: smoke-test.sh TARBALL}
prefix=/opt/hermes
loader=/usr/lib/ld-linux-x86-64.so.2
rm -rf "$prefix"
mkdir -p "$prefix"
tar -C "$prefix" --zstd -xf "$tarball"
release=$(cat /etc/hermes-steamos-branch 2>/dev/null || echo unknown)
minimum=$(sed -n 's/^steamos_minimum=//p' "$prefix/share/hermes-portable/build")
echo "SteamOS ${release}: checking a build for SteamOS ${minimum} and later"

failures=0
checked=0
while IFS= read -r -d '' file; do
  head -c 4 "$file" | grep -q 'ELF' || continue
  checked=$((checked + 1))
  if ! out=$(LD_TRACE_LOADED_OBJECTS=1 LD_WARN=yes LD_BIND_NOW=yes "$loader" "$file" 2>&1) ||
    grep -Eq 'not found|undefined symbol|error while loading|cannot open' <<<"$out"; then
    echo "FAIL: ${file#"$prefix"/} does not load on SteamOS ${release}:" >&2
    grep -E 'not found|undefined symbol|error|cannot' <<<"$out" | sed 's/^/    /' >&2
    failures=$((failures + 1))
  fi
done < <(find "$prefix/bin" "$prefix/lib" -type f -print0)
[ "$checked" -gt 0 ] || { echo "FAIL: no executables in $tarball" >&2; exit 1; }

for tool in hermes hermes-tray hermes-gamemode; do
  [ -x "$prefix/bin/$tool" ] || { echo "FAIL: $tool is missing" >&2; failures=$((failures + 1)); }
done

# Hermes prints this before it reads any configuration.
home=$(mktemp -d)
assets=$(HOME="$home" XDG_CONFIG_HOME="$home/.config" timeout 30 "$prefix/bin/hermes" --assets-dir 2>&1) || true
if [ "$assets" != "$prefix/share/hermes" ]; then
  echo "FAIL: hermes --assets-dir printed '$assets', not $prefix/share/hermes" >&2
  failures=$((failures + 1))
fi

# Qt starts, finds its platform plugin and reaches the tray's own code; with
# no tray to show, the tray then gives up.
for tool in hermes-tray hermes-gamemode; do
  out=$(HOME="$home" QT_QPA_PLATFORM=offscreen timeout 10 "$prefix/bin/$tool" 2>&1) || true
  if grep -Eq 'symbol lookup error|error while loading|could not load the Qt platform plugin|version `Qt_' <<<"$out"; then
    echo "FAIL: $tool does not start on SteamOS ${release}:" >&2
    sed 's/^/    /' <<<"$out" | head -20 >&2
    failures=$((failures + 1))
  fi
done
rm -rf "$home"

if [ "$failures" -ne 0 ]; then
  echo "SteamOS ${release}: ${failures} check(s) failed" >&2
  exit 1
fi
echo "SteamOS ${release}: ${checked} executables and libraries load; Hermes reads ${assets}"
