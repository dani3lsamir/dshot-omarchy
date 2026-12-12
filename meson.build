project('dshot-omarchy', 'c',
  version : '0.1.0',
  license : 'MIT',
  meson_version : '>= 1.0',
  default_options : ['c_std=gnu17', 'warning_level=2', 'buildtype=release', 'b_lto=true'])

# gtk4-layer-shell must come before libwayland-client in the link order.
layer_shell = dependency('gtk4-layer-shell-0')
gtk = dependency('gtk4', version : '>= 4.14')
json = dependency('json-glib-1.0')
wayland = dependency('wayland-client')
protocols_dir = dependency('wayland-protocols').get_variable('pkgdatadir')
scanner = find_program(dependency('wayland-scanner', native : true).get_variable('wayland_scanner'))

protocol_sources = []
foreach name : ['ext-foreign-toplevel-list-v1', 'ext-image-capture-source-v1', 'ext-image-copy-capture-v1']
  xml = protocols_dir / 'staging' / name.replace('-v1', '') / name + '.xml'
  protocol_sources += custom_target(name + '-header', input : xml, output : name + '-client-protocol.h',
    command : [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
  protocol_sources += custom_target(name + '-code', input : xml, output : name + '-protocol.c',
    command : [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
endforeach
m = meson.get_compiler('c').find_library('m')

geom = static_library('geom', 'src/geom.c', dependencies : m)

executable('dshot-omarchy', 'src/dshot.c', 'src/capture.c', protocol_sources,
  link_with : geom,
  dependencies : [layer_shell, gtk, json, wayland, m],
  c_args : ['-DDSHOT_VERSION="' + meson.project_version() + '"', '-Wno-unused-parameter'],
  install : true)

test('geom', executable('test-geom', 'tests/test_geom.c', link_with : geom, dependencies : m))

install_data('data/dshot-omarchy.desktop', install_dir : get_option('datadir') / 'applications')
install_data('data/dshot-omarchy.svg', install_dir : get_option('datadir') / 'icons/hicolor/scalable/apps')
install_data('data/dshot.lua', install_dir : get_option('datadir') / 'dshot-omarchy')
install_data('LICENSE', install_dir : get_option('datadir') / 'licenses/dshot-omarchy')
