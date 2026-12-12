# dshot-omarchy

Captura de pantalla al estilo Lightshot, hecha para **Omarchy (Arch + Hyprland)**. Programa nativo en C
**sin toolkit**: ni GTK ni Qt ni Python. Habla directo con Hyprland (Wayland + layer-shell) y dibuja todo a
mano con cairo. Sin bandeja ni proceso residente: se abre con una tecla, haces la captura, la anotas encima y
se cierra.

En un portátil con Omarchy aparece en ~75 ms (Omasnap: ~170 ms) y usa ~41 MB de RAM (Omasnap: ~74 MB).

*Lightshot-style screenshot, annotation and OCR for Omarchy. Native C, no toolkit: Wayland + cairo.*

## Qué hace

- **Selección inteligente**: arrastra una región, haz clic en una ventana para tomarla entera, o clic en un
  espacio vacío para el monitor completo.
- **Anotar sobre la captura**, sin abrir otro editor: rectángulo, flecha, lápiz y texto (con tildes y ñ), en
  rojo, azul, verde, amarillo o blanco, y deshacer.
- **Copiar** la imagen al portapapeles (Ctrl+C o Enter), **guardar** un PNG (Ctrl+S) o **copiar el texto**
  de la imagen con OCR en español e inglés (O).
- Ajusta la región con los 8 tiradores; el tamaño real en píxeles se ve encima.
- Colores y fuente del **tema actual de Omarchy** (`~/.local/state/omarchy/current/theme/colors.toml`).
- Captura solo el monitor activo (también girado), dentro del propio proceso con `ext-image-copy-capture`
  (como Omasnap); `grim` solo como respaldo (si el compositor no responde en 0,3 s).
  `DSHOT_ALL_MONITORS=1` cubre todos los monitores.
- Volver a pulsar la tecla con la captura abierta la cierra.

## Teclas

| Tecla | Acción |
|---|---|
| R · A · P · T | Rectángulo · flecha · lápiz · texto |
| C | Cambiar color |
| Ctrl+Z | Deshacer |
| Ctrl+C · Enter | Copiar imagen y cerrar |
| Ctrl+S | Guardar PNG y cerrar |
| O | Copiar el texto (OCR) y cerrar |
| Clic derecho | Terminar texto · quitar región · cerrar |
| Esc | Terminar texto · cerrar |

Las capturas se guardan en `$OMARCHY_SCREENSHOT_DIR` si existe, si no en `~/Pictures/Screenshots`.
El OCR usa `$OMARCHY_OCR_LANGS` (por defecto `spa+eng`).

## Instalar

Todo lo que necesita ya viene con Omarchy (wayland, cairo, pango, json-glib, libxkbcommon, wl-clipboard,
tesseract).

```sh
git clone https://github.com/dani3lsamir/dshot-omarchy.git
cd dshot-omarchy
./install.sh                                   # tecla Super+Shift+D; Omasnap queda igual
./install.sh --keys "PRINT" "SUPER + SHIFT + S"  # o reemplaza esas teclas
```

Instala en `~/.local` (sin sudo), escribe `~/.config/hypr/dshot.lua` (regla sin animación + tecla) y añade
una línea protegida `pcall(require, "hypr.dshot")` a `hyprland.lua` (si el módulo falta o falla, Hyprland lo ignora). Desinstalar:
`~/.local/share/dshot-omarchy/uninstall.sh` (deja `hyprland.lua` como estaba).

Como paquete de Arch: `makepkg -si` con el `PKGBUILD` del repo.

## Compilar y probar

```sh
meson setup build && meson compile -C build && meson test -C build
```

Para desarrollo: `DSHOT_TIMING=1` imprime los tiempos de arranque; `DSHOT_GRIM=1` fuerza la captura con grim;
`DSHOT_SELFTEST=1` recorre la selección y el dibujo sin ratón (pruebas).

`protocols/wlr-layer-shell-unstable-v1.xml` viene de wlr-protocols (licencia propia, incluida en el archivo).

## Licencia

MIT.
