project('luneos-imsd', 'c',
  version : '0.1.0',
  license : 'Apache-2.0',
  meson_version : '>= 0.60',
  default_options : ['c_std=gnu11', 'warning_level=2', 'buildtype=debugoptimized'])

add_project_arguments('-DIMSD_VERSION="@0@"'.format(meson.project_version()),
                      '-DG_LOG_DOMAIN="luneos-imsd"', language : 'c')

glib = dependency('glib-2.0', version : '>= 2.66')
gio = dependency('gio-2.0')
giounix = dependency('gio-unix-2.0')
osip = dependency('libosip2')

core = static_library('imsdcore', 'src/auth.c', 'src/env.c',
  dependencies : [glib, gio])

executable('luneos-imsd',
  'src/main.c', 'src/ofono.c', 'src/reg.c', 'src/transport.c', 'src/xfrm.c',
  link_with : core,
  dependencies : [glib, gio, giounix, osip],
  install : true,
  install_dir : get_option('sbindir'))

install_data('data/org.webosports.Ims.conf',
  install_dir : get_option('datadir') / 'dbus-1' / 'system.d')
install_data('data/luneos-imsd.service',
  install_dir : get_option('prefix') / 'lib' / 'systemd' / 'system')

test_auth = executable('test-auth', 'tests/test-auth.c',
  link_with : core, dependencies : [glib, gio],
  include_directories : include_directories('src'))
test('auth', test_auth)
