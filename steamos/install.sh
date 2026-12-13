#!/usr/bin/env bash
# Install the BO2 zombies split-screen mod on SteamOS (or another Linux with Steam and Proton).
# Makes a separate copy of the game (about 18 GB) in ~/Games/bo2-splitscreen and adds the mod to the copy, so the
# game in your Steam library stays exactly as it is (Steam updates and "verify files" never touch the mod).
#   bash install.sh [folder]        e.g.  bash install.sh /run/media/deck/SDCARD/Games/bo2-splitscreen
set -u
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
. "$here/common.sh"

[ "$(id -u)" != 0 ] || fail 'Run this as your normal user, not with sudo.'
files="$here/../game-files"
[ -f "$files/xinput1_3.dll" ] || fail 'game-files/xinput1_3.dll is missing: use the release zip from the Releases page.'
steam_root >/dev/null || fail 'Could not find Steam in your home folder.'
src=$(find_bo2) || fail 'Could not find Call of Duty: Black Ops II in your Steam library. Install it in Steam first.'

dst=${1:-$HOME/Games/bo2-splitscreen}
dst=$(realpath -m "$dst")
case "$dst/" in
    "$src"/*|*/steamapps/*) fail "Pick a folder outside the Steam library (got $dst)." ;;
esac
mkdir -p "$dst" || fail "Could not create $dst."

if [ ! -f "$dst/t6zm.exe" ]; then
    need=$(du -sk "$src" | cut -f1)
    have=$(df -Pk "$dst" | awk 'NR==2 { print $4 }')
    if [ -n "$need" ] && [ -n "$have" ] && [ "$have" -lt "$need" ]; then
        fail "Not enough free space in $dst: $((need / 1048576 + 1)) GB needed, $((have / 1048576)) GB free. Give another folder: bash install.sh /path/to/folder"
    fi
fi

say "Copying the game from $src to $dst (about 18 GB; the first time takes a while) ..."
if command -v rsync >/dev/null 2>&1; then
    rsync -a --update --info=progress2 "$src"/ "$dst"/ || fail 'Copying failed.'
else
    cp -a -u "$src"/. "$dst"/ || fail 'Copying failed.'
fi

printf '212910' > "$dst/steam_appid.txt"
cp -f "$files/xinput1_3.dll" "$dst/" || fail 'Could not copy the mod file.'
if [ -f "$dst/t6mod.ini" ]; then say 'Kept your existing t6mod.ini.'; else cp "$files/t6mod.ini" "$dst/"; fi
rm -rf "$dst/t6mod_scripts"
cp -r "$files/t6mod_scripts" "$dst/t6mod_scripts" || fail 'Could not copy the mod scripts.'

# The start script lives with the game, so the unzipped release folder can be deleted afterwards.
mkdir -p "$dst/t6mod_steamos" "$dst/t6mod_prefix"
cp -f "$here/common.sh" "$here/play.sh" "$dst/t6mod_steamos/"
chmod +x "$dst/t6mod_steamos/play.sh"
printf '%s\n' "$dst" > "$here/install-location.txt"

# A shortcut in the application menu and on the desktop. In Steam, "Add a Non-Steam Game" lists it too.
entry="[Desktop Entry]
Type=Application
Name=BO2 Zombies Split-screen
Comment=Call of Duty: Black Ops II zombies with the split-screen mod (Steam must be in offline mode)
Exec=bash \"$dst/t6mod_steamos/play.sh\"
Path=$dst
Icon=applications-games
Terminal=false
Categories=Game;"
mkdir -p "$HOME/.local/share/applications"
printf '%s\n' "$entry" > "$HOME/.local/share/applications/bo2-splitscreen.desktop"
if [ -d "$HOME/Desktop" ]; then
    printf '%s\n' "$entry" > "$HOME/Desktop/bo2-splitscreen.desktop"
    chmod +x "$HOME/Desktop/bo2-splitscreen.desktop"
fi

say "Done. The mod is installed in $dst."
if ! find_proton >/dev/null; then
    say 'Note: no Proton found yet. Start the normal game once from Steam (or install "Proton Experimental" in Steam) first.'
fi
say 'To play: put Steam in offline mode, then open "BO2 Zombies Split-screen" (desktop or application menu),'
say "or run:  bash \"$dst/t6mod_steamos/play.sh\""
say 'For Game Mode: in Steam pick Games > Add a Non-Steam Game and tick "BO2 Zombies Split-screen".'
