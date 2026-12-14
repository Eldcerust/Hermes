#!/usr/bin/env python3
"""Check that a SteamOS build finds every library it links on each SteamOS.

    check-libraries.py TREE [--images FILE] [--cache DIR] [--packages DIR]

TREE is the unpacked hermes-steamos tarball. Every library an executable or
bundled library in TREE needs is either in TREE itself or must come from
SteamOS: for each release in the images file, some package in that image's
manifest has to install it. Valve publishes the package list of every image
(steamdeck-<build>-<version>.manifest.pacman) and the file lists of its
repositories (<repo>-<branch>.files), which is all this reads.

With --packages, writes DIR/<version> for each release: the packages of that
image that hold those libraries, for a test root of that release.
"""

import argparse
import os
import re
import subprocess
import sys
import tarfile
import urllib.request

IMAGES = "https://steamdeck-images.steamos.cloud/steamdeck"
REPOS = "https://steamdeck-packages.steamos.cloud/archlinux-mirror"
REPO_NAMES = ("core", "extra", "holo", "jupiter")


def read_images(path):
    images = []
    with open(path, encoding="utf-8") as lines:
        for line in lines:
            line = line.split("#", 1)[0].split()
            if not line:
                continue
            if len(line) != 3:
                sys.exit(f"{path}: expected 'build-id version branch', got {' '.join(line)}")
            images.append(tuple(line))
    if not images:
        sys.exit(f"{path}: no images listed")
    return images


def fetch(url, cache):
    os.makedirs(cache, exist_ok=True)
    target = os.path.join(cache, url.rsplit("/", 1)[1])
    if not os.path.exists(target):
        partial = target + ".part"
        with urllib.request.urlopen(url, timeout=120) as response, open(partial, "wb") as out:
            while chunk := response.read(1 << 20):
                out.write(chunk)
        os.replace(partial, target)
    return target


def elf_dynamic(path):
    """NEEDED entries and SONAME of an ELF file, or None if it is not one."""
    with open(path, "rb") as f:
        if f.read(4) != b"\x7fELF":
            return None
    out = subprocess.run(["readelf", "-d", "--wide", path], capture_output=True, text=True, check=True,
                         env=dict(os.environ, LC_ALL="C")).stdout
    needed = re.findall(r"\(NEEDED\)\s+Shared library: \[([^\]]+)\]", out)
    soname = re.findall(r"\(SONAME\)\s+Library soname: \[([^\]]+)\]", out)
    return needed, soname[0] if soname else None


def tree_libraries(tree):
    """What the tree needs from the system, and which file needs it."""
    needed, bundled = {}, set()
    for directory, _, files in os.walk(tree):
        for name in files:
            path = os.path.join(directory, name)
            if os.path.islink(path) or not os.path.isfile(path):
                continue
            dynamic = elf_dynamic(path)
            if dynamic is None:
                continue
            relative = os.path.relpath(path, tree)
            for library in dynamic[0]:
                needed.setdefault(library, []).append(relative)
            if relative.startswith("lib/"):
                bundled.add(name)
                if dynamic[1]:
                    bundled.add(dynamic[1])
    return {library: users for library, users in needed.items() if library not in bundled}


def manifest_packages(build, version, cache):
    path = fetch(f"{IMAGES}/{build}/steamdeck-{build}-{version}.manifest.pacman", cache)
    packages = set()
    with open(path, encoding="utf-8") as lines:
        for line in lines:
            if line.startswith("#") or not line.strip():
                continue
            packages.add(line.split()[0].split(":", 1)[0])
    if not packages:
        sys.exit(f"SteamOS {version}: the image manifest lists no packages")
    return packages


def library_owners(branch, cache):
    """usr/lib/<name> -> packages that install it, across a branch's repositories."""
    owners = {}
    for repo in REPO_NAMES:
        name = f"{repo}-{branch}"
        path = fetch(f"{REPOS}/{name}/os/x86_64/{name}.files", cache)
        package, files = {}, {}
        with tarfile.open(path) as db:
            for member in db:
                if not member.isfile():
                    continue
                entry, kind = member.name.rsplit("/", 1)
                text = db.extractfile(member).read().decode("utf-8", "replace")
                if kind == "desc":
                    match = re.search(r"^%NAME%\n(.+)$", text, re.M)
                    if match:
                        package[entry] = match.group(1)
                elif kind == "files":
                    files[entry] = [line for line in text.splitlines() if line.startswith("usr/lib/")]
        for entry, paths in files.items():
            for path in paths:
                library = path[len("usr/lib/"):]
                if "/" not in library and ".so" in library:
                    owners.setdefault(library, set()).add(package.get(entry, entry))
    return owners


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("tree")
    here = os.path.dirname(os.path.abspath(__file__))
    parser.add_argument("--images", default=os.path.join(here, "images"))
    parser.add_argument("--cache", default=os.path.join(os.getcwd(), "target", "steamos", "image-cache"))
    parser.add_argument("--packages")
    args = parser.parse_args()

    needed = tree_libraries(args.tree)
    if not needed:
        sys.exit(f"{args.tree}: found no executables")
    failures = 0
    for build, version, branch in read_images(args.images):
        cache = os.path.join(args.cache, branch)
        image = manifest_packages(build, version, cache)
        owners = library_owners(branch, cache)
        providers = set()
        for library in sorted(needed):
            in_image = sorted(owners.get(library, set()) & image)
            if in_image:
                providers.add(in_image[0])
                continue
            failures += 1
            elsewhere = sorted(owners.get(library, set()))
            hint = f" (in {', '.join(elsewhere)}, which the image does not have)" if elsewhere else ""
            print(f"SteamOS {version}: no package of the image has {library}{hint}, "
                  f"needed by {', '.join(sorted(set(needed[library])))}. "
                  "Add it to bundled in packaging/steamos/build.sh.", file=sys.stderr)
        print(f"SteamOS {version}: {len(needed)} libraries, from {len(providers)} packages of the image")
        if args.packages:
            os.makedirs(args.packages, exist_ok=True)
            with open(os.path.join(args.packages, version), "w", encoding="utf-8") as out:
                out.write("".join(f"{package}\n" for package in sorted(providers)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
