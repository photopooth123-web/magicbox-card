#!/usr/bin/env bash
# Builds helper/gphoto-helper (or .exe) against an installed libgphoto2.
# Linux:   sudo apt install libgphoto2-dev build-essential pkg-config
# macOS:   brew install libgphoto2 pkg-config
# Windows: run inside the "MSYS2 MinGW 64-bit" shell (see GPHOTO.md)
set -e
cd "$(dirname "$0")/.."
OUT=helper/gphoto-helper
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) OUT=helper/gphoto-helper.exe ;; esac
# -lgphoto2_port is named explicitly: the helper calls the port list functions (LIST and INIT <port>).
gcc -O2 -Wall -o "$OUT" helper/gphoto-helper.c $(pkg-config --cflags --libs libgphoto2) -lgphoto2_port
echo "built $OUT"
if [ "$OUT" = helper/gphoto-helper.exe ]; then
  echo "Now copy the DLLs it needs next to it (see GPHOTO.md, step 5)."
fi
