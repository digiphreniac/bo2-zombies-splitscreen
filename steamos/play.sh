#!/usr/bin/env bash
# Start the modded copy of the game with Proton. Steam must be running and in offline mode.
#   bash play.sh [-w]            -w = windowed
# Optional: PROTON=/path/to/proton picks a Proton version; T6MOD_NO_RUNTIME=1 starts Proton without the
# Steam Linux Runtime. What Proton prints goes to t6mod_play.log in the game folder.
set -u
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
. "$here/common.sh"

if [ -f "$here/../t6zm.exe" ]; then dir=$(cd "$here/.." && pwd)                       # the installed copy
elif [ -f "$here/install-location.txt" ]; then dir=$(head -n1 "$here/install-location.txt")
else dir="$HOME/Games/bo2-splitscreen"
fi
[ -f "$dir/t6zm.exe" ] || fail "The mod is not installed yet ($dir). Run install.sh first."
[ -f "$dir/xinput1_3.dll" ] || fail "The mod file is missing in $dir. Run install.sh again."

steam=$(steam_root) || fail 'Could not find Steam in your home folder.'
steam_running || fail 'Start Steam first (in offline mode), then try again.'
steam_offline || fail 'Steam is not in offline mode. In Steam, open the Steam menu and pick "Go Offline...", then try again. (The mod also checks this itself and closes the game if Steam is online.)'
if pgrep -f 't6zm\.exe' >/dev/null 2>&1; then fail 'The game is already running.'; fi
proton=$(find_proton) || fail 'No Proton found. Start the normal game once from Steam (or install "Proton Experimental" in Steam), then try again.'

args=(+set logfile 2)
if [ "${1:-}" = '-w' ]; then args+=(+set r_fullscreen 0); fi

mkdir -p "$dir/t6mod_prefix"
export STEAM_COMPAT_CLIENT_INSTALL_PATH="$steam"
export STEAM_COMPAT_DATA_PATH="$dir/t6mod_prefix"       # its own Proton prefix: the Steam copy's one is not touched
export SteamAppId=212910 SteamGameId=212910
# Load the mod's xinput1_3.dll from the game folder instead of Proton's built-in one.
export WINEDLLOVERRIDES="xinput1_3=n,b${WINEDLLOVERRIDES:+;$WINEDLLOVERRIDES}"

cd "$dir" || fail "Could not open $dir."
say "Starting with $(basename "$(dirname "$proton")"). At the main menu pick SPLIT-SCREEN, choose a map,"
say 'then players 2-4 press A to join and Start Match.'
if [ -z "${T6MOD_NO_RUNTIME:-}" ] && rt=$(find_runtime); then
    pdir=$(dirname "$proton")
    export STEAM_COMPAT_MOUNTS="$dir:$pdir${STEAM_COMPAT_MOUNTS:+:$STEAM_COMPAT_MOUNTS}"
    export STEAM_COMPAT_TOOL_PATHS="$pdir${STEAM_COMPAT_TOOL_PATHS:+:$STEAM_COMPAT_TOOL_PATHS}"
    exec "$rt" -- "$proton" waitforexitandrun "$dir/t6zm.exe" "${args[@]}" >"$dir/t6mod_play.log" 2>&1
else
    exec "$proton" waitforexitandrun "$dir/t6zm.exe" "${args[@]}" >"$dir/t6mod_play.log" 2>&1
fi
