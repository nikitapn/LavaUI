#!/usr/bin/env bash
set -euo pipefail

source_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
if [[ ! -x "$source_dir/server/lib/tsc" && -f "$source_dir/package.sh" ]]; then
    scratch="$(mktemp -d)"
    trap 'rm -rf -- "$scratch"' EXIT
    "$source_dir/package.sh" "$scratch/extension.tar.gz"
    tar -xzf "$scratch/extension.tar.gz" -C "$scratch"
    "$scratch/TypeScript/install.sh"
    exit
fi

version="$("$source_dir/server/lib/tsc" --version)"
version="${version#Version }"
if [[ ! "$version" =~ ^7\.[0-9]+\.[0-9]+$ ]]; then
    echo "The extension requires a bundled TypeScript 7 executable." >&2
    exit 1
fi

case "${XDG_DATA_HOME:-}" in
    /*) data_dir="$XDG_DATA_HOME" ;;
    *) data_dir="$HOME/.local/share" ;;
esac
extension_dir="$data_dir/lavaeditor/extensions/microsoft.typescript-go"

mkdir -p -- "$extension_dir/server"
scratch="$(mktemp -d "$extension_dir/.install.XXXXXX")"
trap 'rm -rf -- "$scratch"' EXIT

if [[ ! -x "$extension_dir/server/$version/lib/tsc" ]]; then
    cp -R -- "$source_dir/server" "$scratch/$version"
    mv -n -- "$scratch/$version" "$extension_dir/server/"
fi
install -m 644 -- "$source_dir/extension.json" "$scratch/extension.json"
printf '%s\n' "$version" > "$scratch/server-version"
mv -f -- "$scratch/server-version" "$extension_dir/server-version"
mv -f -- "$scratch/extension.json" "$extension_dir/extension.json"
echo "Installed TypeScript $version extension to $extension_dir"
