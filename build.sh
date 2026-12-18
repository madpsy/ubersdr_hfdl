#!/usr/bin/env bash
# build.sh — build ubersdr_iq and hfdl_launcher
#
# Usage:
#   ./build.sh              # build both binaries in this directory
#   ./build.sh install      # build and install to /usr/local/bin (requires sudo)
#   ./build.sh aero         # re-download the aviation map data now
#   ./build.sh clean        # remove built binaries
#
# The build also downloads the aviation map data (airports, runways,
# frequencies, navaids from OurAirports, public domain) into static/aero/ so
# the launcher never fetches it at run time. It is refreshed when older than
# AERO_MAX_AGE_DAYS (default 7); set AERO_SKIP=1 to leave it alone.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

UBERSDR_BIN="ubersdr_iq"
LAUNCHER_BIN="hfdl_launcher"
INSTALL_DIR="${INSTALL_DIR:-/usr/local/bin}"
AERO_DIR="static/aero"
AERO_FILE="$AERO_DIR/aero.gob.gz"
AERO_MAX_AGE_DAYS="${AERO_MAX_AGE_DAYS:-7}"

# aero [force] — download and compile the aviation map data.
aero() {
    if [[ "${1:-}" != "force" ]]; then
        if [[ "${AERO_SKIP:-}" == "1" ]]; then
            echo "Skipping aviation data (AERO_SKIP=1)"
            return
        fi
        if [[ -f "$AERO_FILE" && -z "$(find "$AERO_FILE" -mtime +"$AERO_MAX_AGE_DAYS" 2>/dev/null)" ]]; then
            echo "Aviation data is up to date ($AERO_FILE)"
            return
        fi
    fi
    echo "Downloading aviation data (OurAirports)..."
    if ! go run ./cmd/aerodata -out "$AERO_DIR"; then
        if [[ -f "$AERO_FILE" ]]; then
            echo "warning: aviation data refresh failed; keeping the existing $AERO_FILE" >&2
        else
            echo "error: could not download the aviation data; the map overlay will be empty" >&2
            echo "       (retry with: ./build.sh aero, or skip with AERO_SKIP=1)" >&2
            exit 1
        fi
    fi
}

build() {
    echo "Building $UBERSDR_BIN..."
    go build -o "$UBERSDR_BIN" .

    echo "Building $LAUNCHER_BIN..."
    go build -o "$LAUNCHER_BIN" ./cmd/hfdl_launcher/

    aero

    echo "Done: $SCRIPT_DIR/$UBERSDR_BIN  $SCRIPT_DIR/$LAUNCHER_BIN"
}

install() {
    build
    echo "Installing to $INSTALL_DIR..."
    sudo cp "$UBERSDR_BIN" "$LAUNCHER_BIN" "$INSTALL_DIR/"
    echo "Installed $INSTALL_DIR/$UBERSDR_BIN and $INSTALL_DIR/$LAUNCHER_BIN"
}

clean() {
    echo "Removing built binaries..."
    rm -f "$UBERSDR_BIN" "$LAUNCHER_BIN"
    echo "Done"
}

case "${1:-build}" in
    build)   build   ;;
    install) install ;;
    clean)   clean   ;;
    aero)    aero force ;;
    *)
        echo "Usage: $0 [build|install|aero|clean]" >&2
        exit 1
        ;;
esac
