#!/usr/bin/env bash
# Compile the mod's game script (our own code, in src/) with gsc-tool
# (https://github.com/xensik/gsc-tool). The compiled scripts are checked in (compiled/), so this is only needed
# after changing a script.
#   GSC_TOOL=/path/to/gsc-tool.exe   (default: gsc-tool.exe on PATH)
#   MOD_DIR=/path/to/game            also copy them to <game>/t6mod_scripts (optional)
set -e
cd "$(dirname "$0")"
GSC_TOOL=${GSC_TOOL:-gsc-tool.exe}
rm -rf compiled
"$GSC_TOOL" -m comp -g t6 -s pc src | grep -v "^GSC Tool"
if [ -n "$MOD_DIR" ]; then
    rm -rf "$MOD_DIR/t6mod_scripts" && mkdir -p "$MOD_DIR/t6mod_scripts" && cp -r compiled/t6/* "$MOD_DIR/t6mod_scripts/"
    echo "copied to $MOD_DIR/t6mod_scripts"
fi
