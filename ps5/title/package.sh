#!/bin/bash
# package.sh <title folder> <work folder> <object or archive>...: links the title and lays out the folder to install
# Called by build.sh -t title. PS5_VULKAN is the checkout driver.sh built; the steps are those of its author's
# PS5_VulkanTemplate (ps5/tools/link-title.sh, MIT licence)
set -eo pipefail
APP=$1; W=$2; shift 2
HERE=$(dirname "$(realpath "$0")"); V=$PS5_VULKAN; SDK=$V/.deps/native/ps5-payload-sdk
TOOL=$V/build/runtime-shim/ps5-native-tool
export PS5_PAYLOAD_SDK=$SDK PS5_CLANG=${PS5_CLANG:-$(command -v clang-18 || command -v clang)}
mkdir -p "$W"
cc() { sh "$V/tooling/prospero-clang18" "$@"; }
cc -std=c++20 -O2 -fno-exceptions -fno-rtti -c "$V/tooling/native/app_crt.cpp" -o "$W/app_crt.o"
# the driver calls AGC, the console's graphics library: these only name its functions for the linker
stub() {
    cc -std=c11 -O2 -fPIC -c "$V/vendor/ps5/sdk/stubs/$2" -o "$W/$1.o"
    "$SDK/bin/prospero-lld" --shared -soname "$1.prx" -o "$W/$1.so" "$W/$1.o"
}
stub libSceAgc agc_canary_link_stub.c
stub libSceAgcDriver agc_driver_canary_link_stub.c
source "$V/tools/radv-link.sh"
radv_link_recipe "$V" "$SDK" "$V/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a"
# what this revision of the driver's SDK leaves out (title.cpp), kept out of the program's exports
for f in readlink link symlink pathconf mkstemp; do
    [[ " ${radv_link_flags[*]} " == *" --defsym=$f="* ]] || radv_link_flags+=("--defsym=$f=title_$f") LOCAL+="$f; "
done
echo "{ local: ${LOCAL:-title_none;} };" > "$W/local.map"
# Mesa's tables name functions it may not have: the last two options leave those null, not imports to look up
"$SDK/bin/prospero-lld" "${radv_linker_script[@]}" --eh-frame-hdr "${radv_link_flags[@]}" \
    --no-dynamic-linker -z nodynamic-undefined-weak \
    --version-script "$V/tooling/native/app-symbols.map" --version-script "$W/local.map" --exclude-libs=ALL -e _start -o "$W/title.pie.elf" \
    "$W/app_crt.o" --start-group "$@" --end-group "$W/libSceAgc.so" "$W/libSceAgcDriver.so" "${radv_link_inputs[@]}" \
    --as-needed "$SDK"/target/lib/*.so
# functions only these two libraries' stubs have link, but are null in a title: its first call would jump to address 0
NM=$SDK/bin/llvm-nm
MISSING=$(comm -23 <("$NM" -D --undefined-only "$W/title.pie.elf" | awk '$1 == "U" { sub(/@.*/, "", $2); print $2 }' | sort -u) \
    <(for l in "$SDK"/target/lib/*.so "$W"/libSceAgc*.so; do
        case ${l##*/} in libkernel_sys.so | libScePosixForWebKit.so) continue ;; esac
        "$NM" -D --defined-only "$l" 2>/dev/null | awk '{ print $NF }'
    done | sort -u))
[ -z "$MISSING" ] || { echo "not available to a title:" $MISSING; exit 1; }
"$TOOL" link --in "$W/title.pie.elf" --out "$W/eboot.elf" --stub-dir "$SDK/target/lib" --stub "$W/libSceAgc.so" \
    --stub "$W/libSceAgcDriver.so" --module-sdk 0x02000009 --companion-sdk 0x08050001 --file-name eboot.elf
mkdir -p "$APP/sce_sys" "$APP/sce_module"
"$TOOL" self --sign --in "$W/eboot.elf" --out "$APP/eboot.bin" --magic 0x1D3D154F
"$TOOL" self --inspect --file "$APP/eboot.bin" > /dev/null
cp "${PARAM:-$HERE/param.json}" "$APP/sce_sys/param.json"
python3 "$HERE/icon.py" "$APP/sce_sys/icon0.png"
(cd "$V/runtime" && sha256sum --check --strict --quiet libc.prx.sha256)
cp "$V/runtime/libc.prx" "$APP/sce_module/libc.prx"
