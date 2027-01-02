#!/bin/bash
# all.sh: everything in one go, for Make-Scarface-PS5.bat or by hand: the newest port, textures, the game, its pictures,
# all in one folder PPSA77381, and that on the console when wanted. Run again for updates: what is done stays done
#   env, none needed: DOWNLOADS, ISO, MOD (the mod's folder, or none), PS2 (the PS2's disc, or none), PS5 (its address, or none), PICTURES (a folder)
set -eo pipefail
REPO=${REPO:-https://github.com/NoAudien3/scarface-recomp}
WORK=${WORK:-$HOME/scarface-ps5}; DRIVER=${DRIVER:-$HOME/ps5vulkan}; KEEP=${KEEP:-$HOME/.scarface-ps5}
ID=PPSA77381
step() { printf '\n\033[1;33m=== %s\033[0m\n' "$*"; }
note() { printf '    %s\n' "$*"; }
stop() { printf '\n\033[1;31mSTOPPED: %s\033[0m\n' "$*"; exit 1; }
trap 'printf "\n\033[1;31mSTOPPED here. Nothing on the PS5 was changed before this.\033[0m\n"' ERR
ask() { local a=; read -r -p "$1" a < "${TTY:-/dev/tty}" 2>/dev/null || true; printf '%s' "$a"; }
# a path as Windows gives it when a file is dragged into the window
here() {
    local p=$1; p=${p%$'\r'}; p=${p#[\"\']}; p=${p%[\"\']}
    case $p in [A-Za-z]:\\*|\\\\*) wslpath -u "$p" ;; *) printf '%s' "$p" ;; esac
}
mkdir -p "$KEEP"

step "1 of 6: tools and the newest version"
need="git curl make cmake build-essential clang lld clang-18 lld-18 llvm-18-dev libclang-18-dev libclang-cpp18-dev libclc-18-dev
 libclang-rt-18-dev libllvmspirvlib-18-dev llvm-spirv-18 spirv-tools glslang-tools bison flex ninja-build python3-mako
 python3-yaml python3-pil python3-numpy ffmpeg rsync unzip wget pkg-config pipx bsdextrautils"
if [ -z "$SKIP_APT" ]; then
    missing=
    for p in $need; do dpkg-query -W -f='${Status}' "$p" 2>/dev/null | grep -q 'ok installed' || missing+=" $p"; done
    if [ -n "$missing" ]; then
        note "installing:$missing"; note "Type your Ubuntu password if it asks. It stays invisible."
        sudo apt-get update -q; sudo apt-get install -y -q $missing
        ! apt-cache show spirv-tools-dev > /dev/null 2>&1 || sudo apt-get install -y -q spirv-tools-dev
    fi
fi
export PATH=$HOME/.local/bin:$PATH
if [ -d "$WORK/.git" ]; then git -C "$WORK" fetch -q origin main; git -C "$WORK" checkout -q --detach origin/main
else git clone -q "$REPO" "$WORK"; fi
cd "$WORK"
if [ -z "$UPDATED" ]; then export UPDATED=1; exec bash ps5/all.sh; fi  # this script may be newer now
note "version $(git log -1 --format='%h, %cs')"
# what the folder from the tutorial already has
old=$HOME/scarface-recomp/out
if [ "$old" != "$WORK/out" ]; then
    mkdir -p out/hd/textures/replacement
    [ -d out/deps ] || [ ! -d "$old/deps" ] || cp -a "$old/deps" out/deps
    up=textures/replacement/upscaled
    [ -d "out/hd/$up" ] || [ ! -d "$old/hd/$up" ] || { note "keeping the textures you already upscaled"; cp -a "$old/hd/$up" "out/hd/$up"; }
fi

step "2 of 6: the PS5's graphics driver"
export PS5_VULKAN=$DRIVER/PS5_Vulkan
if [ -f "$PS5_VULKAN/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a" ] && [ -x "$PS5_VULKAN/build/runtime-shim/ps5-native-tool" ]; then
    note "already built"
else
    command -v meson > /dev/null || pipx install meson
    note "building it: only the first time, and quiet for a long while"
    bash ps5/driver.sh "$DRIVER"
fi

step "3 of 6: your files"
if [ -z "$DOWNLOADS" ] && command -v cmd.exe > /dev/null; then
    DOWNLOADS=$(wslpath -u "$(cd /mnt/c && cmd.exe /c 'echo %USERPROFILE%' 2>/dev/null | tr -d '\r')")/Downloads
fi
DOWNLOADS=${DOWNLOADS:-$HOME}
places=(); for d in "$DOWNLOADS" "$DOWNLOADS/../Desktop" "$DOWNLOADS/../Documents"; do [ ! -d "$d" ] || places+=("$(realpath "$d")"); done
# whose disc image a file is: xbox, ps2 or nothing
disc() { python3 -c 'import sys; sys.path.insert(0, "ps5/hd"); import make_pack; print(make_pack.disc_kind(sys.argv[1]))' "$1" 2>/dev/null || true; }
found() { find "${places[@]}" -maxdepth 3 -type f \( -iname '*scarface*.iso' -o -iname '*scarface*.bin' -o -iname '*s?[ue]s*211*.iso' \) -size +1M -printf '%s %p\n' 2>/dev/null | sort -rn | cut -d' ' -f2-; }
[ -n "$ISO" ] || ISO=$(cat "$KEEP/iso" 2>/dev/null || true)
if [ ! -f "$ISO" ]; then
    ISO=
    while read -r f; do [ "$(disc "$f")" != xbox ] || { ISO=$f; break; }; done < <(found)
    [ -n "$ISO" ] || ISO=$(here "$(ask 'Drag your Xbox Scarface .iso into this window and press Enter: ')")
fi
[ -f "$ISO" ] || stop "no disc image. Put scarface.iso in your Downloads folder and start this again."
[ "$(disc "$ISO")" != ps2 ] || { rm -f "$KEEP/iso"; stop "$ISO is the PS2 disc. The game itself is made from the Xbox one."; }
echo "$ISO" > "$KEEP/iso"; note "disc:     $ISO"
# the PS2's disc, for its buttons: an image, a folder with its files, or the disc itself in the PC's drive
[ -n "$PS2" ] || PS2=$(cat "$KEEP/ps2" 2>/dev/null || true)
if [ "$PS2" != none ] && [ ! -e "$PS2" ]; then
    PS2=
    while read -r f; do [ "$(disc "$f")" != ps2 ] || { PS2=$f; break; }; done < <(found)
    if [ -z "$PS2" ]; then
        f=$(find "${places[@]}" -maxdepth 4 -type f -iname system.cnf -ipath '*scarface*' -print -quit 2>/dev/null || true)
        [ -z "$f" ] || PS2=$(dirname "$f")
    fi
    if [ -z "$PS2" ]; then
        note "For the PS2 buttons: drag your PS2 Scarface .iso in here. With the real disc in the PC's DVD drive,"
        note "type the drive's letter instead, like D:"
        PS2=$(ask "Then press Enter (or only Enter to go without): ")
        case $PS2 in
            '') PS2=none ;;
            [A-Za-z]:|[A-Za-z]:\\)
                l=${PS2:0:1}; at=/mnt/${l,,}
                if [ -z "$(ls -A "$at" 2>/dev/null)" ]; then sudo mkdir -p "$at"; sudo mount -t drvfs "${l^^}:" "$at" || stop "that drive cannot be read from here. Make an .iso of the disc, and drag that in."; fi
                [ -n "$(find "$at" -maxdepth 1 -iname system.cnf -print -quit)" ] || stop "there is no PS2 disc in drive ${l^^}:"
                note "copying the disc's files once: about 4 GB, some minutes"
                PS2=$KEEP/ps2disc; rm -rf "$PS2"; mkdir -p "$PS2.part"
                (cd "$at" && find . -type f \( -iname '*.rcf*' -o -iname '*.p3d*' -o -iname system.cnf \) -exec cp --parents -t "$PS2.part" {} +)
                chmod -R u+w "$PS2.part"; mv "$PS2.part" "$PS2" ;;
            *) PS2=$(here "$PS2")
                [ -d "$PS2" ] || { [ -f "$PS2" ] && [ "$(disc "$PS2")" = ps2 ]; } || stop "$PS2 is not a PS2 disc image (.iso). If it is packed (.zip, .7z), extract it first." ;;
        esac
    fi
fi
[ "$PS2" = none ] || echo "$PS2" > "$KEEP/ps2"
note "PS2 disc: $PS2"

holds() { [ -n "$(find "$1" -type f \( -iname '*.p3d' -o -iname '*.rcf' -o -iname '*.dds' -o -iname '*.png' -o -iname '*.tga' \) -print -quit 2>/dev/null)" ]; }
[ -n "$MOD" ] || MOD=$(cat "$KEEP/mod" 2>/dev/null || true)
if [ "$MOD" != none ] && [ ! -d "$MOD" ]; then
    MOD=
    while read -r d; do holds "$d" && { MOD=$d; break; }; done < <(find "${places[@]}" -maxdepth 3 -type d -iname '*remaster*' 2>/dev/null)
    if [ -z "$MOD" ]; then
        a=$(find "${places[@]}" -maxdepth 3 -type f \( -iname '*remaster*.zip' -o -iname '*remaster*.7z' -o -iname '*remaster*.rar' \) -print -quit 2>/dev/null || true)
        if [ -n "$a" ]; then
            note "extracting $a"
            d=$KEEP/remastered; rm -rf "$d"; mkdir -p "$d"
            case ${a,,} in *.zip) unzip -q -o "$a" -d "$d" || true ;; *) tar.exe -xf "$(wslpath -w "$a")" -C "$(wslpath -w "$d")" || true ;; esac
            if holds "$d"; then MOD=$d; else note "that did not work: extract it yourself, and drag the folder in here"; fi
        fi
    fi
    if [ -z "$MOD" ]; then
        MOD=$(here "$(ask 'Drag the Remastered Project FOLDER into this window and press Enter (or only Enter to go without): ')")
        [ -n "$MOD" ] || MOD=none
        [ "$MOD" = none ] || { [ -d "$MOD" ] && holds "$MOD"; } || stop "$MOD is not a folder with the mod's files in it. Extract the mod first."
    fi
fi
[ "$MOD" = none ] || echo "$MOD" > "$KEEP/mod"
note "mod:      $MOD"
# the home screen's music: a file of your own, or a song from the disc
[ -n "$SONG" ] || SONG=$(cat "$KEEP/song" 2>/dev/null || true)
SOUND=  # Windows hides endings, so theme.mp3.mp3 is one too; the last is what the film's closing music is sold as
for n in 'snd0.at9' 'theme.*' '*end title*'; do
    [ -n "$SOUND" ] || SOUND=$(find "$DOWNLOADS" -maxdepth 1 -type f -iname "$n" 2>/dev/null | grep -iE '\.(at9|mp3|m4a|wav|flac|ogg|wma|aac)$' | sort | head -1 || true)
done
if [ -z "$SOUND$SONG" ]; then
    note "Music for the home screen:"
    note "  1  the film composer's own music (Giorgio Moroder)"
    note "  2  Push It to the Limit"
    note "  3  She's on Fire, without singing"
    note "  4  none"
    case $(ask "Type a number and press Enter (only Enter is 1): ") in 2*) SONG=limit ;; 3*) SONG=fire ;; 4*) SONG=none ;; *) SONG=moroder ;; esac
fi
[ -z "$SONG" ] || echo "$SONG" > "$KEEP/song"
note "music:    ${SOUND:-$SONG}"
# the home screen's pictures: icon0.png, pic0.dds and pic1.dds
if [ -z "$PICTURES" ]; then
    z=$(find "${places[@]}" -maxdepth 2 -type f -iname '*scarface-pictures*.zip' -print -quit 2>/dev/null || true)
    d=$(find "${places[@]}" -maxdepth 3 -type f -name pic0.dds -printf '%h\n' -quit 2>/dev/null || true)
    mkdir -p "$KEEP/pictures"
    if [ -n "$d" ] && [ -f "$d/icon0.png" ]; then cp "$d"/{icon0.png,pic?.dds} "$KEEP/pictures/"
    elif [ -n "$z" ]; then unzip -q -o -j "$z" icon0.png 'pic?.dds' -d "$KEEP/pictures" || true; fi
    PICTURES=$KEEP/pictures
fi
[ -f "$PICTURES/icon0.png" ] && note "pictures: yours" || note "pictures: the plain icon (put scarface-pictures.zip in Downloads for yours)"

step "4 of 6: textures"
note "The first time this can take hours. You can close the window and start again later: it goes on where it was."
pics=(); [ "$MOD" = none ] || pics=(--pictures "$MOD" --trust-names)
[ "$PS2" = none ] || pics+=(--ps2 "$PS2")
pack() { python3 "${PACK_TOOL:-ps5/hd/make_pack.py}" "$ISO" "${pics[@]}" "$@" 2>&1 | tee "$KEEP/textures.txt"; }
if ! pack $PACK_ARGS; then
    note "upscaling did not work here: going on with the buttons, the mod and what was upscaled before"
    pack --no-upscale; HALF=1
fi

step "5 of 6: the game"
bash ps5/build.sh -t title -g "$ISO"
OUT=${RESULT:-$DOWNLOADS/Scarface-PS5}; mkdir -p "$OUT"
APP=$OUT/$ID; rm -rf "$APP.new"; cp -r "out/title/$ID" "$APP.new"
for f in icon0.png pic0.dds pic1.dds; do [ ! -f "$PICTURES/$f" ] || cp "$PICTURES/$f" "$APP.new/sce_sys/"; done
cp out/hd/textures.pack "$APP.new/textures.pack"
[ ! -s out/hd/words.txt ] || cp out/hd/words.txt "$APP.new/words.txt"
if [ -z "$SOUND" ] && [ "$SONG" = none ]; then :
elif python3 ps5/theme/make_theme.py "$ISO" ${SONG:+--song "$SONG"} ${SOUND:+--sound "$SOUND"}; then
    cp out/theme/snd0.at9 "$APP.new/sce_sys/"
    [ ! -f out/theme/theme.wav ] || cp out/theme/theme.wav "$OUT/home screen music.wav"
else note "no home screen music this time: the rest is fine"; fi
[ ! -d "$APP" ] || rm -rf "$APP"
mv "$APP.new" "$APP"
note "one folder with everything: $APP"

# what to send when the mod's pictures do not show
{
    echo "version $(git log -1 --format=%h), made $(date '+%F %H:%M')"; echo "disc $(stat -c %s "$ISO") bytes"; echo "mod: ${MOD##*/}"; echo "PS2 disc: ${PS2##*/}"
    if [ "$MOD" != none ]; then
        echo; echo "its files by kind:"; find "$MOD" -type f -printf '%f\n' | sed 's/.*\.//' | tr A-Z a-z | sort | uniq -c | sort -rn | head -12
        echo; echo "some of them:"; find "$MOD" -type f -printf '%s %P\n' | sort -rn | head -40
    fi
    echo; tr '\r' '\n' < "$KEEP/textures.txt" | grep -v '[0-9]%' | sed "s#$HOME#~#g"
} > "$OUT/report.txt" 2>&1 || true
for f in from_mod.png mod_looks_different.png; do rm -f "$OUT/$f"; [ "$MOD" = none ] || [ ! -f "out/hd/$f" ] || cp "out/hd/$f" "$OUT/$f"; done
for f in buttons.png ps2_pictures.png; do rm -f "$OUT/$f"; [ "$PS2" = none ] || [ ! -f "out/hd/$f" ] || cp "out/hd/$f" "$OUT/$f"; done
cp out/title/speed_info.txt "$OUT/view_info.txt" 2>/dev/null || true
note "a report of what was used: $OUT/report.txt"

step "6 of 6: onto the PS5"
if [ -z "$PS5" ]; then
    last=$(cat "$KEEP/ps5" 2>/dev/null || true)
    note "To copy it now: close the game on the PS5, and have its FTP server running."
    PS5=$(ask "The PS5's IP address${last:+ (Enter for $last, or type no)}, or only Enter to copy it yourself: ")
    PS5=${PS5:-$last}
fi
case $PS5 in
    ''|no|none) note "Copy the folder $ID from $OUT to /data/homebrew on the PS5, over the old one." ;;
    *) if python3 ps5/to_ps5.py "$PS5" "$APP" "$ISO"; then echo "$PS5" > "$KEEP/ps5"
       else note "That did not work. Copy the folder $ID from $OUT to /data/homebrew on the PS5 yourself."; fi ;;
esac

step "DONE"
grep -h "FROM THE PS2\|USED:\|NOTHING was taken\|--trust-names" "$KEEP/textures.txt" || true
[ -z "$HALF" ] || note "Not every texture was upscaled: the text further up says why."
if [ -z "$NO_EXPLORER" ] && command -v explorer.exe > /dev/null; then (cd "$OUT" && explorer.exe .) || true; fi
