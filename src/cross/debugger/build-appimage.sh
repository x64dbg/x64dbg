#!/bin/bash
set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
CROSS_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$CROSS_DIR/../.." && pwd)"
BUILD_DIR="$CROSS_DIR/build-linux"

# Build
cmake -G Ninja -B "$BUILD_DIR" -S "$CROSS_DIR" \
    -DCMAKE_BUILD_TYPE=Release \
    -DX64DBG_RELEASE="${X64DBG_RELEASE:-OFF}"
cmake --build "$BUILD_DIR" --target debugger

# Create AppDir structure inside build directory
APPDIR="$BUILD_DIR/AppDir"
rm -rf "$APPDIR"
mkdir -p "$APPDIR/usr/bin"
mkdir -p "$APPDIR/usr/share/applications"
mkdir -p "$APPDIR/usr/share/icons/hicolor/256x256/apps"

# Copy the debugger binary
cp "$BUILD_DIR/debugger" "$APPDIR/usr/bin/"

# Copy the icon
cp "$REPO_ROOT/src/bug_black_outline.png" "$APPDIR/usr/share/icons/hicolor/256x256/apps/x64dbg.png"

# Bundle optional release notes for Help -> Release Notes and first-launch display
if [ -n "${RELEASE_NOTES:-}" ] && [ -f "$RELEASE_NOTES" ]; then
    mkdir -p "$APPDIR/usr/share/x64dbg"
    install -m 0644 "$RELEASE_NOTES" "$APPDIR/usr/share/x64dbg/release-notes.md"
fi

# Create .desktop file
cat > "$APPDIR/usr/share/applications/x64dbg.desktop" << 'EOF'
[Desktop Entry]
Type=Application
Name=x64dbg
Exec=debugger
Icon=x64dbg
Categories=Development;Debugger;
Comment=Open-source debugger for Linux
EOF

# Detect Qt plugins directory and enable Wayland plugins when available
export QMAKE="${QMAKE:-/usr/bin/qmake}"
QT_PLUGINS_DIR="$("$QMAKE" -query QT_INSTALL_PLUGINS)"

WAYLAND_PLATFORMS=""
for plugin in libqwayland-egl.so libqwayland-generic.so; do
    if [ -f "$QT_PLUGINS_DIR/platforms/$plugin" ]; then
        WAYLAND_PLATFORMS="${WAYLAND_PLATFORMS:+$WAYLAND_PLATFORMS;}$plugin"
    fi
done
if [ -n "$WAYLAND_PLATFORMS" ]; then
    export EXTRA_PLATFORM_PLUGINS="${EXTRA_PLATFORM_PLUGINS:+$EXTRA_PLATFORM_PLUGINS;}$WAYLAND_PLATFORMS"
fi

# Step 1: Populate AppDir with Qt plugins and runtime libraries
linuxdeploy --appdir "$APPDIR" \
    --plugin qt \
    --desktop-file "$APPDIR/usr/share/applications/x64dbg.desktop" \
    --icon-file "$APPDIR/usr/share/icons/hicolor/256x256/apps/x64dbg.png" \
    --executable "$APPDIR/usr/bin/debugger"

# Step 2: Bundle Wayland graphics integration and any extra decoration plugins (e.g. QAdwaitaDecorations)
if [ -n "$WAYLAND_PLATFORMS" ]; then
    for subdir in wayland-graphics-integration-client wayland-decoration-client; do
        if [ -d "$QT_PLUGINS_DIR/$subdir" ]; then
            mkdir -p "$APPDIR/usr/plugins/$subdir"
            for so in "$QT_PLUGINS_DIR/$subdir/"*.so; do
                [ -f "$so" ] || continue
                dst="$APPDIR/usr/plugins/$subdir/$(basename "$so")"
                if [ ! -f "$dst" ]; then
                    cp -a "$so" "$dst"
                fi
                if command -v patchelf >/dev/null 2>&1; then
                    patchelf --set-rpath '$ORIGIN/../../lib:$ORIGIN' "$dst"
                fi
            done
        fi
    done
fi

# Step 3: Exclude libwayland-* so Wayland sessions use one consistent host Wayland stack
rm -f "$APPDIR"/usr/lib/libwayland-*.so*

# Step 4: Wrap AppRun to isolate host Qt plugin env vars and select bundled Wayland decorations
rm -f "$APPDIR/AppRun"
cat > "$APPDIR/AppRun" << 'EOF'
#!/bin/sh
HERE="$(dirname "$(readlink -f "$0")")"

# Keep host Qt plugin paths from clashing with the AppImage's bundled Qt.
unset QT_PLUGIN_PATH
unset QT_QPA_PLATFORM_PLUGIN_PATH

if [ -d "$HERE/apprun-hooks" ]; then
    export APPDIR="${APPDIR:-$HERE}"
    for hook in "$HERE"/apprun-hooks/*.sh; do
        [ -f "$hook" ] && . "$hook"
    done
fi

# Use bundled QAdwaitaDecorations on GNOME Wayland when available (crisp native
# Wayland HiDPI + GNOME titlebar/shadows), and sanitize distro-set QT_WAYLAND_DECORATION
# values that point to host plugins not present inside the AppImage.
HAS_ADWAITA=0
if [ -f "$HERE/usr/plugins/wayland-decoration-client/libqadwaitadecorations.so" ]; then
    HAS_ADWAITA=1
fi

if [ "$XDG_SESSION_TYPE" = "wayland" ] || [ -n "$WAYLAND_DISPLAY" ]; then
    if [ -z "$QT_WAYLAND_DECORATION" ]; then
        case "${XDG_CURRENT_DESKTOP}:${XDG_SESSION_DESKTOP}" in
            *GNOME*|*gnome*)
                if [ "$HAS_ADWAITA" = "1" ]; then
                    export QT_WAYLAND_DECORATION=adwaita
                fi
                ;;
        esac
    else
        case "$QT_WAYLAND_DECORATION" in
            bradient) ;;
            adwaita|gnome)
                if [ "$HAS_ADWAITA" != "1" ]; then
                    export QT_WAYLAND_DECORATION=bradient
                fi
                ;;
            *)
                if [ "$HAS_ADWAITA" = "1" ]; then
                    export QT_WAYLAND_DECORATION=adwaita
                else
                    export QT_WAYLAND_DECORATION=bradient
                fi
                ;;
        esac
    fi
fi

exec "$HERE/usr/bin/debugger" "$@"
EOF
chmod 0755 "$APPDIR/AppRun"

# Step 5: Pack the AppImage
export OUTPUT="${OUTPUT:-$BUILD_DIR/x64dbg.AppImage}"
export LDAI_OUTPUT="$OUTPUT"
linuxdeploy --appdir "$APPDIR" \
    --exclude-library "libwayland-client.so.0" \
    --exclude-library "libwayland-cursor.so.0" \
    --exclude-library "libwayland-egl.so.1" \
    --output appimage

echo ""
echo "Built: $OUTPUT"
