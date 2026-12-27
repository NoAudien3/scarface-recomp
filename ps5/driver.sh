#!/bin/bash
# driver.sh <folder>: gets and builds what build.sh -t title links: a Vulkan driver for the PS5 and its packaging tool
# They are PS5_Vulkan, PS5_Mesa and PS5_PayloadSDK by mihawk-99 (GPL-3.0-or-later and Mesa's licences), at the revisions
# below. Needs clang 18 with its libclang, libclc, SPIRV-LLVM-Translator and SPIRV-Tools headers, meson, ninja, bison,
# flex, glslang-tools, python3-mako, python3-yaml, rsync, unzip and wget. On Ubuntu 24.04:
#   apt install clang-18 lld-18 llvm-18-dev libclang-18-dev libclang-cpp18-dev libclc-18-dev \
#       libclang-rt-18-dev libllvmspirvlib-18-dev llvm-spirv-18 spirv-tools glslang-tools bison \
#       flex ninja-build python3-mako python3-yaml rsync unzip wget pkg-config
#   and on 26.04 also spirv-tools-dev
#   pipx install meson
set -eo pipefail
[ -n "$1" ] || { sed -n 2,10p "$0"; exit 2; }
# version 18 throughout, also where a newer one is the default
export PATH=/usr/lib/llvm-18/bin:$PATH LLVM_CONFIG=/usr/lib/llvm-18/bin/llvm-config
[ -x "$LLVM_CONFIG" ] || { echo "clang and LLVM 18 are missing: see the list at the top of this script"; exit 2; }
mkdir -p "$1"; cd "$1"
get() {
    [ -d "$1/.git" ] || { git init -q "$1"; git -C "$1" remote add origin "https://github.com/mihawk-99/$1.git"; }
    git -C "$1" cat-file -e "$2^{commit}" 2>/dev/null || git -C "$1" fetch -q --depth 1 origin "$2"
    [ "$3" != out ] || git -C "$1" checkout -q "$2"
}
get PS5_Vulkan 7f492b4c6f67a4e8c8c67a4272cfeef22abea9cc out
sdk=$(sed -n 's/^sdk_revision=//p' PS5_Vulkan/tools/setup-native-dependencies.sh)
mesa=$(sed -n 's/^mesa_revision=.*:-\(.*\)}$/\1/p' PS5_Vulkan/tools/build-radv.sh)
get PS5_PayloadSDK "$sdk"
get PS5_Mesa "$mesa"
cd PS5_Vulkan
# zlib.net is not always reachable; the setup script checks the archive's hash
Z=.deps/native/zlib/zlib-1.3.2.tar.gz
[ -f $Z ] || { mkdir -p "${Z%/*}"; curl -sSfL -o $Z https://github.com/madler/zlib/releases/download/v1.3.2/zlib-1.3.2.tar.gz; }
bash tools/setup-native-dependencies.sh
bash tools/build-radv.sh release
bash tools/rebuild-libc.sh  # also builds the packaging tool
echo "export PS5_VULKAN=$PWD"
