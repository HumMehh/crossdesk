#!/usr/bin/env bash
# Rebuild the desktop binary and repackage it into the macOS app bundle that
# the login LaunchAgent starts.
#
# Why a script: an ad-hoc signed bundle must be re-sealed and re-registered on
# every rebuild, otherwise the binary fails to load its dylib or the system
# stops trusting the bundle.
#
# macOS re-prompts for Screen Recording after a rebuild because the code
# signature (cdhash) changes. That is expected; the script prints a reminder.
#
# Usage:
#   apps/desktop/scripts/rebuild-and-install.sh            # build + package + restart
#   apps/desktop/scripts/rebuild-and-install.sh --no-run   # build + package only
#   RESIGN_ONLY=1 apps/desktop/scripts/rebuild-and-install.sh   # repackage current binary

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
BUILD_DIR="$ROOT/build/macosx/arm64/release"
APP="${CROSSDESK_APP:-$HOME/Applications/CrossDeskDev.app}"
BUNDLE_ID="${CROSSDESK_BUNDLE_ID:-cn.crossdesk.app.dev}"
LAUNCH_AGENT="$HOME/Library/LaunchAgents/CrossDesk.plist"
LSREGISTER="/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister"

run_app=1
for arg in "$@"; do
  case "$arg" in
    --no-run) run_app=0 ;;
    -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
    *) echo "unknown argument: $arg" >&2; exit 2 ;;
  esac
done

log() { printf '\033[1;34m==>\033[0m %s\n' "$*"; }
die() { printf '\033[1;31mERROR:\033[0m %s\n' "$*" >&2; exit 1; }

# ---------------------------------------------------------------- build ----
if [[ "${RESIGN_ONLY:-0}" != "1" ]]; then
  log "Building desktop binary"
  export PATH="$HOME/.local/bin:$PATH"
  export CARGO_BUILD_JOBS="${CARGO_BUILD_JOBS:-1}"
  export CMAKE_BUILD_PARALLEL_LEVEL="${CMAKE_BUILD_PARALLEL_LEVEL:-1}"
  export XMAKE_JOBS="${XMAKE_JOBS:-1}"
  command -v xmake >/dev/null || die "xmake not found (expected in ~/.local/bin)"
  ( cd "$ROOT" && xmake b -y )
  [[ -x "$BUILD_DIR/crossdesk" ]] || die "missing $BUILD_DIR/crossdesk"
fi

# ------------------------------------------------------------- packaging ---
log "Packaging into $APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"

if [[ ! -f "$APP/Contents/Info.plist" ]]; then
  die "$APP/Contents/Info.plist missing; recreate the bundle first"
fi

/usr/libexec/PlistBuddy -c "Set :CFBundleIdentifier $BUNDLE_ID" \
  "$APP/Contents/Info.plist" >/dev/null 2>&1 \
  || /usr/libexec/PlistBuddy -c "Add :CFBundleIdentifier string $BUNDLE_ID" \
       "$APP/Contents/Info.plist"

cp -f "$BUILD_DIR/crossdesk" "$APP/Contents/MacOS/CrossDesk"
cp -f "$BUILD_DIR/libslint_cpp.dylib" "$APP/Contents/MacOS/"
chmod +x "$APP/Contents/MacOS/CrossDesk"

# The binary references libslint_cpp.dylib without an rpath; keep it loadable
# from the bundle directory so no DYLD_LIBRARY_PATH is needed at launch.
if ! otool -l "$APP/Contents/MacOS/CrossDesk" | grep -q "path @executable_path "; then
  log "Adding @executable_path rpath"
  install_name_tool -add_rpath @executable_path "$APP/Contents/MacOS/CrossDesk"
fi

# Prefer a real signing identity: TCC keys the Screen Recording grant to it, so
# rebuilding with the same certificate keeps the permission. Ad-hoc signing
# changes the hash on every build and forces the user to re-approve.
SIGN_ID="${CROSSDESK_SIGN_ID:-}"
if [[ -z "$SIGN_ID" ]]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | grep -m1 -o '[0-9A-F]\{40\}' || true)"
fi
if [[ -n "$SIGN_ID" ]]; then
  log "Re-signing with identity $SIGN_ID"
  codesign --force --deep --sign "$SIGN_ID" "$APP" 2>&1 | sed 's/^/    /'
else
  log "Re-signing (ad-hoc; macOS will ask for permissions after each rebuild)"
  codesign --force --deep --sign - "$APP" 2>&1 | sed 's/^/    /'
fi
codesign --verify --deep --strict "$APP" || die "signature verification failed"

"$LSREGISTER" -f "$APP" || true

# ------------------------------------------------------------- restart -----
if [[ $run_app -eq 1 ]]; then
  log "Restarting app"
  pkill -9 -f "$APP/Contents/MacOS/CrossDesk" 2>/dev/null || true
  sleep 1
  # Relaxed launch (no --autostart) so the window is visible for a manual check.
  open "$APP"
fi

cat <<'EOF'

Done. Notes:
  * macOS may ask for Screen Recording / Accessibility again after a rebuild
    because the code signature changed; approve it once in System Settings.
  * The login LaunchAgent starts the app with --autostart on next login:
      ~/Library/LaunchAgents/CrossDesk.plist
  * Runtime diagnostics (USB tunnel / session loopback):
      CROSSDESK_DIAG=1 <app binary>
    Logs: ~/Library/Logs/CrossDesk/crossdesk.log
EOF
