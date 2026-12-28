#!/usr/bin/env bash
set -euo pipefail
DIR="$(cd "$(dirname "$0")/.." && pwd)"
APP="$DIR/build/ZR.app"
ICONSET="$DIR/build/AppIcon.iconset"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$ICONSET"

# Generate 1024x1024 icon and macOS .icns bundle
swift "$DIR/macos/make_icon.swift" "$DIR/build/icon_1024.png"
for s in 16 32 128 256 512; do
  sips -z $s $s "$DIR/build/icon_1024.png" --out "$ICONSET/icon_${s}x${s}.png" >/dev/null
  s2=$((s * 2))
  sips -z $s2 $s2 "$DIR/build/icon_1024.png" --out "$ICONSET/icon_${s}x${s}@2x.png" >/dev/null
done
iconutil -c icns "$ICONSET" -o "$APP/Contents/Resources/AppIcon.icns"
rm -rf "$ICONSET"

cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleExecutable</key><string>ZR</string>
  <key>CFBundleIconFile</key><string>AppIcon</string>
  <key>CFBundleIdentifier</key><string>local.nikon.zrui</string>
  <key>CFBundleName</key><string>zr-gui</string>
  <key>CFBundleDisplayName</key><string>ZR</string>
  <key>LSHasLocalizedDisplayName</key><true/>
  <key>CFBundleDevelopmentRegion</key><string>en</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>LSMinimumSystemVersion</key><string>13.0</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>NSAppTransportSecurity</key>
  <dict><key>NSAllowsLocalNetworking</key><true/></dict>
</dict>
</plist>
PLIST

# The bundle stays ZR.app; Dock and Finder show zr-gui.
mkdir -p "$APP/Contents/Resources/en.lproj"
printf 'CFBundleName = "zr-gui";\nCFBundleDisplayName = "zr-gui";\n' > "$APP/Contents/Resources/en.lproj/InfoPlist.strings"

swiftc -O -framework Cocoa -framework WebKit \
  "$DIR/macos/ServerOutput.swift" "$DIR/macos/main.swift" -o "$APP/Contents/MacOS/ZR"
touch "$APP"
echo "Built $APP (with AppIcon.icns)"
