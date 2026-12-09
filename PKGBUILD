pkgname=kshare
pkgver=1.1.0
pkgrel=1
url='https://github.com/atasanbratan/kshare-linux'
pkgdesc="Linux sender for the Horion HG-2S (KShare) wireless presentation dongle"
arch=('x86_64')
license=('MIT')
depends=('glibc' 'gpu-screen-recorder' 'ffmpeg' 'libpulse')
source=('kshare.c' '70-kshare.rules' 'kshare.desktop' 'LICENSE')
sha256sums=('SKIP' 'SKIP' 'SKIP' 'SKIP')

build() {
  cc $CFLAGS $LDFLAGS -o kshare kshare.c -lpthread
}

package() {
  install -Dm755 kshare "$pkgdir/usr/bin/kshare"
  install -Dm644 70-kshare.rules "$pkgdir/usr/lib/udev/rules.d/70-kshare.rules"
  install -Dm644 kshare.desktop "$pkgdir/usr/share/applications/kshare.desktop"
  install -Dm644 LICENSE "$pkgdir/usr/share/licenses/$pkgname/LICENSE"
}
