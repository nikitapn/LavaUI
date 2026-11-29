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
# What git tracks and is still not ours: the submodules and fetched trees
# under third-party, and the docs site's minified htmx and highlight.js.
vendored='^(\./)?(third-party|canvas/third-party|docs/site/web/vendor)(/|$)'

exec cloc \
  --vcs=git \
  --fullpath \
  --not-match-d="$vendored" \
  "$@"
