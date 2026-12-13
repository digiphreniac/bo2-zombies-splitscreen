# Shared helpers for the SteamOS / Linux scripts: find Steam, the game and Proton, read Steam's offline setting.
# Sourced by install.sh and play.sh.

say() { printf '%s\n' "$*"; }

# Show an error and stop. Without a terminal (started from a desktop shortcut or from Steam) a dialog is shown too.
fail() {
    printf 'ERROR: %s\n' "$*" >&2
    if [ ! -t 2 ]; then
        if command -v kdialog >/dev/null 2>&1; then kdialog --title 'BO2 split-screen' --error "$*" >/dev/null 2>&1 || true
        elif command -v zenity >/dev/null 2>&1; then zenity --error --title='BO2 split-screen' --text="$*" >/dev/null 2>&1 || true
        fi
    fi
    exit 1
}

steam_root() {
    local p
    for p in "$HOME/.local/share/Steam" "$HOME/.steam/steam" "$HOME/.steam/root" \
             "$HOME/.var/app/com.valvesoftware.Steam/.local/share/Steam"; do
        if [ -d "$p/steamapps" ]; then readlink -f "$p"; return 0; fi
    done
    return 1
}

# Every Steam library folder, one per line (the internal drive, SD cards, other drives).
steam_libraries() {
    local s vdf
    s=$(steam_root) || return 1
    vdf="$s/steamapps/libraryfolders.vdf"
    {
        printf '%s\n' "$s"
        if [ -f "$vdf" ]; then sed -n 's/^[[:space:]]*"path"[[:space:]]*"\(.*\)"[[:space:]]*$/\1/p' "$vdf"; fi
    } | awk '!seen[$0]++'
}

find_bo2() {
    local lib g
    while IFS= read -r lib; do
        g="$lib/steamapps/common/Call of Duty Black Ops II"
        if [ -f "$g/t6zm.exe" ]; then printf '%s\n' "$g"; return 0; fi
    done < <(steam_libraries)
    return 1
}

# The Proton to use: $PROTON if set (path of a "proton" file), else Proton Experimental, else the newest
# numbered Proton, else a custom one from compatibilitytools.d.
find_proton() {
    local lib d s list='' pick
    if [ -n "${PROTON:-}" ]; then
        if [ -f "$PROTON" ]; then printf '%s\n' "$PROTON"; return 0; fi
        return 1
    fi
    while IFS= read -r lib; do
        for d in "$lib"/steamapps/common/Proton*/; do
            if [ -f "${d}proton" ]; then list+="$(basename "$d")"$'\t'"${d}proton"$'\n'; fi
        done
    done < <(steam_libraries)
    pick=$(printf '%s' "$list" | grep -m1 '^Proton - Experimental' | cut -f2)
    if [ -z "$pick" ]; then pick=$(printf '%s' "$list" | grep '^Proton [0-9]' | sort -t$'\t' -k1,1V | tail -n1 | cut -f2); fi
    if [ -z "$pick" ]; then pick=$(printf '%s' "$list" | sort -t$'\t' -k1,1V | tail -n1 | cut -f2); fi
    if [ -z "$pick" ] && s=$(steam_root); then
        for d in "$s"/compatibilitytools.d/*/; do
            if [ -f "${d}proton" ]; then pick="${d}proton"; fi
        done
    fi
    if [ -n "$pick" ]; then printf '%s\n' "$pick"; return 0; fi
    return 1
}

# The Steam Linux Runtime that current Proton versions are made to run in (optional).
find_runtime() {
    local lib r
    while IFS= read -r lib; do
        r="$lib/steamapps/common/SteamLinuxRuntime_sniper/run"
        if [ -f "$r" ]; then printf '%s\n' "$r"; return 0; fi
    done < <(steam_libraries)
    return 1
}

steam_running() { pgrep -x steam >/dev/null 2>&1; }

# Steam writes "WantsOfflineMode" "1" for the signed-in account when you pick Steam > Go Offline.
steam_offline() {
    local s
    s=$(steam_root) || return 1
    [ -f "$s/config/loginusers.vdf" ] || return 1
    grep -Eq '"WantsOfflineMode"[[:space:]]+"1"' "$s/config/loginusers.vdf"
}
