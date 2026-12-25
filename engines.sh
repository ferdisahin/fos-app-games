#!/bin/sh
# The engines, each at the version that was tested: engines.sh OUT [NAME…]. Fetches the sources and builds OUT/engines/*.so.
set -e
out=$(realpath "$1"); shift
mkdir -p "$out/src" "$out/engines" "$out/licences"
engine() { # name address version licence-file library command…
    name=$1 address=$2 version=$3 licence=$4 library=$5; shift 5
    [ -z "$ONLY" ] || case " $ONLY " in *" $name "*) ;; *) return 0;; esac
    if [ ! -d "$out/src/$name" ]; then
        git init -q "$out/src/$name"
        git -C "$out/src/$name" fetch -q --depth 1 "$address" "$version"
        git -C "$out/src/$name" checkout -q FETCH_HEAD
        git -C "$out/src/$name" submodule update -q --init --recursive --depth 1
    fi
    (cd "$out/src/$name" && "$@")
    strip -o "$out/engines/${library##*/}" "$out/src/$name/$library"
    cp "$out/src/$name/$licence" "$out/licences/$name"
}
ONLY="$*"
engine fceumm https://github.com/libretro/libretro-fceumm fb919fb6fa881aaa6279b765d480220579e5c606 Copying fceumm_libretro.so make -f Makefile.libretro platform=unix -j4
engine supafaust https://github.com/libretro/supafaust 642d1d1b6684aa7e306a02a89885f3f5456a5157 COPYING mednafen_supafaust_libretro.so make platform=unix -j4
engine mgba https://github.com/libretro/mgba 0756cfb071bf1031b60777cfa02efa360a015c32 LICENSE build/mgba_libretro.so sh -c 'cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_LIBRETRO=ON -DBUILD_QT=OFF -DBUILD_SDL=OFF -DBUILD_SHARED=OFF -DBUILD_STATIC=OFF && cmake --build build -j4 --target mgba_libretro'
engine gearsystem https://github.com/drhelius/Gearsystem 113f02eb79834a746df4c036dac1b60d92e4c30b LICENSE platforms/libretro/gearsystem_libretro.so make -C platforms/libretro platform=unix -j4
engine clownmdemu https://github.com/Clownacy/clownmdemu-libretro a4e557c73258e890fd94542d88c6249d8d98ed75 LICENCE.txt clownmdemu_libretro.so make platform=unix -j4
engine pcsx_rearmed https://github.com/libretro/pcsx_rearmed e18c57469424764a191275868fa292da5899cb42 COPYING pcsx_rearmed_libretro.so make -f Makefile.libretro platform=unix DYNAREC=ari64 ARCH=aarch64 -j4
engine 2048 https://github.com/libretro/libretro-2048 39333f7b13dc4daea7c151d9c38d22b961246343 COPYING 2048_libretro.so make -f Makefile.libretro platform=unix -j4
engine mrboom https://github.com/Javanaise/mrboom-libretro 92d4edc59cfb2ee184c34bc7ebbe97eb3dbbefd2 LICENSE mrboom_libretro.so make -j4
# Not an engine: the protocol of Moonlight, for the games of a computer at home, see play/.
common=$out/src/moonlight-common-c
if [ ! -d "$common" ]; then
    git init -q "$common"
    git -C "$common" fetch -q --depth 1 https://github.com/moonlight-stream/moonlight-common-c b9260364ceec3cdf41cd617aab11a7a0bdbdbc6c
    git -C "$common" checkout -q FETCH_HEAD
    git -C "$common" submodule update -q --init --recursive --depth 1
fi
cp "$common/LICENSE.txt" "$out/licences/moonlight-common-c"
cp "$common/enet/LICENSE" "$out/licences/enet"
cp "$common/nanors/LICENSE" "$out/licences/nanors"
