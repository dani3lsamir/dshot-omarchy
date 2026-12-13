<p align="center"><img src="assets/logo.svg" width="96" alt="omashot"></p>

# omashot

Lightshot-style screenshot, annotation and OCR, made for **Omarchy (Arch + Hyprland)**. A native C program
with **no toolkit**: no GTK, no Qt, no Python. It talks to Hyprland directly (Wayland + layer-shell) and draws
everything by hand with cairo. No tray and nothing running in the background: press a key, take the shot,
mark it up in place, and it closes.

On an Omarchy laptop it appears in ~75 ms (Omasnap: ~170 ms) and uses ~41 MB of RAM (Omasnap: ~74 MB).

![omashot: a selection with a rectangle, an arrow and the toolbar](assets/screenshot.png)

## What it does

- **Smart selection**: drag a region, click a window to take it whole, or click empty space for the whole
  monitor.
- **Mark up the shot in place**, no separate editor: rectangle, arrow, pen and text (accents and ñ work), in
  red, blue, green, yellow or white, with undo.
- **Copy** the image to the clipboard (Ctrl+C or Enter), **save** a PNG (Ctrl+S), or **copy the text** in the
  image with OCR, Spanish and English (O).
- Adjust the region with its 8 handles; its real size in pixels is shown above it.
- Colors follow the **current Omarchy theme** (`~/.local/state/omarchy/current/theme/colors.toml`).
- Captures only the active monitor (rotated monitors too), in process with `ext-image-copy-capture`, like
  Omasnap; `grim` is only a fallback (if the compositor gives no frame within 0.3 s).
  `OMASHOT_ALL_MONITORS=1` covers every monitor.
- Pressing the key again while a capture is open closes it.

## Keys

| Key | Action |
|---|---|
| R · A · P · T | Rectangle · arrow · pen · text |
| C | Next color |
| Ctrl+Z | Undo |
| Ctrl+C · Enter | Copy the image and close |
| Ctrl+S | Save a PNG and close |
| O | Copy the text (OCR) and close |
| Right click | Finish text · clear the region · close |
| Esc | Finish text · close |

Screenshots are saved to `$OMARCHY_SCREENSHOT_DIR` if set, otherwise `~/Pictures/Screenshots`.
OCR uses `$OMARCHY_OCR_LANGS` (default `spa+eng`).

## Install

Everything it needs already ships with Omarchy (wayland, cairo, pango, json-glib, libxkbcommon,
wl-clipboard, tesseract).

```sh
git clone https://github.com/dani3lsamir/omashot.git
cd omashot
./install.sh                                                          # key: Super+Shift+D
./install.sh --keys "PRINT" "SUPER + SHIFT + S"   # or take over the screenshot keys
```

It installs to `~/.local` (no sudo), writes `~/.config/hypr/omashot.lua` (overlay rule without animation, and
the keys) and adds one guarded line `pcall(require, "hypr.omashot")` to `hyprland.lua` (if the module is
missing or broken, Hyprland ignores it). Uninstall: `~/.local/share/omashot/uninstall.sh` (leaves
`hyprland.lua` as it was).

As an Arch package: `makepkg -si` with the repo's `PKGBUILD`.

## Build and test

```sh
meson setup build && meson compile -C build && meson test -C build
```

For development: `OMASHOT_TIMING=1` prints startup timings; `OMASHOT_GRIM=1` forces capture with grim;
`OMASHOT_SELFTEST=1` drives the selection and drawing without a mouse (tests).

`protocols/wlr-layer-shell-unstable-v1.xml` comes from wlr-protocols (its own license, included in the file).

## License

MIT.
