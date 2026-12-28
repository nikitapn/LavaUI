#!/usr/bin/env bash
# Builds the LavaUI apps and installs them in ~/Applications, or updates the
# ones already there.
#
#   packaging/macos/install.sh                        # every app
#   packaging/macos/install.sh LavaExplorer LavaTerm  # these
#   packaging/macos/install.sh --no-build             # from the last release build
#
# Takes the options and variables of make-app.sh, which makes the bundles.
# To remove an app, drag it to the Trash.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
folder="$HOME/Applications"
named=0
for argument in "$@"; do
  case "$argument" in
    --no-build|--all) ;;
    [A-Z]*) named=1 ;;
    *) sed -n '2,/^set -euo/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'; exit 2 ;;
  esac
done
[[ $named == 1 ]] || set -- --all "$@"

"$here/make-app.sh" "$@" -o "$folder"

# Finder notices by itself, but not at once: Open With and Spotlight should
# know them now.
register=/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister
for app in "$folder"/*.app; do
  identifier="$(defaults read "$app/Contents/Info" CFBundleIdentifier 2>/dev/null || true)"
  [[ "$identifier" == dev.lavaui.* ]] || continue
  [[ ! -x "$register" ]] || "$register" -f "$app"
  # One that is open goes on as the old version until it is started again.
  if pgrep -qf "^$app/Contents/MacOS/"; then
    echo "$(basename "$app" .app) is open: quit and reopen it for the new version"
  fi
done
echo "Installed in $folder"
