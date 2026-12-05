#!/usr/bin/env bash
set -euo pipefail

source_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
case "${XDG_DATA_HOME:-}" in
    /*) data_dir="$XDG_DATA_HOME" ;;
    *) data_dir="$HOME/.local/share" ;;
esac
extension_dir="$data_dir/lavaeditor/extensions/nprpc.npidl"

mkdir -p -- "$extension_dir"
install -m 644 -- "$source_dir/extension.json" "$extension_dir/extension.json"
echo "Installed NPIDL extension to $extension_dir"
