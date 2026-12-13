#!/usr/bin/env bash
# Removes omashot installed by install.sh: its files in ~/.local, its Hyprland module and
# the one require line it added. Omasnap and your other bindings are left as they were.
set -uo pipefail

CONFIG="${XDG_CONFIG_HOME:-$HOME/.config}"
HYPR="$CONFIG/hypr"
STATE="${XDG_DATA_HOME:-$HOME/.local/share}/omashot"

if [ -f "$STATE/installed-files.txt" ]; then
  grep -v '^#' "$STATE/installed-files.txt" | while read -r f; do
    case "$f" in "$HOME"/.local/*) rm -f "$f" ;; esac
  done
fi
rm -f "$HYPR/omashot.lua"
if [ -f "$HYPR/hyprland.lua" ]; then
  sed -i '/^require("hypr\.omashot")/d; /^pcall(require, "hypr\.omashot")/d' "$HYPR/hyprland.lua"
fi
command -v hyprctl >/dev/null && hyprctl reload >/dev/null 2>&1
rm -rf "$STATE"
echo "omashot uninstalled."
