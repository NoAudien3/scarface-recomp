#!/bin/bash
# build.sh: recompiles the player's own game and builds it for the PS5, on Linux with clang
#   -g game: default.xbe or an Xbox disc image (.iso)   -o out folder (out/ps5)
#   -t target: ps5 (default), a payload; title, an installed title with the GPU renderer; check, a title that tries out
#      a console and needs no game; or linux, the headless harness
#   -c config (config/game.toml)   -r renderer for linux: cpu (default) or vulkan
# env: PS5_PAYLOAD_SDK (https://github.com/ps5-payload-dev/sdk/releases) for ps5, PS5_VULKAN (driver.sh) for title,
#   JOBS (nproc), GENOPT (-O2)
# Needs clang, lld, cmake, ninja and git. The output holds code made from the game: keep it to yourself.
set -eo pipefail
T=ps5; GPU=cpu
while getopts g:o:t:c:r: opt; do
    case $opt in
        g) GAME=$OPTARG ;; o) OUT=$OPTARG ;; t) T=$OPTARG ;; c) CFG=$OPTARG ;; r) GPU=$OPTARG ;;
        *) sed -n 2,10p "$0"; exit 2 ;;
    esac
done
MAIN=main
# a title without the game, to try a console with: its image is made up
if [ "$T" = check ]; then
    H=$(dirname "$(realpath "$0")"); T=title; MAIN=tests/check; OUT=${OUT:-$H/../out/check}; mkdir -p "$OUT"; GAME=$OUT/check.xbe
    python3 "$H/tests/mkxbe.py" "$H/../config/game.toml" "$H/../src/game" "$GAME"
fi
[ -f "$GAME" ] || { sed -n 2,10p "$0"; exit 2; }
R=$(dirname "$(dirname "$(realpath "$0")")"); GAME=$(realpath "$GAME"); CFG=$(realpath "${CFG:-$R/config/game.toml}")
OUT=${OUT:-$R/out/$T}; mkdir -p "$OUT"; OUT=$(realpath "$OUT"); JOBS=${JOBS:-$(nproc)}; GENOPT=${GENOPT:--O2}
case $T in
    ps5) [ -x "$PS5_PAYLOAD_SDK/bin/prospero-clang++" ] || { echo "set PS5_PAYLOAD_SDK to the unpacked ps5-payload-sdk"; exit 2; }
         CXX=$PS5_PAYLOAD_SDK/bin/prospero-clang++; ARCH=-march=znver2; export PS5_PAYLOAD_SDK ;;
    title) GPU=vulkan
         [ -f "$PS5_VULKAN/runtime/libc.prx" ] || { echo "set PS5_VULKAN to the PS5_Vulkan folder that ps5/driver.sh built"; exit 2; }
         export PS5_VULKAN=$(realpath "$PS5_VULKAN"); export PS5_PAYLOAD_SDK=$PS5_VULKAN/.deps/native/ps5-payload-sdk
         CXX=$PS5_PAYLOAD_SDK/bin/prospero-clang++; ARCH=-march=znver2 ;;
    linux) CXX=clang++; ARCH=-march=x86-64-v2 ;;
    *) echo "unknown target $T"; exit 2 ;;
esac
case $GPU in
    cpu) ;;
    vulkan) [ "$T" != ps5 ] || { echo "the GPU renderer needs -t title: the PS5's Vulkan driver runs in installed titles"; exit 2; } ;;
    *) echo "unknown renderer $GPU"; exit 2 ;;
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
if [ "$GPU" = vulkan ]; then
    get() { [ -d "$D/$1" ] || git -c advice.detachedHead=false clone -q --depth 1 -b "$2" "https://github.com/$3.git" "$D/$1"; }
    get glslang 15.1.0 KhronosGroup/glslang
    get vma v3.2.1 GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator
    get vulkan-headers v1.4.309 KhronosGroup/Vulkan-Headers
    G=$D/glslang-$T
    if [ ! -f "$G/done" ]; then
        TOOLS="-DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang"
        [ "$T" = title ] && TOOLS=-DCMAKE_TOOLCHAIN_FILE=$PS5_PAYLOAD_SDK/toolchain/prospero.cmake
        cmake -S "$D/glslang" -B "$G" -G Ninja $TOOLS -DCMAKE_BUILD_TYPE=Release -DENABLE_OPT=OFF -DENABLE_HLSL=ON \
            -DGLSLANG_TESTS=OFF -DENABLE_GLSLANG_BINARIES=OFF > /dev/null
        ninja -C "$G" -j "$JOBS" > /dev/null
        touch "$G/done"
    fi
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
CODE=$XBE
if [ "$T" = title ]; then CODE=$OUT/code.xbe; python3 "$R/ps5/speed.py" "$XBE" "$CODE" "$OUT/speed_info.txt"; fi
STAMP=$(cat "$CODE" "$CFG" "$D/xbe_recomp" | sha1sum)
if [ "$(cat "$GEN/stamp" 2>/dev/null)" != "$STAMP" ]; then
    echo "recompiling default.xbe ($SHA)"
    rm -rf "$GEN"; "$D/xbe_recomp" "$CFG" "$CODE" "$GEN" --xdk "$R/sdk/xdk"
    echo "$STAMP" > "$GEN/stamp"
fi
echo "extern const char kImageSha1[]; const char kImageSha1[] = \"$SHA\";" > "$GEN/sha.cpp"

BASE="-std=c++20 $ARCH -fno-strict-aliasing -ffp-contract=off"
HOST="$BASE -O2 -g1 -w -I$R/src -I$RT -I$GEN -I$R/sdk/harness -I$R/sdk/harness/compat -I$D/tomlplusplus/include"
HOST="$HOST -DXBE_RENDER_THREAD=0 $HOSTFLAGS"
if [ "$GPU" = vulkan ]; then
    # the GPU reads the title's own vertices where it can
    HOST="$HOST -DXBE_RAW_VERTICES=1 -I$D/glslang -I$D/vma/include -I$D/vulkan-headers/include"
    DRAW=$(ls "$R"/ps5/{vulkan,texturepack,spirv,vma}.cpp)
    DRAWLIBS="$(find "$G" -name '*.a' ! -name libSPVRemapper.a) $([ "$T" = linux ] && echo -ldl || true)"
else
    HOST="$HOST -DXBE_RAW_VERTICES=0"
    DRAW="$R/sdk/harness/reference_renderer.cpp $R/sdk/harness/null_texturedumper.cpp $([ "$T" = ps5 ] && ls "$R"/ps5/{backend,video}.cpp || echo "$R/sdk/harness/null_backend.cpp")"
fi
SRC=$(ls "$RT"/*/*.cpp "$R"/src/*/*.cpp "$R/ps5/kbm_none.cpp" "$GEN/sha.cpp" "$R/sdk/harness/app_headless.cpp" |
    grep -Ev '/runtime/app/|/core/input.cpp|/gpu/d3d12.cpp|/gpu/texturedumper.cpp|/audio/xaudio2.cpp|/common/kbm.cpp')
if [ "$T" = ps5 ]; then
    HOST="$HOST -DXBE_HOST_EXE_DIR"
    SRC="$SRC $(ls "$R"/ps5/{main,audio,pad}.cpp) $DRAW"
    LIBS="-lSceVideoOut -lSceAudioOut -lScePad -lSceUserService -lSceSystemService"
elif [ "$T" = title ]; then
    # frame pointers: the console's crash reports walk them
    BASE="$BASE -fno-omit-frame-pointer -ffunction-sections -fdata-sections"
    HOST="$HOST -fno-omit-frame-pointer -ffunction-sections -fdata-sections -DXBE_HOST_EXE_DIR -DXBE_PS5_TITLE -I$R/ps5"
    SRC="$SRC $(ls "$R"/ps5/{"$MAIN",title,crash,audio,pad}.cpp) $DRAW"
else
    SRC="$SRC $(ls "$R"/sdk/harness/{main_test,null_audio,pad_script}.cpp) $DRAW"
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
if [ "$T" = title ]; then
    export PARAM=$R/ps5/title/param.json
    if [ $MAIN != main ]; then
        PARAM=$OUT/param.json
        sed 's/77381/77382/g; s/Scarface-The World is Yours/Scarface port check/' "$R/ps5/title/param.json" > "$PARAM"
    fi
    APP=$OUT/$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["titleId"])' "$PARAM")
    bash "$R/ps5/title/package.sh" "$APP" "$OUT/link" $OBJS $DRAWLIBS
    [ $MAIN = main ] || { mkdir -p "$APP/game"; cp "$GAME" "$APP/game/default.xbe"; }
    echo "built $APP"
    exit
fi
EXE=$OUT/scarface; [ "$T" = ps5 ] && EXE=$EXE.elf
$CXX -o "$EXE" $OBJS -Wl,--start-group $DRAWLIBS -Wl,--end-group $LIBS
echo "built $EXE"
