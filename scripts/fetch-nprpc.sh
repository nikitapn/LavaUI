#!/usr/bin/env bash
# Put NPRPC where meson and Package.swift look: third-party/nprpc.
#
#   scripts/fetch-nprpc.sh
#
# Prefers, in order:
#   1. NPRPC_ROOT if it already has include/nprpc/nprpc.hpp
#   2. an existing third-party/nprpc
#   3. a sibling checkout at ../nprpc (symlinked in — the development layout)
#   4. a shallow clone of https://github.com/nikitapn/nprpc.git
#
# Initialise the submodules required by the native build and Swift package.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
# shellcheck source=lib/lava.sh
source "$here/lib/lava.sh"

dest="$LAVA_ROOT/third-party/nprpc"
url="${LAVA_NPRPC_URL}"
ref="${LAVA_NPRPC_REF}"

# The submodules a full-transport build compiles in (scripts/build-nprpc.sh):
# glaze and unordered_dense everywhere, zlib and brotli for HTTP, ngtcp2 for
# QUIC, nghttp3 (and its sfparse) for HTTP/3. A submodule already checked out
# is left as it is, so a developer's own nprpc tree is never moved.
lava_nprpc_submodules=(
  third_party/glaze third_party/unordered_dense
  third_party/zlib third_party/brotli
  third_party/ngtcp2 third_party/nghttp3
)

init_lava_submodules() {
  local root=$1 sm
  local -a wanted=()
  local -a submodules=("${lava_nprpc_submodules[@]}")
  if [[ $NPRPC_USE_BORINGSSL == ON ]]; then
    submodules+=(third_party/boringssl)
  fi
  for sm in "${submodules[@]}"; do
    [[ -e $root/$sm/.git ]] && continue
    # A plain copy (rsync, a tarball) that has the sources but no .git.
    [[ -f $root/$sm/CMakeLists.txt ]] && continue
    [[ -d $root/$sm ]] && rm -rf "${root:?}/$sm"
    wanted+=("$sm")
  done
  # SwiftPM resolves NPRPCWeb's local dependency even when Lava only uses NPRPC.
  # Older NPRPC refs may not declare this submodule.
  if [[ ! -f $root/third_party/swift-mustache/Package.swift ]] &&
     git config -f "$root/.gitmodules" --get submodule.third_party/swift-mustache.path >/dev/null; then
    wanted+=(third_party/swift-mustache)
  fi
  if [[ ${#wanted[@]} -gt 0 ]]; then
    lava_git_https -C "$root" submodule update --init --depth 1 "${wanted[@]}"
  fi
  # nghttp3 vendors its structured-field parser as a submodule of its own.
  if [[ ! -f $root/third_party/nghttp3/lib/sfparse/sfparse.h ]]; then
    lava_git_https -C "$root/third_party/nghttp3" submodule update --init --depth 1 lib/sfparse
  fi
}

# Already usable somewhere meson will find it.
if existing="$(lava_find_nprpc_root)"; then
  if [[ $existing == "$dest" || $existing == "$(readlink -f "$dest" 2>/dev/null || true)" ]]; then
    lava_info "nprpc already at $existing"
    init_lava_submodules "$existing"
    exit 0
  fi
  # Sibling or NPRPC_ROOT: expose it at the canonical path so meson does not
  # need an extra -Dnprpc_root= on a machine that already has the repo.
  if [[ ! -e $dest ]]; then
    mkdir -p "$(dirname "$dest")"
    ln -s "$(realpath --relative-to="$(dirname "$dest")" "$existing")" "$dest"
    lava_info "nprpc: $dest -> $existing"
  fi
  init_lava_submodules "$existing"
  exit 0
fi

# Broken leftover symlink (e.g. rsync of a tree that pointed at ../nprpc).
if [[ -L $dest && ! -e $dest ]]; then
  lava_warn "removing dangling $dest"
  rm -f "$dest"
fi

if [[ -d $dest/.git ]]; then
  lava_info "nprpc clone exists at $dest, fetching $ref"
  git -C "$dest" fetch --depth 1 origin "$ref"
  git -C "$dest" checkout FETCH_HEAD
  init_lava_submodules "$dest"
  exit 0
fi

lava_info "cloning $url ($ref) → $dest"
mkdir -p "$(dirname "$dest")"
git clone --depth 1 --branch "$ref" "$url" "$dest"
init_lava_submodules "$dest"
lava_info "nprpc ready at $dest"
