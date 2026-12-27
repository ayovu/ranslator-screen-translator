#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
repo="$PWD"
arch="$(uname -m)"
dist="${RANSLATOR_DIST_DIR:-$repo/dist/native-linux-$arch}"
[[ ! -L "$dist/Ranslator-$arch.AppImage" ]] || { printf 'Choose another output directory: this path is a verified-release alias.\n' >&2; exit 1; }
appdir="${RANSLATOR_APPDIR:-$repo/build/AppDir}"
target="${CARGO_TARGET_DIR:-$repo/target}"
mkdir -p build/tools "$dist"
# Bundle Qt WebEngine by default when found on the build system so Search area results render
# inside Ranslator. Set RANSLATOR_WEBENGINE=0 for a smaller bundle without Chromium (the panel
# still opens with an Open in browser card).
export RANSLATOR_WEBENGINE="${RANSLATOR_WEBENGINE:-1}"
export RANSLATOR_ULTIMATE="${RANSLATOR_ULTIMATE:-1}"
cargo build --release --locked
file="$repo/build/tools/linuxdeploy-$arch.AppImage"
python3 - "$file" <<'FETCH_TOOL'
import hashlib, json, pathlib, sys, urllib.request
path = pathlib.Path(sys.argv[1])
item = json.loads(pathlib.Path('packaging/portable/tools.json').read_text())[path.name]
if not path.exists():
    with urllib.request.urlopen(item['url'], timeout=180) as response:
        path.write_bytes(response.read())
if hashlib.sha256(path.read_bytes()).hexdigest() != item['sha256']:
    raise SystemExit('linuxdeploy checksum mismatch. Review and update packaging/portable/tools.json before using a newer tool.')
path.chmod(0o755)
FETCH_TOOL
# linuxdeploy keeps files already present; a fresh staging directory prevents stale releases.
rm -rf -- "$appdir"
mkdir -p "$appdir/usr/bin" "$appdir/usr/share/ranslator/tessdata"
cp assets/tessdata/{eng.traineddata,LICENSE} "$appdir/usr/share/ranslator/tessdata/"
mkdir -p "$appdir/usr/share/ranslator/gnome"
cp -R integrations/gnome/ranslator@ranslator.local "$appdir/usr/share/ranslator/gnome/"
install -m755 scripts/install-gnome-integration.sh "$appdir/usr/bin/install-ranslator-gnome-integration"
cp packaging/appimage/AppRun "$appdir/AppRun"
chmod +x "$appdir/AppRun"
export APPIMAGE_EXTRACT_AND_RUN=1
qmake="${QMAKE:-$(command -v qmake6)}"
plugins="$("$qmake" -query QT_INSTALL_PLUGINS)"
# Bundle only the formats and platforms we use; KDE's optional image plugins can
# depend on codecs not installed on the build machine.
plugin_args=()
for category in platforms wayland-decoration-client wayland-graphics-integration-client wayland-shell-integration xcbglintegrations imageformats iconengines platforminputcontexts tls; do
    mkdir -p "$appdir/usr/plugins/$category"
    plugin_args+=(--deploy-deps-only "$appdir/usr/plugins/$category")
done
shopt -s nullglob
for plugin in "$plugins"/platforms/libqwayland*.so "$plugins"/platforms/libqxcb.so "$plugins"/platforms/libqoffscreen.so "$plugins"/wayland-decoration-client/*.so "$plugins"/wayland-graphics-integration-client/*.so "$plugins"/wayland-shell-integration/*.so "$plugins"/xcbglintegrations/*.so "$plugins"/imageformats/libq{jpeg,gif,webp,svg}.so "$plugins"/iconengines/libqsvgicon.so "$plugins"/platforminputcontexts/libcomposeplatforminputcontextplugin.so "$plugins"/tls/*.so; do
    [[ -f "$plugin" ]] || continue
    category="$(basename "$(dirname "$plugin")")"
    cp "$plugin" "$appdir/usr/plugins/$category/"
done
# EGL/GLX/GLdispatch, the OpenGL wrapper and GPU drivers stay on the host (see the stand-in
# for libOpenGL.so.0 below).
"$file" --appdir "$appdir" --executable "$target/release/ranslator" --executable "$(command -v tesseract)" --library "$(pkg-config --variable=libdir harfbuzz)/libharfbuzz.so.0" --library "$(ldconfig -p | awk '$1 == "libgpg-error.so.0" { path=$NF } END { print path }')" --desktop-file "$repo/assets/io.github.ranslator.Ranslator.desktop" --icon-file "$repo/assets/io.github.ranslator.Ranslator.svg" "${plugin_args[@]}"
if [[ -d "$plugins/kf6/kwindowsystem" ]]; then
    mkdir -p "$appdir/usr/plugins/kf6/kwindowsystem"
    cp "$plugins"/kf6/kwindowsystem/*.so "$appdir/usr/plugins/kf6/kwindowsystem/"
    "$file" --appdir "$appdir" --deploy-deps-only "$appdir/usr/plugins/kf6/kwindowsystem"
fi
search_view_module=""
case "$RANSLATOR_WEBENGINE" in
    0 | [Oo][Ff][Ff] | [Nn][Oo] | [Ff][Aa][Ll][Ss][Ee]) ;;
    *)
        search_view_module="$(find "$target/release/build" -path '*/out/lib/ranslator_search_view.so' -printf '%T@ %p\n' 2>/dev/null | sort -nr | head -n1 | cut -d' ' -f2- || true)"
        ;;
esac
if [[ -n "$search_view_module" && -f "$search_view_module" ]]; then
    qt_libexec="$("$qmake" -query QT_INSTALL_LIBEXECS)"
    qt_data="$("$qmake" -query QT_INSTALL_DATA)"
    qt_translations="$("$qmake" -query QT_INSTALL_TRANSLATIONS)"
    webengine_proc=""
    for candidate in "$qt_libexec/QtWebEngineProcess" "$qt_libexec/libexec/QtWebEngineProcess"; do
        if [[ -x "$candidate" ]]; then
            webengine_proc="$candidate"
            break
        fi
    done
    [[ -n "$webengine_proc" ]] || { printf 'QtWebEngineProcess not found under %s\n' "$qt_libexec" >&2; exit 1; }
    install -Dm755 "$webengine_proc" "$appdir/usr/libexec/QtWebEngineProcess"
    mkdir -p "$appdir/usr/share/qt6/resources" "$appdir/usr/share/qt6/translations/qtwebengine_locales"
    if [[ -d "$qt_data/resources" ]]; then
        cp -a "$qt_data/resources/." "$appdir/usr/share/qt6/resources/"
    fi
    if [[ -d "$qt_translations/qtwebengine_locales" ]]; then
        cp -a "$qt_translations/qtwebengine_locales/." "$appdir/usr/share/qt6/translations/qtwebengine_locales/"
    fi
    # ranslator_search_view.so is embedded in ranslator via memfd_create, so linuxdeploy cannot
    # discover Qt6WebEngine* from ranslator alone. Deploy its dependencies plus QtWebEngineProcess.
    mkdir -p "$appdir/usr/lib"
    cp "$search_view_module" "$appdir/usr/lib/.ranslator_search_view.so"
    "$file" --appdir "$appdir" --deploy-deps-only "$appdir/usr/lib/.ranslator_search_view.so" --deploy-deps-only "$appdir/usr/libexec/QtWebEngineProcess"
    rm -f "$appdir/usr/lib/.ranslator_search_view.so"
    if [[ -f "$appdir/usr/lib/libnss3.so" ]]; then
        nss_path="$(ldconfig -p | awk '$1 == "libnss3.so" { path=$NF } END { print path }')"
        nss_dir="$(dirname "${nss_path:-/usr/lib/libnss3.so}")"
        # NSS opens its crypto modules beside libnss3, or from nss/ there (Debian and Ubuntu), and
        # Chromium stops the whole process when it cannot. The host's own modules are newer than
        # the bundled libnssutil3 and fail to load, so the bundle carries them in the same places.
        for nss_lib in libsoftokn3.so libfreeblpriv3.so libfreebl3.so libnssdbm3.so; do
            if [[ -f "$nss_dir/$nss_lib" && ! -f "$appdir/usr/lib/$nss_lib" ]]; then
                "$file" --appdir "$appdir" --library "$nss_dir/$nss_lib"
            fi
            if [[ -f "$nss_dir/nss/$nss_lib" ]]; then
                install -Dm644 "$(readlink -f "$nss_dir/nss/$nss_lib")" "$appdir/usr/lib/nss/$nss_lib"
            fi
            # Integrity checksums, read in FIPS mode.
            for dir in "$nss_dir" "$nss_dir/nss"; do
                checksum="$dir/${nss_lib%.so}.chk"
                target_dir="$appdir/usr/lib${dir#"$nss_dir"}"
                if [[ -f "$checksum" && -f "$target_dir/$nss_lib" ]]; then
                    install -m644 "$checksum" "$target_dir/"
                fi
            done
        done
        if [[ ! -f "$appdir/usr/lib/libsoftokn3.so" && ! -f "$appdir/usr/lib/nss/libsoftokn3.so" ]]; then
            printf 'NSS libsoftokn3.so not found beside %s\n' "$nss_path" >&2
            exit 1
        fi
    fi
fi
# Qt links libOpenGL.so.0, the GLVND OpenGL wrapper. It has to come from the host's GLVND: the
# build system's copy breaks against a newer host libGLdispatch (Qt reads no GL strings and a
# web view freezes or crashes its window). AppRun uses the host's; where it is not installed
# (Ubuntu's libopengl0, Fedora's libglvnd-opengl), this stand-in forwards to the host's libGL.so.1,
# which exports every GL function Qt calls directly.
rm -f "$appdir/usr/lib/libOpenGL.so.0"
mkdir -p "$appdir/usr/lib/opengl"
printf '' | "${CC:-cc}" -x c -shared -fPIC -o "$appdir/usr/lib/opengl/libOpenGL.so.0" \
    -Wl,-soname,libOpenGL.so.0 -Wl,--no-as-needed -l:libGL.so.1 -
RANSLATOR_APPDIR="$appdir" python3 scripts/collect-licenses.py
python3 scripts/verify-portability.py --appdir "$appdir" ${RANSLATOR_GLIBC_MAX:+--max-glibc "$RANSLATOR_GLIBC_MAX"}
install -Dm644 assets/io.github.ranslator.Ranslator.metainfo.xml "$appdir/usr/share/metainfo/io.github.ranslator.Ranslator.metainfo.xml"
# Keep our launcher, including the Tesseract data path.
cp packaging/appimage/AppRun "$appdir/AppRun"
export OUTPUT="$dist/Ranslator-$arch.AppImage"
"$file" --appdir "$appdir" --output appimage

# A regular archive is useful on systems whose security policy disables FUSE.
tar -C "$appdir" -czf "$dist/Ranslator-linux-$arch.tar.gz" .
