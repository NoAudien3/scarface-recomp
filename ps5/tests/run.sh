#!/bin/bash
# run.sh [out folder]: tests on Linux, without the game or a console; builds the PS5 target too when PS5_PAYLOAD_SDK is set
set -e
R=$(dirname "$(dirname "$(dirname "$(realpath "$0")")")"); O=${1:-$R/out/tests}; mkdir -p "$O/run/game"; O=$(realpath "$O")
clang++ -std=c++20 -O1 -g -DXBE_TEST_HOST_PAGE=0x4000 -I"$R/sdk/runtime" -I"$R/src" "$R/ps5/tests/unit.cpp" \
    "$R/sdk/runtime/kernel/memory.cpp" "$R/sdk/runtime/core/log.cpp" -o "$O/unit"
"$O/unit" 2> /dev/null
python3 "$R/ps5/tests/mkxbe.py" "$R/config/game.toml" "$R/src/game/hooks.cpp" "$O/test.xbe"
"$R/ps5/build.sh" -t linux -g "$O/test.xbe" -o "$O/linux" > "$O/linux.log" 2>&1 || { tail -20 "$O/linux.log"; exit 1; }
cp "$O/test.xbe" "$O/run/game/default.xbe"
(cd "$O/run"; XBE_VERBOSE=1 timeout 3 "$O/linux/scarface" "$O/run/game" > boot.txt 2>&1) || true
grep -q 'returned 00000003' "$O/run/boot.txt" && echo "boot and fiber test passed" || { tail "$O/run/boot.txt"; exit 1; }
[ -z "$PS5_PAYLOAD_SDK" ] || "$R/ps5/build.sh" -g "$O/test.xbe" -o "$O/ps5" | tail -1
