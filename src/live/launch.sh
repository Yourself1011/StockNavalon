#!/bin/sh
# Starts the Steam app with stockNavalon's live library loaded (docs/live.md):
#   src/live/launch.sh [path to Polytopia.app]
# then python -m stocknavalon.live <run directory>.
# Steam must be running. The library logs to /tmp/stocknavalon-live.log.
set -e
cd "$(dirname "$0")/../.."
APP=${1:-"$HOME/Library/Application Support/Steam/steamapps/common/The Battle of Polytopia/Polytopia.app"}
LIBRARY="$PWD/build/release/liblive.dylib"
if [ ! -f "$LIBRARY" ]; then
    echo "build the library first: cmake --build --preset release --target live" >&2
    exit 1
fi
VERSION=$(/usr/libexec/PlistBuddy -c "Print CFBundleShortVersionString" "$APP/Contents/Info.plist")
PINNED=$(/usr/libexec/PlistBuddy -c "Print CFBundleShortVersionString" game/current/Info.plist)
if [ "$VERSION" != "$PINNED" ]; then
    echo "the app is $VERSION but the oracle's pinned build is $PINNED: run src/oracle/setup.sh" >&2
fi
EXECUTABLE=$(/usr/libexec/PlistBuddy -c "Print CFBundleExecutable" "$APP/Contents/Info.plist")
# The game's Steam id, so it doesn't hand its start back to Steam, which
# would start it again without the library
export SteamAppId="${STEAM_APP_ID:-874390}" SteamGameId="${STEAM_APP_ID:-874390}"
# in the background, its own output kept out of the way
DYLD_INSERT_LIBRARIES="$LIBRARY" "$APP/Contents/MacOS/$EXECUTABLE" > /tmp/stocknavalon-app.log 2>&1 &
echo "the app is starting (its output in /tmp/stocknavalon-app.log, the library's in /tmp/stocknavalon-live.log)"
echo "now: python -m stocknavalon.live <run directory>"
