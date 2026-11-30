#!/bin/bash
# Builds the firmware and publishes it as a GitHub release, which players
# install from Settings > System > Software update.
#
#   tools/release.sh            # version from FIRMWARE_VERSION in Config.h
#
# Bump FIRMWARE_VERSION first (players only take a higher version), commit
# and push; the release is tagged v<version> at the pushed HEAD.
set -euo pipefail
cd "$(dirname "$0")/.."
FQBN="esp32:esp32:esp32:PSRAM=enabled,FlashSize=16M,PartitionScheme=app3M_fat9M_16MB"
VERSION=$(sed -n 's/^#define FIRMWARE_VERSION "\(.*\)".*/\1/p' Config.h)
TAG="v$VERSION"
[ -n "$VERSION" ] || { echo "FIRMWARE_VERSION not found in Config.h"; exit 1; }
[ -z "$(git status --porcelain --untracked-files=no)" ] || { echo "Commit your changes first"; exit 1; }
git fetch -q origin
[ "$(git rev-parse HEAD)" = "$(git rev-parse @{u})" ] || { echo "Push first"; exit 1; }
if gh release view "$TAG" >/dev/null 2>&1; then echo "$TAG exists already: bump FIRMWARE_VERSION"; exit 1; fi

BUILD=$(mktemp -d)
arduino-cli compile -b "$FQBN" --build-path "$BUILD" . | grep -E "Sketch uses|Global"
cp "$BUILD/MP3Player.ino.bin" "$BUILD/mp3player-$VERSION.bin"
gh release create "$TAG" "$BUILD/mp3player-$VERSION.bin" --target "$(git rev-parse HEAD)" \
  --title "$TAG" --notes "Firmware $VERSION for the ESP32-WROVER player. Install from Settings > System > Software update, or flash over USB."
rm -rf "$BUILD"
