#!/bin/bash
# run.sh [out folder]: tests on Linux, without the game or a console; builds the PS5 target too when PS5_PAYLOAD_SDK is set
set -e
R=$(dirname "$(dirname "$(dirname "$(realpath "$0")")")"); O=${1:-$R/out/tests}; mkdir -p "$O/run/game"; O=$(realpath "$O")
clang++ -std=c++20 -O1 -g -DXBE_TEST_HOST_PAGE=0x4000 -I"$R/sdk/runtime" -I"$R/src" "$R/ps5/tests/unit.cpp" \
    "$R/sdk/runtime/kernel/memory.cpp" "$R/sdk/runtime/core/log.cpp" -o "$O/unit"
"$O/unit" 2> /dev/null
clang++ -std=c++20 -O1 -g -I"$R/sdk/runtime" "$R/ps5/tests/blood.cpp" "$R/sdk/runtime/kernel/memory.cpp" "$R/sdk/runtime/core/log.cpp" -o "$O/blood"
"$O/blood" 2> /dev/null
clang++ -std=c++20 -O1 -g "$R/ps5/tests/words.cpp" -o "$O/words"
"$O/words"
python3 "$R/ps5/tests/speed.py"
clang++ -std=c++20 -O1 -g -I"$R/sdk/runtime" "$R/ps5/tests/steps.cpp" "$R/sdk/runtime/kernel/memory.cpp" "$R/sdk/runtime/core/log.cpp" -o "$O/steps"
"$O/steps" 2> /dev/null
clang++ -std=c++20 -O1 -g -I"$R/sdk/runtime" "$R/ps5/tests/view.cpp" "$R/sdk/runtime/kernel/memory.cpp" "$R/sdk/runtime/core/log.cpp" -o "$O/view"
"$O/view" 2> /dev/null
python3 "$R/ps5/tests/mkxbe.py" "$R/config/game.toml" "$R/src/game" "$O/test.xbe"
"$R/ps5/build.sh" -t linux -g "$O/test.xbe" -o "$O/linux" > "$O/linux.log" 2>&1 || { tail -20 "$O/linux.log"; exit 1; }
cp "$O/test.xbe" "$O/run/game/default.xbe"
(cd "$O/run"; XBE_VERBOSE=1 timeout 3 "$O/linux/scarface" "$O/run/game" > boot.txt 2>&1) || true
grep -q 'returned 00000003' "$O/run/boot.txt" && echo "boot and fiber test passed" || { tail "$O/run/boot.txt"; exit 1; }
# the Vulkan renderer: random shaders, then its pictures against the CPU renderer's, on whatever Vulkan driver is here
"$R/ps5/build.sh" -t linux -r vulkan -g "$O/test.xbe" -o "$O/vulkan" > "$O/vulkan.log" 2>&1 || { tail -20 "$O/vulkan.log"; exit 1; }
V="-std=c++20 -O1 -g -w -I$R/sdk/runtime -I$R/sdk/harness -I$R/sdk/harness/compat"
GLSL="-Wl,--start-group $(find "$O/deps/glslang-linux" -name '*.a' ! -name libSPVRemapper.a | tr '\n' ' ') -Wl,--end-group"
VO=$O/vulkan/obj; W=$O/vobj; mkdir -p "$W" "$O/spv"
clang++ $V "$R/ps5/tests/shaders.cpp" "$VO"/{ps5_spirv,gpu_shaders,core_log}.o $GLSL -lpthread -o "$O/shaders" &
# both ways of reading vertices in one program: the raw one, under another name, is the Vulkan renderer's
clang++ $V -DXBE_RAW_VERTICES=1 -DAssemble=AssembleRaw_ -DFvfInputs=FvfInputsRaw_ -c "$R/sdk/runtime/gpu/vertex.cpp" -o "$W/raw.o" &
clang++ $V -DAssemble=AssembleRaw_ -I"$O/deps/glslang" -I"$O/deps/vma/include" -I"$O/deps/vulkan-headers/include" -c "$R/ps5/vulkan.cpp" -o "$W/vulkan.o" &
clang++ $V -DXBE_RAW_VERTICES=0 -c "$R/sdk/runtime/gpu/vertex.cpp" -o "$W/vertex.o" &
clang++ $V -c "$R/sdk/harness/reference_renderer.cpp" -o "$W/reference.o" &
clang++ $V -c "$R/ps5/tests/vulkan.cpp" -o "$W/test.o" &
for j in $(jobs -p); do wait "$j"; done
"$O/shaders" 200 "$O/spv"
[ -z "$(command -v spirv-val)" ] || for f in "$O"/spv/*.spv; do spirv-val --target-env vulkan1.3 "$f"; done
clang++ "$W"/*.o "$VO"/{ps5_spirv,ps5_vma,ps5_texturepack,gpu_shaders,gpu_wounds,gpu_texture,core_log,kernel_memory,harness_app_headless}.o $GLSL -ldl -lpthread -o "$O/vulkan_test"
mkdir -p "$O/pictures"
rm -f "$O/run/textures.pack"
for scale in 1 2.25; do
    # the second time the pack is one file
    [ $scale = 1 ] || python3 - "$R" "$O/run" <<'PY'
import struct, sys
from pathlib import Path
run = Path(sys.argv[2])
files = sorted((run / "textures/replacement").rglob("*.dds"))
at = 16 + 24 * len(files)
head = b"SCTXPK1\n" + struct.pack("<Q", len(files))
for f in files:
    head += struct.pack("<3Q", int(f.stem.split("_")[1], 16), at, f.stat().st_size)
    at += f.stat().st_size
(run / "textures.pack").write_bytes(head + b"".join(f.read_bytes() for f in files))
PY
    (cd "$O/run"; XBE_VK_OFFSCREEN=1 XBE_VK_DEBUG=2 XBE_RENDER_SCALE=$scale "$O/vulkan_test" "$O/pictures" > "vulkan$scale.txt" 2>&1) ||
        { grep -v '^ok' "$O/run/vulkan$scale.txt" | tail -20; exit 1; }
done
grep -q "images in .*textures.pack" "$O/run/vulkan2.25.txt" || { echo "textures.pack was not read"; exit 1; }
echo "Vulkan renderer tests passed"
python3 "$R/ps5/tests/hd_pack.py" "$O/pack" > "$O/pack.txt" 2>&1 || { tail -20 "$O/pack.txt"; exit 1; }
tail -1 "$O/pack.txt"
python3 "$R/ps5/tests/theme.py" "$O/theme" > "$O/theme.txt" 2>&1 || { tail -20 "$O/theme.txt"; exit 1; }
tail -1 "$O/theme.txt"
# the title that tries out a console, on Linux with the harness's sound and controller
clang++ $V -I"$R/src" -I"$O/vulkan/generated/game" -c "$R/ps5/tests/check.cpp" -o "$O/check.o"
clang++ "$O/check.o" $(ls "$VO"/*.o | grep -v 'main_test\|null_texturedumper') $GLSL -ldl -lpthread -o "$O/check_linux"
mkdir -p "$O/check_run/game"; cp "$O/test.xbe" "$O/check_run/game/default.xbe"
(cd "$O/check_run"; XBE_VK_OFFSCREEN=1 XBE_VK_DEBUG=2 XBE_CHECK_FRAMES=60 timeout 60 "$O/check_linux" . > "$O/check.txt" 2>&1) ||
    { tail -20 "$O/check.txt"; exit 1; }
! grep -i 'validation' "$O/check.txt" | grep -i error || exit 1
echo "console check passed"
if [ -n "$PS5_VULKAN" ]; then
    # the title's memory and threads on the SDK fork's PC model of the console's calls, then the title itself
    P=$O/platform; rm -rf "$P"; mkdir -p "$P"
    git -C "$PS5_VULKAN/../PS5_PayloadSDK" archive "$(cat "$PS5_VULKAN/.deps/native/ps5-payload-sdk/.ps5-sdk-revision")" platform |
        tar -x -C "$P" --strip-components=1
    for f in src/shm src/placement tests/host_kernel; do
        clang -std=gnu11 -O1 -g -w -I"$P/include" -I"$P/src" -I"$P/tests" -c "$P/$f.c" -o "$P/$(basename $f).o"
    done
    clang++ -std=c++20 -O1 -g -fno-omit-frame-pointer -DXBE_PS5_TITLE -I"$R/ps5" -I"$R/sdk/runtime" -I"$P/include" "$R/ps5/tests/title.cpp" \
        "$R/ps5/title.cpp" "$R/ps5/crash.cpp" "$R/sdk/runtime/kernel/memory.cpp" "$R/sdk/runtime/core/log.cpp" "$P"/*.o -lpthread -o "$O/title_test"
    "$O/title_test" 2> /dev/null
    "$R/ps5/build.sh" -t title -g "$O/test.xbe" -o "$O/title" | tail -1
    "$R/ps5/build.sh" -t check -o "$O/check" | tail -1
fi
[ -z "$PS5_PAYLOAD_SDK" ] || "$R/ps5/build.sh" -g "$O/test.xbe" -o "$O/ps5" | tail -1
