project('dshot-omarchy', 'c',
  version : '0.2.0',
  license : 'MIT',
  meson_version : '>= 1.0',
  default_options : ['c_std=gnu17', 'warning_level=2', 'buildtype=release', 'b_lto=true'])

# No toolkit: Wayland, cairo/pango for drawing, xkbcommon for the keyboard.
wayland = dependency('wayland-client')
cairo = dependency('cairo')
pangocairo = dependency('pangocairo')
gio = dependency('gio-unix-2.0')
json = dependency('json-glib-1.0')
xkb = dependency('xkbcommon')
m = meson.get_compiler('c').find_library('m')

wp = dependency('wayland-protocols').get_variable('pkgdatadir')
scanner = find_program(dependency('wayland-scanner', native : true).get_variable('wayland_scanner'))
protocols = {
  'wlr-layer-shell-unstable-v1' : meson.current_source_dir() / 'protocols/wlr-layer-shell-unstable-v1.xml',
  'xdg-shell' : wp / 'stable/xdg-shell/xdg-shell.xml',
  'viewporter' : wp / 'stable/viewporter/viewporter.xml',
  'tablet-v2' : wp / 'stable/tablet/tablet-v2.xml',
  'cursor-shape-v1' : wp / 'staging/cursor-shape/cursor-shape-v1.xml',
  'fractional-scale-v1' : wp / 'staging/fractional-scale/fractional-scale-v1.xml',
  'ext-foreign-toplevel-list-v1' : wp / 'staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml',
  'ext-image-capture-source-v1' : wp / 'staging/ext-image-capture-source/ext-image-capture-source-v1.xml',
  'ext-image-copy-capture-v1' : wp / 'staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml',
}
protocol_sources = []
foreach name, xml : protocols
  protocol_sources += custom_target(name + '-header', input : xml, output : name + '-client-protocol.h',
    command : [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
  protocol_sources += custom_target(name + '-code', input : xml, output : name + '-protocol.c',
    command : [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
endforeach

geom = static_library('geom', 'src/geom.c', dependencies : m)

executable('dshot-omarchy', 'src/dshot.c', 'src/capture.c', protocol_sources,
  link_with : geom,
  dependencies : [wayland, cairo, pangocairo, gio, json, xkb, m],
  c_args : ['-DDSHOT_VERSION="' + meson.project_version() + '"', '-Wno-unused-parameter'],
  install : true)

test('geom', executable('test-geom', 'tests/test_geom.c', link_with : geom, dependencies : m))

install_data('data/dshot-omarchy.desktop', install_dir : get_option('datadir') / 'applications')
install_data('data/dshot-omarchy.svg', install_dir : get_option('datadir') / 'icons/hicolor/scalable/apps')
install_data('data/dshot.lua', install_dir : get_option('datadir') / 'dshot-omarchy')
install_data('LICENSE', install_dir : get_option('datadir') / 'licenses/dshot-omarchy')
