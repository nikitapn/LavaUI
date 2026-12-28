#!/usr/bin/env bash
# Builds LavaUI apps in release and assembles their .app bundles. Each carries
# everything it is linked to: it runs without this repo and without Homebrew.
#
#   packaging/macos/make-app.sh                       # → .build/LavaEditor.app
#   packaging/macos/make-app.sh LavaExplorer LavaTerm # → those two in .build
#   packaging/macos/make-app.sh --all                 # → every app below
#   packaging/macos/make-app.sh --all -o /Applications
#   packaging/macos/make-app.sh --no-build            # package the last release build
#
#   LAVA_VERSION=1.2.3   the version shown to the user (default 0.1.0)
#   LAVA_BUILD_FLAGS     more flags for `swift build`, such as "-j 4"
#   NPRPC_SWIFT_PATH, NPRPC_BUILD_DIR   as for `swift build`
#
# An app already in the output folder is replaced, once its successor is
# complete. Quit it first: one that is running keeps the old files.
#
# Signed ad hoc, which is enough for the Mac it was made on. A copy that was
# downloaded is stopped by Gatekeeper: distributing it takes a Developer ID
# signature and notarization, which this does not do.
#
# The oldest macOS they run on is whatever their libraries ask for — Homebrew
# builds bottles for the system they are installed on — and goes in Info.plist.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
out="$repo/.build"
build=1
apps=()

# product | icon in packaging/icons | category. The files an app opens, and
# whatever else it alone has in Info.plist, are in apps/PRODUCT.plist.in.
catalog="\
LavaEditor|lava-editor|developer-tools
LavaExplorer|lava-explorer|utilities
LavaTerm|lava-term|utilities
LavaView|lava-view|photography
LavaPDF|lava-pdf|productivity
LavaPlayer|lava-player|video
LavaPass|lava-pass|utilities
LavaCalc|lava-calc|utilities
LavaWeather|lava-weather|weather
LavaSpotify|lava-spotify|music
TraceLoom|traceloom|developer-tools"

while [[ $# -gt 0 ]]; do
  case "$1" in
    -o) [[ $# -ge 2 ]] || { echo "-o needs a folder" >&2; exit 2; }
        mkdir -p "$2"; out="$(cd "$2" && pwd)"; shift 2 ;;
    --no-build) build=0; shift ;;
    --all) while IFS='|' read -r name _; do apps+=("$name"); done <<<"$catalog"; shift ;;
    [A-Z]*) grep -q "^$1|" <<<"$catalog" || { echo "no app called $1; there are:" >&2; cut -d'|' -f1 <<<"$catalog" >&2; exit 2; }
        apps+=("$1"); shift ;;
    *) sed -n '2,/^set -euo/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'; exit 2 ;;
  esac
done
[[ "$(uname)" == Darwin ]] || { echo "macOS only" >&2; exit 1; }

[[ ${#apps[@]} -gt 0 ]] || apps=(LavaEditor)

cd "$repo"
for name in "${apps[@]}"; do
  [[ $build == 0 ]] || swift build -c release --product "$name" ${LAVA_BUILD_FLAGS:-} >&2
done
products="$(swift build -c release --show-bin-path)"
for name in "${apps[@]}"; do
  [[ -x "$products/$name" ]] || { echo "no release build of $name in $products" >&2; exit 1; }
done
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT

brew="$(brew --prefix 2>/dev/null || echo /opt/homebrew)"
nprpc="${NPRPC_SWIFT_PATH:-$repo/third-party/nprpc/nprpc_swift}"
[[ -d "$nprpc" ]] || nprpc="$repo/../nprpc/nprpc_swift"

# ── Libraries ──────────────────────────────────────────────────────────────

# LICENSE and the like of the Homebrew package or checkout a library is from.
copy_licenses() { # name folder
  local found=0 file
  for file in "$2"/{LICENSE,LICENCE,COPYING,NOTICE,COPYRIGHT,LGPL}*; do
    [[ -f "$file" ]] || continue
    mkdir -p "$licenses/$1"
    cp "$file" "$licenses/$1/"
    found=1
  done
  [[ $found == 1 ]] || echo "warning: no licence file for $1 in $2" >&2
}

rpaths() { otool -l "$1" | awk '/cmd LC_RPATH/{r=1} r && $1=="path"{print $2; r=0}'; }

# The file a load command of `file`, itself once at `origin`, refers to.
resolve() { # reference origin
  local dir rpath
  dir="$(dirname "$2")"
  case "$1" in
    @loader_path/*) echo "$dir/${1#@loader_path/}" ;;
    @rpath/*)
      while read -r rpath; do
        rpath="${rpath/#@loader_path/$dir}"
        rpath="${rpath/#@executable_path/$products}"
        if [[ -e "$rpath/${1#@rpath/}" ]]; then echo "$rpath/${1#@rpath/}"; return; fi
      done < <(rpaths "$2"; rpaths "$products/$product") ;;
    *) echo "$1" ;;
  esac
}

# Copies what `file` links to into Frameworks, and theirs, and makes every
# reference one the bundle can answer.
bundle_libraries() { # file origin
  local file="$1" origin="$2" reference source name rpath
  # Read before anything is changed.
  local references
  references="$(otool -L "$file" | tail -n +2 | awk '{print $1}')"
  for reference in $references; do
    case "$reference" in /usr/lib/*|/System/*) continue ;; esac
    name="$(basename "$reference")"
    # A library lists its own name first.
    [[ "$name" == "$(basename "$file")" ]] && continue
    # Part of macOS, found through an rpath for the sake of older systems.
    if [[ "$reference" == @rpath/libswift* && -z "$(resolve "$reference" "$origin")" ]]; then
      install_name_tool -change "$reference" "/usr/lib/swift/$name" "$file" 2>/dev/null
      continue
    fi
    if [[ ! -e "$frameworks/$name" ]]; then
      source="$(resolve "$reference" "$origin")"
      [[ -n "$source" && -e "$source" ]] || { echo "cannot find $reference, needed by $origin" >&2; exit 1; }
      add_library "$source" "$name"
    fi
    install_name_tool -change "$reference" "@rpath/$name" "$file" 2>/dev/null
  done
  for rpath in $(rpaths "$file"); do
    install_name_tool -delete_rpath "$rpath" "$file" 2>/dev/null
  done
}

add_library() { # source name
  local source copy="$frameworks/$2" package
  source="$(realpath "$1")"
  cp "$source" "$copy"
  chmod u+w "$copy"
  strip -S "$copy" 2>/dev/null
  install_name_tool -id "@rpath/$2" "$copy" 2>/dev/null
  case "$source" in
    */Cellar/*)
      package="${source#*/Cellar/}"
      copy_licenses "${package%%/*}" "${source%%/Cellar/*}/Cellar/$(cut -d/ -f1,2 <<<"$package")" ;;
  esac
  bundle_libraries "$copy" "$source"
}

# ── One app ────────────────────────────────────────────────────────────────

make_app() { # product icon category
  local product="$1" icon="$2" category="$3"
  # Assembled out of sight, so that a failure leaves the old one alone.
  app="$scratch/$product.app"
  contents="$app/Contents"
  frameworks="$contents/Frameworks"
  resources="$contents/Resources"
  licenses="$resources/Licenses"
  mkdir -p "$contents/MacOS" "$frameworks" "$licenses"

  # ── Executable and its resources ───────────────────────────────────────────
  executable="$contents/MacOS/$product"
  cp "$products/$product" "$executable"
  # The debugger's symbols, a good part of the file. Names in a crash report stay.
  strip -S "$executable" 2>/dev/null
  # The resources of a target are a folder beside the binary, whose accessor has
  # its name. In Resources, where `Bundle.module` looks first in an app.
  for bundle in "$products"/HelloWorld_*.bundle; do
    name="$(basename "$bundle" .bundle)"
    if grep -qaF "$name" "$executable"; then ditto "$bundle" "$resources/$name.bundle"; fi
  done

  bundle_libraries "$executable" "$products/$product"
  install_name_tool -add_rpath @executable_path/../Frameworks "$executable" 2>/dev/null

  # The Vulkan driver is not linked to: the loader finds it through this file,
  # which `LavaApp.open` names to it.
  add_library "$brew/opt/molten-vk/lib/libMoltenVK.dylib" libMoltenVK.dylib
  mkdir -p "$resources/vulkan/icd.d"
  sed 's|"library_path" *: *"[^"]*"|"library_path": "../../../Frameworks/libMoltenVK.dylib"|' \
    "$brew/opt/molten-vk/etc/vulkan/icd.d/MoltenVK_icd.json" > "$resources/vulkan/icd.d/MoltenVK_icd.json"

  mkdir -p "$resources/fontconfig"
  cp "$here/fonts.conf" "$resources/fontconfig/fonts.conf"

  # ── Licences of what is compiled in ────────────────────────────────────────
  cp LICENSE "$licenses/LavaUI-LICENSE"
  for folder in third-party/{stb,vma,yoga} .build/checkouts/*; do
    [[ -d "$folder" ]] && copy_licenses "$(basename "$folder")" "$folder"
  done
  if [[ -d "$nprpc" ]]; then
    copy_licenses nprpc "$nprpc/.."
    # Linked into libnprpc.
    for folder in "$nprpc"/../third_party/{boringssl,ngtcp2,nghttp3,glaze,unordered_dense}; do
      copy_licenses "$(basename "$folder")" "$folder"
    done
  fi

  # ── Icon and Info.plist ────────────────────────────────────────────────────
  swift "$here/make-iconset.swift" "packaging/icons/$icon.svg" "$scratch/$product.iconset"
  iconutil -c icns -o "$resources/$product.icns" "$scratch/$product.iconset"

  minimum="$(for file in "$executable" "$frameworks"/*; do
    otool -l "$file" | awk '$1=="minos"{print $2}'
  done | sort -V | tail -1)"
  documents="$here/apps/$product.plist.in"
  [[ -f "$documents" ]] || documents=/dev/null
  sed -e "/@DOCUMENTS@/{" -e "r $documents" -e "d" -e "}" \
      -e "s|@APP@|$product|g" -e "s|@CATEGORY@|public.app-category.$category|" \
      -e "s|@VERSION@|${LAVA_VERSION:-0.1.0}|" \
      -e "s|@BUILD@|$(git rev-list --count HEAD 2>/dev/null || echo 1)|" \
      -e "s|@MINIMUM_SYSTEM@|$minimum|" "$here/Info.plist.in" > "$contents/Info.plist"
  plutil -lint -s "$contents/Info.plist"

  # ── Nothing may point outside ──────────────────────────────────────────────
  for file in "$executable" "$frameworks"/*; do
    stray="$( { otool -L "$file" | tail -n +2 | awk '{print $1}'; rpaths "$file"; } \
      | grep -vE '^(/usr/lib/|/System/|@rpath/|@executable_path/\.\./Frameworks$)' || true)"
    [[ -z "$stray" ]] || { echo "$file still refers to: $stray" >&2; exit 1; }
  done

  # ── Signature ──────────────────────────────────────────────────────────────
  # Inside out: a bundle's signature covers those of the code in it.
  for file in "$frameworks"/*; do codesign --force -s - "$file" 2>/dev/null; done
  # The linker's own, which would only be reported as replaced.
  codesign --remove-signature "$executable"
  codesign --force -s - "$app"
  codesign --verify --deep --strict "$app"

  rm -rf "${out:?}/$product.app"
  ditto "$app" "$out/$product.app"
  rm -rf "$app"
  app="$out/$product.app"
  echo "$app ($(du -sh "$app" | cut -f1 | tr -d ' ')), macOS $minimum or later"
}

for app_name in "${apps[@]}"; do
  IFS='|' read -r name icon category < <(grep "^$app_name|" <<<"$catalog")
  make_app "$name" "$icon" "$category"
done
