#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-"$here/../out"}
app="$out/Baldur AV1.app"
mkdir -p "$app/Contents/MacOS"
cat > "$app/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>io.github.pipigaui.baldur.av1</string>
<key>CFBundleExecutable</key><string>BaldurAV1</string>
<key>CFBundleName</key><string>Baldur AV1</string>
<key>CFBundleShortVersionString</key><string>1.0</string>
<key>CFBundleVersion</key><string>1</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>LSMinimumSystemVersion</key><string>14.0</string>
<key>NSHighResolutionCapable</key><true/>
<key>CFBundleDocumentTypes</key><array><dict>
  <key>CFBundleTypeName</key><string>AV1 MP4</string>
  <key>CFBundleTypeRole</key><string>Viewer</string>
  <key>LSHandlerRank</key><string>Alternate</string>
  <key>LSItemContentTypes</key><array><string>public.mpeg-4</string></array>
</dict></array>
</dict></plist>
PLIST

compile_av1() {
  xcrun -sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -Wall -Wextra -Werror \
    -Wno-deprecated-declarations -O2 "$@"
}
compile_av1 -std=c11 "$here/baldur-av1-deps.c" -o "$out/baldur-av1-deps"
compile_av1 -std=c11 -c -DBALDUR_AV1_LIBRARY "$here/baldur-av1-deps.c" -o "$out/avdeps.o"
compile_av1 -fobjc-arc -framework Foundation -framework AVFoundation -framework CoreMedia \
  -framework CoreVideo -framework VideoToolbox -lz "$here/baldur-av1-probe.m" \
  "$here/BaldurAV1.m" "$out/avdeps.o" -o "$out/baldur-av1-probe"
compile_av1 -fobjc-arc -DBALDUR_AV1_APP -framework AppKit -framework AVKit -framework AVFoundation \
  "$here/BaldurAV1.m" "$out/avdeps.o" -o "$app/Contents/MacOS/BaldurAV1"
for artifact in "$out/baldur-av1-deps" "$out/baldur-av1-probe" "$app"; do
  codesign --force --sign - "$artifact"
  codesign --verify --strict "$artifact"
done
printf '%s\n' "$app"
