# Maintainer: Daniel Aguilar <dani3lsamir at users dot noreply dot github dot com>
pkgname=dshot-omarchy
pkgver=0.1.0
pkgrel=1
pkgdesc="Lightshot-style screenshot, annotation and OCR for Omarchy (Hyprland), native GTK4 + layer-shell"
arch=('x86_64' 'aarch64')
url="https://github.com/dani3lsamir/dshot-omarchy"
license=('MIT')
depends=('gtk4' 'gtk4-layer-shell' 'json-glib' 'wayland' 'wl-clipboard' 'tesseract' 'tesseract-data-eng' 'tesseract-data-spa' 'hyprland')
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
