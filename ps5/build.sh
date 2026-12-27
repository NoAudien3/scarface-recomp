#!/bin/bash
# build.sh: recompiles the player's own game and builds it for the PS5, on Linux with clang
#   -g game: default.xbe or an Xbox disc image (.iso)   -o out folder (out/ps5)
#   -t target: ps5 (default) or linux, the headless harness   -c config (config/game.toml)
# env: PS5_PAYLOAD_SDK (https://github.com/ps5-payload-dev/sdk/releases), JOBS (nproc), GENOPT (-O2)
# Needs clang, lld, cmake, ninja and git. The output holds code made from the game: keep it to yourself.
set -eo pipefail
T=ps5
while getopts g:o:t:c: opt; do
    case $opt in
        g) GAME=$OPTARG ;; o) OUT=$OPTARG ;; t) T=$OPTARG ;; c) CFG=$OPTARG ;;
        *) sed -n 2,7p "$0"; exit 2 ;;
    esac
done
[ -f "$GAME" ] || { sed -n 2,7p "$0"; exit 2; }
R=$(dirname "$(dirname "$(realpath "$0")")"); GAME=$(realpath "$GAME"); CFG=$(realpath "${CFG:-$R/config/game.toml}")
OUT=${OUT:-$R/out/$T}; mkdir -p "$OUT"; OUT=$(realpath "$OUT"); JOBS=${JOBS:-$(nproc)}; GENOPT=${GENOPT:--O2}
case $T in
    ps5) [ -x "$PS5_PAYLOAD_SDK/bin/prospero-clang++" ] || { echo "set PS5_PAYLOAD_SDK to the unpacked ps5-payload-sdk"; exit 2; }
         CXX=$PS5_PAYLOAD_SDK/bin/prospero-clang++; ARCH=-march=znver2; export PS5_PAYLOAD_SDK ;;
    linux) CXX=clang++; ARCH=-march=x86-64-v2 ;;
    *) echo "unknown target $T"; exit 2 ;;
esac

# the recompiler and its libraries run here, whatever the target
D=$OUT/../deps; mkdir -p "$D"; D=$(realpath "$D")
[ -d "$D/zydis" ] || git -c advice.detachedHead=false clone -q --depth 1 -b v4.1.1 --recursive https://github.com/zyantific/zydis.git "$D/zydis"
[ -d "$D/tomlplusplus" ] || git -c advice.detachedHead=false clone -q --depth 1 -b v3.4.0 https://github.com/marzer/tomlplusplus.git "$D/tomlplusplus"
if [ ! -f "$D/zb/libZydis.a" ]; then
    cmake -S "$D/zydis" -B "$D/zb" -G Ninja -DCMAKE_BUILD_TYPE=Release -DZYDIS_BUILD_TOOLS=OFF -DZYDIS_BUILD_EXAMPLES=OFF \
        -DZYDIS_BUILD_DOXYGEN=OFF > /dev/null
    ninja -C "$D/zb" > /dev/null
fi
RT=$R/sdk/runtime
if [ -z "$(find "$D/xbe_recomp" -newer "$R/sdk/tools/recomp/main.cpp" 2>/dev/null)" ]; then
    clang++ -std=c++20 -O2 -w -DZYDIS_STATIC_BUILD -DZYCORE_STATIC_BUILD -I"$RT" -I"$R/sdk/tools/recomp" -I"$D/zydis/include" \
        -I"$D/zydis/dependencies/zycore/include" -I"$D/zb" -I"$D/zb/zycore" -I"$D/tomlplusplus/include" \
        "$R"/sdk/tools/recomp/*.cpp "$D/zb/libZydis.a" $(find "$D/zb" -name libZycore.a) -o "$D/xbe_recomp"
fi

XBE=$OUT/default.xbe
if [ "$(head -c 4 "$GAME")" = XBEH ]; then cmp -s "$GAME" "$XBE" || cp "$GAME" "$XBE"
else
    clang++ -std=c++20 -O1 -I"$RT" "$R/ps5/extract_xbe.cpp" "$RT/kernel/disc.cpp" "$RT/core/log.cpp" -o "$D/extract_xbe"
    "$D/extract_xbe" "$GAME" "$XBE.new"
    if cmp -s "$XBE.new" "$XBE"; then rm "$XBE.new"; else mv "$XBE.new" "$XBE"; fi
fi
SHA=$(sha1sum "$XBE" | cut -d' ' -f1)

GEN=$OUT/generated/game
STAMP=$(cat "$XBE" "$CFG" "$D/xbe_recomp" | sha1sum)
if [ "$(cat "$GEN/stamp" 2>/dev/null)" != "$STAMP" ]; then
    echo "recompiling default.xbe ($SHA)"
    rm -rf "$GEN"; "$D/xbe_recomp" "$CFG" "$XBE" "$GEN" --xdk "$R/sdk/xdk"
    echo "$STAMP" > "$GEN/stamp"
fi
echo "extern const char kImageSha1[]; const char kImageSha1[] = \"$SHA\";" > "$GEN/sha.cpp"

BASE="-std=c++20 $ARCH -fno-strict-aliasing -ffp-contract=off"
HOST="$BASE -O2 -g1 -w -I$R/src -I$RT -I$GEN -I$R/sdk/harness -I$R/sdk/harness/compat -I$D/tomlplusplus/include"
HOST="$HOST -DXBE_RAW_VERTICES=0 -DXBE_RENDER_THREAD=0 $HOSTFLAGS"
SRC=$(ls "$RT"/*/*.cpp "$R"/src/*/*.cpp "$R/ps5/kbm_none.cpp" "$GEN/sha.cpp" "$R"/sdk/harness/{app_headless,reference_renderer,null_texturedumper}.cpp |
    grep -Ev '/runtime/app/|/core/input.cpp|/gpu/d3d12.cpp|/gpu/texturedumper.cpp|/audio/xaudio2.cpp|/common/kbm.cpp')
if [ "$T" = ps5 ]; then
    HOST="$HOST -DXBE_HOST_EXE_DIR"
    SRC="$SRC $(ls "$R"/ps5/{main,video,audio,pad,backend}.cpp)"
    LIBS="-lSceVideoOut -lSceAudioOut -lScePad -lSceUserService -lSceSystemService"
else
    SRC="$SRC $(ls "$R"/sdk/harness/{main_test,null_backend,null_audio,pad_script}.cpp)"
    LIBS=-lpthread
fi
# an object is rebuilt when its source, any header or the flags are newer
O=$OUT/obj; mkdir -p "$O"
echo "$CXX $HOST $GENOPT" | cmp -s - "$O/flags" || echo "$CXX $HOST $GENOPT" > "$O/flags"
NEW=$( (echo "$O/flags"; find "$R/sdk" "$R/src" "$R/ps5" "$GEN" -name '*.h') | xargs ls -t | head -1)
GNEW=$(ls -t "$O/flags" "$RT/cpu/x86_ops.h" "$RT/cpu/x86_context.h" "$GEN/x86_recomp_shared.h" | head -1)
export CXX O NEW GNEW HOST GENFLAGS="$BASE $GENOPT -g0 -w -I$RT -I$GEN"
(ls "$GEN"/x86_*.cpp | sed 's/^/g /'; echo "$SRC" | tr ' ' '\n' | grep . | sed 's/^/h /') | xargs -P "$JOBS" -L1 sh -c '
    n=$(basename "$(dirname "$1")")_$(basename "$1" .cpp).o; o=$O/$n
    [ "$0" = g ] && { f=$GENFLAGS; h=$GNEW; } || { f=$HOST; h=$NEW; }
    [ "$o" -nt "$1" ] && [ "$o" -nt "$h" ] && exit 0
    $CXX $f -c "$1" -o "$o.tmp" && mv "$o.tmp" "$o"'
OBJS=$( (ls "$GEN"/x86_*.cpp; echo "$SRC") | tr ' ' '\n' | grep . | while read -r f; do echo "$O/$(basename "$(dirname "$f")")_$(basename "$f" .cpp).o"; done)
EXE=$OUT/scarface; [ "$T" = ps5 ] && EXE=$EXE.elf
$CXX -o "$EXE" $OBJS $LIBS
echo "built $EXE"
