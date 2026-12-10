# Local package: builds from this checkout.
pkgname=kio-protondrive
pkgver=0.1.0
pkgrel=1
pkgdesc="Browse Proton Drive in Dolphin (protondrive:/) via the proton-drive CLI"
arch=('x86_64')
license=('GPL-2.0-or-later')
depends=('kio' 'qt6-base' 'python' 'libnotify')
makedepends=('cmake' 'extra-cmake-modules')
optdepends=('wl-clipboard: copy public links on Wayland' 'zenity: confirmation dialogs')

# makepkg works in ./src, which is also the source folder here, so build out of tree.
BUILDDIR="${BUILDDIR:-/tmp/makepkg-kio-protondrive}"

build() {
  cmake -S "$startdir" -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_TESTING=OFF
  cmake --build build
}

package() {
  DESTDIR="$pkgdir" cmake --install build
}
