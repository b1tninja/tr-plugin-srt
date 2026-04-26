# Maintainer: you <you@example.com>

pkgname=tr-plugin-srt
pkgver=0.1.0
pkgrel=1
pkgdesc="Trunk Recorder plugin: Whisper SRT transcription + subtitle upload"
arch=('x86_64')
url="https://github.com/jcapella/tr-plugin-srt"
license=('MIT')

# Build deps:
# - boost provides headers (boost/dll/alias.hpp)
# - boost-libs provides runtime Boost shared libs (safe to include)
# - gnuradio: required on Arch for the same environment trunk-recorder uses when resolving TRUNK_RECORDER_DIR
makedepends=('cmake' 'ninja' 'gcc' 'boost' 'boost-libs' 'curl' 'gnuradio')

# Runtime deps (plugin is a shared object loaded by trunk-recorder)
depends=('boost-libs' 'curl')

# Local build (no tarball sources). Run `makepkg -f` from this repo root.
source=()
sha256sums=()

prepare() {
  # Copy the working tree into $srcdir to keep makepkg builds reproducible.
  #
  # NOTE: On Arch, $srcdir defaults to "$startdir/src". If this PKGBUILD is run
  # from the repo root, a naive `cp -a "$startdir" "$srcdir/$pkgname"` would try
  # to copy the directory into itself and fail. Use a tar-pipe copy while
  # excluding makepkg output dirs.
  rm -rf "${srcdir:?}/${pkgname}"
  mkdir -p "${srcdir:?}/${pkgname}"

  bsdtar -c -f - \
    --exclude='./pkg' \
    --exclude='./build' \
    --exclude='./*.pkg.tar.*' \
    --exclude='./*.src.tar.*' \
    --exclude='./.git' \
    -C "${startdir}" . \
  | bsdtar -x -f - -C "${srcdir}/${pkgname}"
}

build() {
  cd "${srcdir}/${pkgname}"

  # Ensure we don't reuse a copied build dir / stale cache
  rm -rf build

  _tr_dir="${TRUNK_RECORDER_DIR:-${startdir}/../trunk-recorder/src/trunk-recorder-5.2.1/}"
  if [[ ! -f "${_tr_dir}/trunk-recorder/plugin_manager/plugin_api.h" && ! -f "${_tr_dir}/trunk-recorder/trunk-recorder/plugin_manager/plugin_api.h" ]]; then
    echo "ERROR: trunk-recorder headers not found."
    echo "Set TRUNK_RECORDER_DIR to your trunk-recorder checkout (repo root)."
    echo "Tried: ${_tr_dir}"
    return 1
  fi

  cmake -S . -B build -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DTRUNK_RECORDER_DIR="${_tr_dir}"

  cmake --build build
}

package() {
  cd "${srcdir}/${pkgname}"

  # Trunk Recorder loads plugins from lib/trunk-recorder
  install -d "${pkgdir}/usr/lib/trunk-recorder"

  # CMake MODULE output: build/srt_plugin/libtr_plugin_srt.so (target srt_plugin, OUTPUT_NAME tr_plugin_srt)
  install -Dm755 build/srt_plugin/libtr_plugin_srt.so \
    "${pkgdir}/usr/lib/trunk-recorder/libtr_plugin_srt.so"

  # Optional: ship example config and docs
  install -d "${pkgdir}/usr/share/${pkgname}"
  install -Dm644 README.md "${pkgdir}/usr/share/${pkgname}/README.md"
  install -Dm644 config.json "${pkgdir}/usr/share/${pkgname}/config.json"
}
