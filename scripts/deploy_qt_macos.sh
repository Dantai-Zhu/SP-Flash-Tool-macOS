#!/bin/bash
# Re-deploy Homebrew Qt into the app bundle after a local qmake/make rebuild.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
app="${1:-$here/../source/flash_tool.app}"
qt="${QT_PREFIX:-/opt/homebrew/opt/qt}"

"$qt/bin/macdeployqt" "$app" -always-overwrite \
  "-libpath=$qt/lib" \
  "-libpath=/opt/homebrew/opt/qtsvg/lib" \
  "-libpath=/opt/homebrew/opt/qtvirtualkeyboard/lib"

python3 "$here/fix_bundle_rpaths.py" "$app"
