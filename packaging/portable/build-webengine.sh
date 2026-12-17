#!/usr/bin/env bash
# Qt WebEngine (Chromium) for the Search area results panel, compiled against this container's
# glibc 2.35 in an image layer of its own. Official Qt WebEngine binaries need glibc 2.39, so it
# is built here once per version (about two hours); later releases reuse the cached layer.
# WebEngine needs Qt Quick and QML (qtdeclarative, which needs qtshadertools) to build, so they
# come first. Node.js is a build tool for Chromium's code generators and is not installed.
set -euo pipefail
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
fetch() {
    python3 - "$1" "$2" <<'PY'
import hashlib, json, pathlib, sys, urllib.request
name, out = sys.argv[1], pathlib.Path(sys.argv[2])
item = next(i for i in json.loads(pathlib.Path('/tmp/portable/webengine.json').read_text())
            if i['name'] == name)
for url in item['urls']:
    try:
        digest = hashlib.sha256()
        with urllib.request.urlopen(url, timeout=180) as response, out.open('wb') as file:
            while chunk := response.read(1 << 20):
                digest.update(chunk)
                file.write(chunk)
    except OSError as error:
        print(f'{name}: {url}: {error}', file=sys.stderr)
        continue
    if digest.hexdigest() == item['sha256']:
        sys.exit(0)
    print(f'{name}: {url} does not match the pinned checksum', file=sys.stderr)
sys.exit(f'{name}: no download matched the pinned checksum')
PY
}
# Chromium compiles take about 1.5 GB each and its links far more: one job per 2.5 GB of memory.
memory_jobs=$(( $(awk '/MemAvailable/ { print int($2 / 2621440) }' /proc/meminfo) ))
jobs="${RANSLATOR_WEBENGINE_JOBS:-$(( memory_jobs < $(nproc) ? memory_jobs : $(nproc) ))}"
(( jobs >= 2 )) || jobs=2
notices=/opt/ranslator/share/licenses/ranslator-dependencies

fetch node "$work/node.tar.xz"
mkdir -p "$work/node"
tar xJf "$work/node.tar.xz" --strip-components=1 -C "$work/node"
export PATH="$work/node/bin:$PATH"
node --version

# Qt Quick needs the shader baker (qsb) from qtshadertools; WebEngine needs Qt Quick and QML.
for module in qtshadertools qtdeclarative; do
    fetch "$module" "$work/$module.tar.gz"
    mkdir -p "$work/$module"
    tar xzf "$work/$module.tar.gz" --strip-components=1 -C "$work/$module"
    cmake -S "$work/$module" -B "$work/$module-build" -GNinja \
        -DCMAKE_INSTALL_PREFIX=/opt/ranslator -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_BUILD_TYPE=Release \
        -DQT_BUILD_TESTS=OFF -DQT_BUILD_EXAMPLES=OFF
    cmake --build "$work/$module-build" --parallel "$jobs"
    cmake --install "$work/$module-build"
    mkdir -p "$notices/$module"
    cp -a "$work/$module/LICENSES" "$notices/$module/"
    rm -rf "$work/$module" "$work/$module-build" "$work/$module.tar.gz"
done
test -f /opt/ranslator/lib/cmake/Qt6Quick/Qt6QuickConfig.cmake

fetch qtwebengine "$work/qtwebengine.tar.xz"
mkdir -p "$work/qtwebengine"
tar xJf "$work/qtwebengine.tar.xz" --strip-components=1 -C "$work/qtwebengine"
rm "$work/qtwebengine.tar.xz"
# Only the widgets view that shows search engines' pages: no PDF, printing, WebRTC, spelling,
# location, Qt Quick view, WebChannel bridge, WebDriver or patented codecs. Chromium's own copies
# of image, font and compression libraries are used instead of Ubuntu 22.04's older ones.
system_off=()
for library in re2 icu libwebp libopenjpeg2 opus snappy minizip libxml lcms2 libpng libtiff \
    libjpeg harfbuzz freetype openh264 pulseaudio; do
    system_off+=("-DFEATURE_webengine_system_$library=OFF")
done
NINJAFLAGS="-j$jobs" cmake -S "$work/qtwebengine" -B "$work/qtwebengine-build" -GNinja \
    -DCMAKE_INSTALL_PREFIX=/opt/ranslator -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_BUILD_TYPE=Release \
    -DQT_BUILD_TESTS=OFF -DQT_BUILD_EXAMPLES=OFF \
    -DFEATURE_qtpdf_build=OFF -DFEATURE_qtwebengine_quick_build=OFF \
    -DFEATURE_qtwebengine_widgets_build=ON \
    -DFEATURE_webengine_printing_and_pdf=OFF -DFEATURE_webengine_pepper_plugins=OFF \
    -DFEATURE_webengine_webrtc=OFF -DFEATURE_webengine_spellchecker=OFF \
    -DFEATURE_webengine_geolocation=OFF -DFEATURE_webengine_webchannel=OFF \
    -DFEATURE_webengine_kerberos=OFF -DFEATURE_webengine_proprietary_codecs=OFF \
    -DFEATURE_webengine_extensions=OFF -DFEATURE_webengine_vaapi=OFF \
    -DFEATURE_webenginedriver=OFF -DFEATURE_webengine_full_debug_info=OFF \
    -DFEATURE_webengine_system_alsa=ON "${system_off[@]}"
NINJAFLAGS="-j$jobs" cmake --build "$work/qtwebengine-build" --parallel "$jobs"
cmake --install "$work/qtwebengine-build"
test -x /opt/ranslator/libexec/QtWebEngineProcess
# Chromium's third-party notices travel with the bundle (collect-licenses.py copies this tree).
mkdir -p "$notices/qtwebengine"
cp -a "$work/qtwebengine/LICENSES" "$notices/qtwebengine/"
(cd "$work/qtwebengine/src/3rdparty" && find . -type f \
    \( -iname 'LICENSE*' -o -iname 'COPYING*' -o -iname 'NOTICE*' \) \
    -not -path '*/test*' -print0 | cpio --quiet -0 -pdm "$notices/qtwebengine/3rdparty")
cp /tmp/portable/webengine.json "$notices/qtwebengine/"
du -sh "$notices/qtwebengine"
