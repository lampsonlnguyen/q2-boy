#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
: "${SYSROOT:?Q2 firmware sysroot required}"
: "${CXX_HEADERS:?MIPS GCC 10 headers required}"
export SYSROOT CXX_HEADERS
fetch_core() {
    local name=$1 url=$2 revision=$3
    mkdir -p "deps/$name"
    git -C "deps/$name" init -q
    git -C "deps/$name" fetch --depth 1 "$url" "$revision"
    git -C "deps/$name" checkout --detach FETCH_HEAD
    git -C "deps/$name" apply "$PWD/patches/$name-q2.patch"
}
fetch_core gpsp https://github.com/libretro/gpsp.git 5819380c2ffb0900219d700a382ee68c464ebb99
fetch_core gambatte https://github.com/libretro/gambatte-libretro.git 77f2567d718b8973d02caa2daa8dce4953faf811
fetch_core fceumm https://github.com/libretro/libretro-fceumm.git 77468e568d9fe9c48d684ca911f1a3fe7259fdf7
fetch_core snes9x2005 https://github.com/libretro/snes9x2005.git a79dfe9047e7fec58808aefe48ad2bf499c7af11
export GPSP="$PWD/deps/gpsp" GAMBATTE="$PWD/deps/gambatte" FCEUMM="$PWD/deps/fceumm" SNES9X2005="$PWD/deps/snes9x2005"
Q2_CC="clang --target=mipsel-linux-gnu --sysroot=$SYSROOT -isystem $SYSROOT/usr/include/mipsel-linux-gnu -mabi=32 -mfp64 -mnan=2008 -mabs=2008"
make -C "$GPSP" -j4 platform=mips32 STATIC_LINKING=1 TARGET=gpsp.a CC="$Q2_CC" CXX="$Q2_CC" AR=llvm-ar FRONTEND_SUPPORTS_RGB565=1
mkdir -p dist
# Unstripped player and cores for tools/symbolize-crash.py; the card gets stripped copies.
export SYMBOLS_DIR="$PWD/build/symbols"
rm -rf "$SYMBOLS_DIR"
cp -a package/Copy-to-SD/. dist/
sh src/build.sh dist/.boy/q2-boy
# Each console's cartridge-insert scene (tools/make-slot-scene.py), beside the player.
cp art/slot-*.q2s dist/.boy/
# The languages Q2 Pod can be set to (tools/langpack.py).
python3 tools/langpack.py check
mkdir -p dist/.boy/lang
cp lang/*.q2l dist/.boy/lang/
sh src/build-gambatte.sh dist/.boy/gambatte_libretro.so
sh src/build-home-cores.sh dist/.boy
sh src/build-itch.sh dist/.boy/q2-boy-itch
cp /etc/ssl/certs/ca-certificates.crt dist/.boy/itch-ca.pem
mkdir -p dist/.boy/licenses
cp COPYING dist/.boy/licenses/Pocket-Boy-COPYING
cp src/FONT-LICENSE dist/.boy/licenses/FONT-LICENSE
cp fonts/OFL-Exo2.txt dist/.boy/licenses/Exo2-OFL.txt
cp "$(go env GOROOT)/LICENSE" dist/.boy/licenses/Go-LICENSE
cp src/itch-helper/NextUI-Itchio-Pak-LICENSE dist/.boy/licenses/
cp src/itch-helper/vendor/github.com/skip2/go-qrcode/LICENSE dist/.boy/licenses/go-qrcode-LICENSE
cp src/itch-helper/vendor/golang.org/x/image/LICENSE dist/.boy/licenses/x-image-LICENSE
cp src/itch-helper/vendor/golang.org/x/net/LICENSE dist/.boy/licenses/x-net-LICENSE
# Include exact patched core source and frontend in a separate corresponding-source archive.
mkdir -p build/source
git archive HEAD | tar -x -C build/source
for core in gpsp gambatte fceumm snes9x2005; do
    mkdir -p "build/source/deps/$core"
    tar -C "deps/$core" --exclude=.git -cf - . | tar -xf - -C "build/source/deps/$core"
    git -C "deps/$core" rev-parse HEAD > "build/source/deps/$core/UPSTREAM_COMMIT"
done
tar -czf dist/q2-boy-source.tar.gz -C build/source .
cp VERSION "$SYMBOLS_DIR/"
tar -czf dist/q2-boy-symbols.tar.gz -C build symbols
(cd dist && zip -qr q2-boy.zip .boy)
