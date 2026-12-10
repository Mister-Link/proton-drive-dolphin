# Local package: builds from this checkout.
pkgname=kio-protondrive
pkgver=0.4.0
pkgrel=1
pkgdesc="Browse Proton Drive in Dolphin (protondrive:/) via the proton-drive CLI"
url='https://github.com/Mister-Link/proton-drive-dolphin'
arch=('x86_64')
license=('GPL-2.0-or-later')
depends=('kio' 'kconfig' 'qt6-base' 'python' 'libnotify')
makedepends=('cmake' 'extra-cmake-modules')
optdepends=('wl-clipboard: copy public links on Wayland' 'zenity: confirmation dialogs')

# makepkg's $srcdir is ./src, which is also the source folder here, so build elsewhere.
build() {
  cmake -S "$startdir" -B "$startdir/pkgbuild" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_TESTING=OFF
  cmake --build "$startdir/pkgbuild"
}

package() {
  DESTDIR="$pkgdir" cmake --install "$startdir/pkgbuild"
}
