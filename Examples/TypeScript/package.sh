#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 1 ]]; then
    echo "Usage: $0 OUTPUT.tar.gz" >&2
    exit 2
fi

source_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
version=7.0.2
case "$(uname -s)" in
    Linux) platform=linux ;;
    Darwin) platform=darwin ;;
    *) echo "TypeScript packaging requires Linux or macOS." >&2; exit 1 ;;
esac
case "$(uname -m)" in
    x86_64) arch=x64 ;;
    aarch64|arm64) arch=arm64 ;;
    *) echo "TypeScript packaging requires x86-64 or ARM64." >&2; exit 1 ;;
esac

scratch="$(mktemp -d)"
trap 'rm -rf -- "$scratch"' EXIT
archive="${TYPESCRIPT_TARBALL:-}"
if [[ -z "$archive" ]]; then
    package="@typescript/typescript-$platform-$arch@$version"
    filename="$(npm pack --ignore-scripts --pack-destination "$scratch" --silent "$package")"
    archive="$scratch/$filename"
fi

bundle="$scratch/TypeScript"
mkdir -p -- "$bundle/server"
tar -xzf "$archive" --strip-components 1 -C "$bundle/server"
if [[ "$("$bundle/server/lib/tsc" --version)" != "Version $version" ]]; then
    echo "Expected TypeScript $version for $platform-$arch." >&2
    exit 1
fi
cp -- "$source_dir/extension.json" "$source_dir/install.sh" "$source_dir/README.md" "$bundle/"
tar -czf "$1" -C "$scratch" TypeScript
echo "Packaged TypeScript $version ($platform-$arch) in $1"
