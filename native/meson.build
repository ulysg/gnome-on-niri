project('niri-panel-native', 'c',
  version: '0.1.0',
  meson_version: '>= 1.3.0',
  license: 'GPL-2.0-or-later',
)

gnome = import('gnome')

glib_dep = dependency('glib-2.0')
gobject_dep = dependency('gobject-2.0')
gio_dep = dependency('gio-2.0')
clutter_dep = dependency('mutter-clutter-51', version: '>= 51.0')
cogl_dep = dependency('mutter-cogl-51', version: '>= 51.0')
mtk_dep = dependency('mutter-mtk-51', version: '>= 51.0')
wayland_client_dep = dependency('wayland-client')
xkbcommon_dep = dependency('xkbcommon')
wayland_protocols_dep = dependency('wayland-protocols')

wayland_scanner = find_program('wayland-scanner')
protocol_xml = files('protocols/wlr-layer-shell-unstable-v1.xml')
xdg_shell_xml = wayland_protocols_dep.get_variable('pkgdatadir') / 'stable/xdg-shell/xdg-shell.xml'

protocol_header = custom_target('wlr-layer-shell-client-header',
  input: protocol_xml,
  output: 'wlr-layer-shell-unstable-v1-client-protocol.h',
  command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
)

protocol_code = custom_target('wlr-layer-shell-protocol-code',
  input: protocol_xml,
  output: 'wlr-layer-shell-unstable-v1-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
)

xdg_shell_code = custom_target('xdg-shell-protocol-code',
  input: xdg_shell_xml,
  output: 'xdg-shell-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
)

niri_sources = [
  'niri-capture.c',
  'niri-presenter.c',
  'niri-wayland.c',
]

niri_lib = shared_library('niri-panel',
  niri_sources + [protocol_header, protocol_code, xdg_shell_code],
  include_directories: include_directories('.'),
  dependencies: [
    glib_dep,
    gobject_dep,
    gio_dep,
    clutter_dep,
    cogl_dep,
    mtk_dep,
    wayland_client_dep,
    xkbcommon_dep,
  ],
  c_args: [
    '-D_GNU_SOURCE',
    '-DG_LOG_DOMAIN="NiriPanel"',
  ],
  install: false,
)

shared_library('niri-panel-dbus',
  ['niri-panel-dbus.c'],
  dependencies: [glib_dep, gobject_dep, gio_dep],
  install: false,
)

gnome.generate_gir(niri_lib,
  sources: [files('niri-panel.h')],
  namespace: 'Niri',
  nsversion: '1.0',
  identifier_prefix: 'niri_',
  symbol_prefix: 'niri_',
  includes: [
    'GLib-2.0',
    'GObject-2.0',
    'Gio-2.0',
  ],
  extra_args: [
    '--quiet',
    '--c-include=niri-panel.h',
  ],
  dependencies: [
    glib_dep,
    gobject_dep,
    gio_dep,
    clutter_dep,
    cogl_dep,
    mtk_dep,
    wayland_client_dep,
    xkbcommon_dep,
  ],
  install: false,
)
