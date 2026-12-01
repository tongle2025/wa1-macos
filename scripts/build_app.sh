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

xattr -cr "$APP_DIR"
codesign --force --deep --sign - "$APP_DIR"

echo "Built and signed: $APP_DIR"
