#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out="${1:-$here/../out}"
app="$out/BaldurTouchKeyboard.app"
mkdir -p "$app/Contents/MacOS"
cp "$here/BaldurTouchKeyboard-Info.plist" "$app/Contents/Info.plist"
xcrun --sdk macosx clang++ \
    -std=c++17 -fobjc-arc -fblocks -O2 -Wall -Wextra \
    -arch arm64 -mmacosx-version-min=14.0 \
    -framework Foundation -framework AppKit -framework ApplicationServices \
    -framework Carbon -framework CoreGraphics -framework IOKit -framework QuartzCore \
    "$here/BaldurTouchKeyboard.mm" \
    -o "$app/Contents/MacOS/BaldurTouchKeyboard"
plutil -lint "$app/Contents/Info.plist"
plutil -lint "$here/org.unixnu.baldur-touch-keyboard.plist"
codesign --force --sign - "$app"
codesign --verify --strict "$app"
"$app/Contents/MacOS/BaldurTouchKeyboard" --self-test
printf '%s\n' "$app"
