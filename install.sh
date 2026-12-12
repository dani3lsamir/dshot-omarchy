#!/usr/bin/env bash
# Installs dshot-omarchy for the current user (no sudo): builds it, copies it to ~/.local and
# adds its Hyprland rule and keys. Everything it needs already ships with Omarchy.
#
#   ./install.sh                                   key: Super+Shift+D (other keys untouched)
#   ./install.sh --keys "PRINT" "SUPER + SHIFT + S" bind these keys to dshot instead
#   ./install.sh --no-keys                         no key at all (run dshot-omarchy yourself)
set -euo pipefail

KEYS=("SUPER + SHIFT + D")
while [ $# -gt 0 ]; do
  case "$1" in
    --keys) shift; KEYS=(); while [ $# -gt 0 ] && [[ "$1" != --* ]]; do KEYS+=("$1"); shift; done; continue ;;
    --no-keys) KEYS=() ;;
    -h|--help) sed -n '2,8p' "$0"; exit 0 ;;
    *) echo "Unknown option: $1" >&2; exit 2 ;;
  esac
  shift
done

SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PREFIX="$HOME/.local"
CONFIG="${XDG_CONFIG_HOME:-$HOME/.config}"
HYPR="$CONFIG/hypr"
MODULE="$HYPR/dshot.lua"
# pcall: if dshot.lua is ever missing or broken, Hyprland ignores it instead of reporting an error.
REQUIRE='pcall(require, "hypr.dshot")  -- dshot-omarchy (install.sh)'
STATE="${XDG_DATA_HOME:-$HOME/.local/share}/dshot-omarchy"

say() { printf '\033[1m==> %s\033[0m\n' "$*"; }

missing=()
for p in wayland wayland-protocols cairo pango glib2 json-glib libxkbcommon meson gcc wl-clipboard tesseract tesseract-data-eng tesseract-data-spa; do
  pacman -Q "$p" >/dev/null 2>&1 || missing+=("$p")
done
if [ ${#missing[@]} -gt 0 ]; then
  echo "Missing packages: ${missing[*]}" >&2
  echo "Install them with: sudo pacman -S --needed ${missing[*]}" >&2
  exit 1
fi

say "Building"
meson setup "$SRC/build" "$SRC" --prefix="$PREFIX" --buildtype=release --wipe >/dev/null 2>&1 \
  || meson setup "$SRC/build" "$SRC" --prefix="$PREFIX" --buildtype=release >/dev/null
meson compile -C "$SRC/build" >/dev/null
meson test -C "$SRC/build" --print-errorlogs >/dev/null

say "Installing to $PREFIX"
meson install -C "$SRC/build" --quiet
mkdir -p "$STATE"
cp "$SRC/build/meson-logs/install-log.txt" "$STATE/installed-files.txt"
cp "$SRC/uninstall.sh" "$STATE/uninstall.sh"
chmod +x "$STATE/uninstall.sh"
command -v update-desktop-database >/dev/null && update-desktop-database -q "$PREFIX/share/applications" 2>/dev/null || true

if [ -f "$HYPR/hyprland.lua" ]; then
  say "Hyprland: overlay rule${KEYS:+ and key(s): ${KEYS[*]}}"
  {
    echo "-- dshot-omarchy (written by install.sh; removed by ~/.local/share/dshot-omarchy/uninstall.sh)."
    echo "-- The capture shows a frozen frame: it must appear at once, without animation."
    echo 'hl.layer_rule({ match = { namespace = "^dshot$" }, no_anim = true, animation = "none" })'
    for k in "${KEYS[@]}"; do
      echo "o.rebind(\"$k\", \"Screenshot (dshot)\", \"$PREFIX/bin/dshot-omarchy\")"
    done
  } > "$MODULE"
  if ! grep -qxF "$REQUIRE" "$HYPR/hyprland.lua"; then
    [ -f "$STATE/hyprland.lua.before-dshot" ] || cp "$HYPR/hyprland.lua" "$STATE/hyprland.lua.before-dshot"
    sed -i '/^require("hypr\.dshot")/d; /^pcall(require, "hypr\.dshot")/d' "$HYPR/hyprland.lua"  # older form
    [ -n "$(tail -c1 "$HYPR/hyprland.lua")" ] && echo >> "$HYPR/hyprland.lua"
    printf '%s\n' "$REQUIRE" >> "$HYPR/hyprland.lua"
  fi
  hyprctl reload >/dev/null 2>&1 || true
  errors="$(hyprctl configerrors 2>/dev/null | grep -v '^$' || true)"
  if [ -n "$errors" ]; then
    echo "Hyprland reports configuration errors:" >&2
    echo "$errors" >&2
  fi
fi

echo
echo "Done. Screenshot with: ${KEYS[*]:-dshot-omarchy}"
echo "Uninstall: $STATE/uninstall.sh"
