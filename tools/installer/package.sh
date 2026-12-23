#!/bin/bash
# Puts the installer together for one system:
#   package.sh mac|win|linux <program> <kit common folder> <folder with the tools> <out folder>
set -euo pipefail
SYS=$1 PROGRAM=$2 KIT=$3 TOOLS=$4 OUT=$5
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
NAME="SA2B Vita Installer"
mkdir -p "$OUT"
fill() {  # the kit and its tools
    mkdir -p "$1"
    cp -R "$KIT/." "$1/"
    mkdir -p "$1/tools"
    cp "$TOOLS"/* "$1/tools/"
    chmod +x "$1"/tools/*
}
case $SYS in
mac)
    APP="$OUT/$NAME.app"
    rm -rf "$APP"
    mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
    cp "$PROGRAM" "$APP/Contents/MacOS/installer"
    cp "$ROOT/tools/installer/macos/Info.plist" "$APP/Contents/"
    cp "$ROOT/res/installer/icon.icns" "$APP/Contents/Resources/"
    fill "$APP/Contents/Resources/kit"
    for t in "$APP"/Contents/Resources/kit/tools/*; do codesign --force --sign - "$t"; done
    codesign --force --sign - "$APP"
    codesign --verify --deep --strict "$APP"
    # no "._" files: unzipped by anything but the Finder, they would break the signature
    (cd "$OUT" && rm -f "SA2B-Vita-Installer-macOS.zip" && ditto -c -k --norsrc --noextattr --noqtn --keepParent "$NAME.app" "SA2B-Vita-Installer-macOS.zip")
    ;;
win)
    DIR="$OUT/$NAME"
    rm -rf "$DIR"
    mkdir -p "$DIR"
    cp "$PROGRAM" "$DIR/$NAME.exe"
    fill "$DIR/kit"
    (cd "$OUT" && rm -f "SA2B-Vita-Installer-Windows.zip" && zip -qr9X "SA2B-Vita-Installer-Windows.zip" "$NAME")
    ;;
linux)
    DIR="$OUT/AppDir"
    rm -rf "$DIR"
    mkdir -p "$DIR/usr/bin" "$DIR/usr/share/sa2b-installer"
    cp "$PROGRAM" "$DIR/usr/bin/sa2b-installer"
    fill "$DIR/usr/share/sa2b-installer/kit"
    cp "$ROOT/tools/installer/linux/sa2b-installer.desktop" "$ROOT/tools/installer/linux/AppRun" "$DIR/"
    cp "$ROOT/res/installer/icon.png" "$DIR/sa2b-installer.png"
    chmod +x "$DIR/AppRun"
    # then, in the Dockerfile's system: linux/appimage.sh "$DIR" <runtime-x86_64> "$OUT/SA2B-Vita-Installer-Linux-x86_64.AppImage"
    ;;
esac
ls -la "$OUT"
