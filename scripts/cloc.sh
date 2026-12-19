#!/usr/bin/env bash
# Count lines of code: what git tracks, less the code we only vendor.
# Usage: scripts/cloc.sh [extra cloc args, e.g. --by-file]
set -euo pipefail

cd "$(dirname "$0")/.."

command -v cloc >/dev/null || { echo "cloc not found (install the 'cloc' package)" >&2; exit 1; }

# Only files git tracks (`--vcs=git`), rather than the tree on disk minus a
# list of names to skip. That list kept going stale: every build directory
# with a new name (.build-tracy, .build-tracy-full, docs/site/.build-docker,
# SwiftPM's checkouts of every dependency inside them), every agent worktree
# under .claude/worktrees, every generated file — the IDL stubs, the editor
# extension API's, the indexer's — was counted until somebody noticed. Two
# and a half million lines of other people's code, the last time.
#
# What git tracks and is still not hand-written code: third-party trees,
# generated SPIR-V hex headers (*/spv), npidl-generated drawlist stubs, and
# the docs site's minified htmx and highlight.js.
excluded='(^|/)third-party(/|$)|^(\./)?(docs/site/web/vendor|Sources/CLavaForge(Render|CMS)/spv|canvas/src/render/gen|Sources/LavaUI/Generated)(/|$)'

exec cloc \
  --vcs=git \
  --fullpath \
  --timeout=0 \
  --not-match-d="$excluded" \
  "$@"
