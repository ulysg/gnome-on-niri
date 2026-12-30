#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/build"
PREFIX="$BUILD/prefix"
NATIVE_BUILD="$BUILD/native"
DATA_DIR="$BUILD/data"

FROM_SOURCE=0
if [[ "${1:-}" == "--from-source" ]]; then
    FROM_SOURCE=1
fi

prepare_data() {
    mkdir -p "$DATA_DIR/gnome-shell/extensions" "$DATA_DIR/gnome-shell/modes"
    ln -sfn "$ROOT/extension/niri-panel@local" \
        "$DATA_DIR/gnome-shell/extensions/niri-panel@local"
    ln -sfn "$ROOT/share/gnome-shell/modes/niri-panel.json" \
        "$DATA_DIR/gnome-shell/modes/niri-panel.json"
}

build_native() {
    if [[ ! -f "$NATIVE_BUILD/build.ninja" ]]; then
        meson setup "$NATIVE_BUILD" "$ROOT/native" \
            --prefix="$PREFIX" \
            --libdir=lib
    fi
    ninja -C "$NATIVE_BUILD"
}

build_shell_from_source() {
    export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:$PREFIX/share/pkgconfig:${PKG_CONFIG_PATH:-}"
    export LD_LIBRARY_PATH="$PREFIX/lib:$PREFIX/lib/mutter-51:$PREFIX/lib/gnome-shell:${LD_LIBRARY_PATH:-}"
    export GI_TYPELIB_PATH="$PREFIX/lib:$PREFIX/lib/mutter-51:$PREFIX/lib/gnome-shell:${GI_TYPELIB_PATH:-}"

    if [[ ! -f "$BUILD/mutter/build.ninja" ]]; then
        meson setup "$BUILD/mutter" "$ROOT/mutter" \
            --prefix="$PREFIX" \
            --libdir=lib \
            -Dtests=disabled \
            -Ddocs=false \
            -Dcogl_tests=false \
            -Dclutter_tests=false \
            -Dmutter_tests=false \
            -Dinstalled_tests=false \
            -Dxwayland=false \
            -Dudev_dir="$PREFIX/lib/udev"
    fi
    ninja -C "$BUILD/mutter" install

    if [[ ! -f "$BUILD/gnome-shell/build.ninja" ]]; then
        meson setup "$BUILD/gnome-shell" "$ROOT/gnome-shell" \
            --prefix="$PREFIX" \
            --libdir=lib \
            -Dtests=false \
            -Dman=false \
            -Dgtk_doc=false \
            -Dnetworkmanager=false \
            -Dportal_helper=false \
            -Dcamera_monitor=false \
            -Dextensions_tool=false \
            -Dsystemd=false
    fi
    ninja -C "$BUILD/gnome-shell" install
}

if [[ "$FROM_SOURCE" -eq 1 ]]; then
    build_shell_from_source
fi

build_native
prepare_data

echo "Build complete."
echo "  native addon: $NATIVE_BUILD/libniri-panel.so"
echo "  typelib:      $NATIVE_BUILD/Niri-1.0.typelib"
echo "  data dir:     $DATA_DIR"
if [[ ! -x "$PREFIX/bin/gnome-shell" ]]; then
    echo "No built shell in $PREFIX; launcher will use installed gnome-shell."
fi
