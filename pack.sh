#!/usr/bin/env bash
# ============================================================
# qllama packaging script: build -> deploy dependencies -> fix paths -> sign -> DMG
#
# Usage:
#   ./pack.sh               # incremental build + package + launch verification (a window appears briefly)
#   ./pack.sh --no-build    # skip the build and package the existing build/qllama.app
#   ./pack.sh --no-verify   # skip the launch verification of the deployed app
#
# Output: dist/qllama-<version>-<arch>.dmg (drag qllama.app into Applications)
#
# Pitfall notes (the fix-up steps below rely on these facts; do not delete):
#   1. Homebrew macdeployqt does not generate qt.conf, so the deployed app cannot find
#      the bundled plugins.
#   2. macdeployqt misses the SVG rendering chain (QtSvg.framework + libqsvg.dylib),
#      which makes every button icon disappear.
#   3. macdeployqt pulls in unrelated QML frameworks and the Qt virtual keyboard plugin
#      (a pure Widgets app does not need them).
#   4. install_name_tool invalidates the signature; an ad-hoc re-sign is mandatory on arm64.
# ============================================================
set -euo pipefail
cd "$(dirname "$0")"

APP_DIR=dist/qllama.app
NO_BUILD=0
NO_VERIFY=0
for arg in "$@"; do
    case "$arg" in
        --no-build)  NO_BUILD=1 ;;
        --no-verify) NO_VERIFY=1 ;;
        *) echo "Unknown argument: $arg"; exit 2 ;;
    esac
done

MACDEPLOYQT=/opt/homebrew/opt/qt/bin/macdeployqt
QTSVG_FW=/opt/homebrew/opt/qtsvg/lib/QtSvg.framework
QT_PLUGINS=/opt/homebrew/opt/qt/share/qt/plugins

# ---------- Helper functions ----------
# Rewrite absolute Homebrew qtbase framework dependencies of a binary to
# @rpath or @executable_path.
fix_qt_framework_deps() { # $1=binary  $2=rpath|exec
    local dep name repl
    while IFS= read -r dep; do
        name=$(basename "$dep")
        if [ "$2" = exec ]; then
            repl="@executable_path/../Frameworks/$name.framework/Versions/A/$name"
        else
            repl="@rpath/$name.framework/Versions/A/$name"
        fi
        install_name_tool -change "$dep" "$repl" "$1" 2>/dev/null  # "will invalidate signature" warnings are expected; re-sign later
    done < <(otool -L "$1" | awk '/\/opt\/homebrew\/opt\/qtbase\/lib\/.*\.framework/{print $1}')
}

# Remove all machine-specific absolute rpaths (/Users, /opt/homebrew) from a binary,
# optionally ensuring that a given rpath exists.
clean_machine_rpaths() { # $1=binary  [$2=rpath to ensure]
    local rp
    while IFS= read -r rp; do
        case "$rp" in
            /Users/*|/opt/homebrew/*) install_name_tool -delete_rpath "$rp" "$1" 2>/dev/null || true ;;
        esac
    done < <(otool -l "$1" | awk '/^ *path /{print $2}')
    if [ -n "${2:-}" ] && ! otool -l "$1" | grep -qF "path $2 "; then
        install_name_tool -add_rpath "$2" "$1" 2>/dev/null
    fi
}

# ---------- 0. Dependency checks ----------
[ -x "$MACDEPLOYQT" ] || { echo "✗ Missing macdeployqt: $MACDEPLOYQT"; exit 1; }
[ -d "$QTSVG_FW" ] || { echo "✗ Missing QtSvg.framework (brew install qtsvg)"; exit 1; }
[ -f "$QT_PLUGINS/imageformats/libqsvg.dylib" ] || { echo "✗ Missing libqsvg.dylib plugin"; exit 1; }

# ---------- 1. Build ----------
if [ $NO_BUILD -eq 0 ]; then
    echo "== Build =="
    if [ ! -f build/CMakeCache.txt ]; then
        CMAKE_ARGS=(-S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release)
        # Allow CI or other machines to point at llama.cpp (CMakeLists probes a default otherwise)
        if [ -n "${LLAMA_CPP_DIR:-}" ]; then
            CMAKE_ARGS+=("-DLLAMA_CPP_DIR=${LLAMA_CPP_DIR}")
        fi
        cmake "${CMAKE_ARGS[@]}"
    fi
    cmake --build build
fi
[ -d build/qllama.app ] || { echo "✗ build/qllama.app not found; build the project first"; exit 1; }

# ---------- 2. Copy and deploy Qt dependencies ----------
echo "== Deploy Qt dependencies (macdeployqt) =="
mkdir -p dist
rm -rf "$APP_DIR"
cp -R build/qllama.app "$APP_DIR"
"$MACDEPLOYQT" "$APP_DIR" >/dev/null 2>&1 || true  # warnings about QtVirtualKeyboard etc. are harmless

CONTENTS="$APP_DIR/Contents"

# ---------- 3. Slim down: drop unused QML frameworks and virtual keyboard plugins ----------
echo "== Slim bundle =="
for fw in QtQml QtQmlMeta QtQmlModels QtQmlWorkerScript QtQuick; do
    rm -rf "$CONTENTS/Frameworks/$fw.framework"
done
rm -f "$CONTENTS/PlugIns/platforminputcontexts/libqtvirtualkeyboardplugin.dylib"
rmdir "$CONTENTS/PlugIns/platforminputcontexts" 2>/dev/null || true

# ---------- 4. Complete the SVG rendering chain (button icons depend on it; macdeployqt misses it) ----------
echo "== Complete SVG rendering chain =="
mkdir -p "$CONTENTS/Frameworks" "$CONTENTS/PlugIns/imageformats" "$CONTENTS/Resources"
cp -R "$QTSVG_FW" "$CONTENTS/Frameworks/"
cp "$QT_PLUGINS/imageformats/libqsvg.dylib" "$CONTENTS/PlugIns/imageformats/"

# Rewrite absolute framework IDs to @rpath (for example QtDBus)
for fwbin in "$CONTENTS"/Frameworks/*.framework/Versions/A/*; do
    [ -f "$fwbin" ] || continue
    id=$(otool -D "$fwbin" 2>/dev/null | tail -1)
    case "$id" in
        /opt/homebrew/*)
            name=$(basename "$fwbin")
            install_name_tool -id "@rpath/$name.framework/Versions/A/$name" "$fwbin" 2>/dev/null ;;
    esac
done
# Rewrite absolute Qt dependencies of framework binaries and plugins
while IFS= read -r fwbin; do fix_qt_framework_deps "$fwbin" rpath; done \
    < <(find "$CONTENTS/Frameworks" -path '*/Versions/A/*' -type f ! -name '*.prl' ! -name '*.plist' ! -name '*.json')
while IFS= read -r p; do fix_qt_framework_deps "$p" exec; done \
    < <(find "$CONTENTS/PlugIns" -name '*.dylib')

# ---------- 5. Remove machine-specific paths ----------
echo "== Remove machine-specific paths =="
clean_machine_rpaths "$CONTENTS/MacOS/qllama" "@executable_path/../Frameworks"
while IFS= read -r dylib; do clean_machine_rpaths "$dylib" "@loader_path"; done \
    < <(find "$CONTENTS/Frameworks" -maxdepth 1 -name '*.dylib')
while IFS= read -r fwbin; do clean_machine_rpaths "$fwbin"; done \
    < <(find "$CONTENTS/Frameworks" -path '*/Versions/A/*' -type f ! -name '*.prl' ! -name '*.plist' ! -name '*.json')

# ---------- 6. Generate qt.conf (points at the bundled plugin directory) ----------
printf '[Paths]\nPlugins = PlugIns\n' > "$CONTENTS/Resources/qt.conf"

# ---------- 7. Full scan: no machine-specific absolute paths may remain ----------
echo "== Scan for leftover machine paths =="
RESIDUAL=0
while IFS= read -r bin; do
    if { otool -L "$bin" 2>/dev/null; otool -l "$bin" 2>/dev/null | grep -A1 LC_RPATH; } \
            | grep -qE '/opt/homebrew|/Users/'; then
        echo "✗ Leftover machine path: $bin"
        RESIDUAL=1
    fi
done < <(find "$CONTENTS" -type f \( -name '*.dylib' -o -name 'qllama' -o -path '*/Versions/*/*' \) \
    ! -name '*.prl' ! -name '*.plist' ! -name '*.json' ! -name '*.qmltypes')
[ $RESIDUAL -eq 0 ] || { echo "✗ Machine-specific absolute paths remain; aborting"; exit 1; }
echo "✅ No leftovers"

# ---------- 8. Sign ----------
echo "== Sign =="
find "$CONTENTS/Frameworks" -maxdepth 1 -name '*.dylib' -exec codesign --force --sign - {} \; 2>/dev/null || true
find "$CONTENTS/PlugIns" -name '*.dylib' -exec codesign --force --sign - {} \; 2>/dev/null || true
find "$CONTENTS/Frameworks" -maxdepth 1 -name '*.framework' -type d -exec codesign --force --sign - {} \; 2>/dev/null || true
codesign --force --sign - "$APP_DIR"
codesign --verify --deep --strict "$APP_DIR"
echo "✅ Signature verified"

# ---------- 9. Launch verification: start the deployed app and confirm the SVG plugin loads from the bundle ----------
if [ $NO_VERIFY -eq 0 ]; then
    echo "== Launch verification (a window appears briefly) =="
    QT_DEBUG_PLUGINS=1 "$CONTENTS/MacOS/qllama" >/tmp/qllama_pack_verify.log 2>&1 &
    VPID=$!
    sleep 5
    if kill -0 $VPID 2>/dev/null; then
        echo "✅ Deployed app started successfully (no crash within 5 seconds)"
        kill $VPID
        wait $VPID 2>/dev/null || true  # swallow the "Terminated" noise
    else
        echo "✗ Deployed app failed to start; log: /tmp/qllama_pack_verify.log"
        exit 1
    fi
    grep -q 'qsvgicon.*loaded library' /tmp/qllama_pack_verify.log \
        && echo "✅ SVG icon plugin loaded" \
        || echo "⚠️ SVG plugin load not detected; verify button icons manually"
fi

# ---------- 10. Build DMG ----------
echo "== Build DMG =="
VERSION=$(grep -m1 'project(qllama VERSION' CMakeLists.txt | sed -E 's/.*VERSION ([0-9.]+).*/\1/' || echo 0.1.0)
ARCH=$(uname -m)
DMG="dist/qllama-${VERSION}-${ARCH}.dmg"
STAGE=dist/dmg
rm -rf "$STAGE"
mkdir -p "$STAGE"
cp -R "$APP_DIR" "$STAGE/"
ln -s /Applications "$STAGE/Applications"
hdiutil create -volname qllama -srcfolder "$STAGE" -ov -format UDZO "$DMG" 2>/dev/null
rm -rf "$STAGE"

echo ""
echo "✅ Packaging complete: $DMG"
ls -lh "$DMG"
echo "Install: double-click to mount, then drag qllama.app into Applications"
