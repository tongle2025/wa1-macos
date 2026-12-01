#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="$ROOT/build/macos-arm64"
APP_DIR="$ROOT/build/WHITE ALBUM.app"

cmake -S "$ROOT" -B "$BUILD_DIR"
cmake --build "$BUILD_DIR" --target wa1_macos -j "$(sysctl -n hw.ncpu)"

rm -rf "$APP_DIR"
mkdir -p "$APP_DIR/Contents/MacOS" "$APP_DIR/Contents/Resources"

cp "$ROOT/packaging/Info.plist" "$APP_DIR/Contents/Info.plist"
cp "$ROOT/packaging/launch" "$APP_DIR/Contents/MacOS/launch"
cp "$BUILD_DIR/wa1_macos" "$APP_DIR/Contents/MacOS/wa1_macos"
chmod +x "$APP_DIR/Contents/MacOS/launch" "$APP_DIR/Contents/MacOS/wa1_macos"

if [[ "${1:-}" == "--standalone" ]]; then
    GAME_SRC="${WA1_GAME_ROOT:-}"
    if [[ -z "$GAME_SRC" || ! -d "$GAME_SRC/Data" ]]; then
        echo "Error: set WA1_GAME_ROOT to your WHITE ALBUM game directory (containing Data/ and the .exe) when using --standalone." >&2
        exit 1
    fi
    python3 "$ROOT/scripts/bundle_dylibs.py" "$APP_DIR"
    mkdir -p "$APP_DIR/Contents/Resources/game_data"
    cp "$GAME_SRC/WHITE ALBUM Memories like Falling Snow.exe" "$APP_DIR/Contents/Resources/game_data/"
    cp -R "$GAME_SRC/Data" "$APP_DIR/Contents/Resources/game_data/Data"
fi

xattr -cr "$APP_DIR"
codesign --force --deep --sign - "$APP_DIR"

echo "Built and signed: $APP_DIR"
