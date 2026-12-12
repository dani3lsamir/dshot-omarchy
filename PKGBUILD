# Maintainer: Daniel Aguilar <dani3lsamir at users dot noreply dot github dot com>
pkgname=dshot-omarchy
pkgver=0.2.1
pkgrel=1
pkgdesc="Lightshot-style screenshot, annotation and OCR for Omarchy (Hyprland), native, no toolkit (Wayland + cairo)"
arch=('x86_64' 'aarch64')
url="https://github.com/dani3lsamir/dshot-omarchy"
license=('MIT')
depends=('wayland' 'cairo' 'pango' 'glib2' 'json-glib' 'libxkbcommon' 'wl-clipboard' 'tesseract' 'tesseract-data-eng' 'tesseract-data-spa' 'hyprland')
makedepends=('meson' 'wayland-protocols' 'git')
optdepends=('grim: fallback capture when the compositor lacks ext-image-copy-capture')
source=("git+$url.git#tag=v$pkgver")
sha256sums=('SKIP')

build() {
  arch-meson "$pkgname" build
  meson compile -C build
}

check() {
  meson test -C build --print-errorlogs
}

package() {
  meson install -C build --destdir "$pkgdir"
}
