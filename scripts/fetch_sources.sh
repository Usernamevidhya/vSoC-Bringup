#!/usr/bin/env bash
# Fetch pinned upstream sources (shallow clones) into qemu/src and boot/src.
# Re-running is safe: existing checkouts at the right tag are left alone.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# shellcheck source=versions.env
source "$ROOT/scripts/versions.env"

fetch() {  # fetch <dir> <repo> <tag>
    local dir=$1 repo=$2 tag=$3
    if [[ -d "$dir/.git" || -L "$dir" ]]; then
        local have; have=$(git -C "$dir" describe --tags --exact-match 2>/dev/null || echo "?")
        if [[ "$have" == "$tag" ]]; then echo "  [ok]   $dir ($tag)"; return; fi
        echo "  [warn] $dir is at '$have', expected $tag (leaving it; delete it to re-fetch)"; return
    fi
    echo "  [get]  $repo @ $tag -> $dir"
    git clone -q --depth 1 -b "$tag" "$repo" "$dir"
}

mkdir -p "$ROOT/qemu" "$ROOT/boot/src"
fetch "$ROOT/qemu/src"            "$QEMU_REPO"     "$QEMU_TAG"
fetch "$ROOT/boot/src/linux"      "$LINUX_REPO"    "$LINUX_TAG"
fetch "$ROOT/boot/src/u-boot"     "$UBOOT_REPO"    "$UBOOT_TAG"
fetch "$ROOT/boot/src/tf-a"       "$TFA_REPO"      "$TFA_TAG"
fetch "$ROOT/boot/src/busybox"    "$BUSYBOX_REPO"  "$BUSYBOX_TAG"
fetch "$ROOT/boot/src/pciutils"   "$PCIUTILS_REPO" "$PCIUTILS_TAG"

# QEMU's meson subprojects point at gitlab.com; use the official GitHub
# mirrors instead (same commits) so the build works behind GitHub-only proxies.
for n in berkeley-softfloat-3 berkeley-testfloat-3 keycodemapdb; do
    w="$ROOT/qemu/src/subprojects/$n.wrap"
    [[ -f "$w" ]] && sed -i "s#https://gitlab.com/qemu-project/$n.git#https://github.com/qemu/$n.git#" "$w"
done
# TF-A needs its dtc submodule; its .gitmodules points at git.kernel.org, so
# take the identical commit from the maintainer's GitHub mirror.
if [[ ! -f "$ROOT/boot/src/tf-a/contrib/dtc/libfdt/Makefile.libfdt" ]]; then
    echo "  [get]  tf-a submodule contrib/dtc (github.com/dgibson/dtc)"
    git -C "$ROOT/boot/src/tf-a" -c submodule.dtc.url=https://github.com/dgibson/dtc.git \
        submodule update --init --depth 1 contrib/dtc
fi
echo "sources ready"
