project(
  'network-send',
  'c',
  version: '0.1.0',
  license: 'MIT',
  default_options: [
    'c_std=c11',
    'warning_level=3',
    'werror=false',
    'buildtype=release',
  ],
)

add_project_arguments('-D_GNU_SOURCE', '-Werror', language: 'c')

cc = meson.get_compiler('c')
lv2_include = include_directories('vendor/lv2/include')
pulse_include = include_directories('vendor/pulse')
x11_include = include_directories('vendor/x11', is_system: true)
source_include = include_directories('src')

pulse_dep = dependency('libpulse', version: '>= 14.0')
threads_dep = dependency('threads')
math_dep = cc.find_library('m', required: false)
x11_dep = cc.find_library('X11')
plugin_deps = [pulse_dep, threads_dep, math_dep]
plugin_include = [lv2_include, pulse_include, source_include]

sources = files(
  'src/ring.c',
  'src/sender.c',
  'src/network_send.c',
)

lv2dir = get_option('lv2dir')
if lv2dir == ''
  lv2dir = get_option('prefix') / get_option('libdir') / 'lv2'
endif

bundle_dir = lv2dir / 'network-send.lv2'

shared_library(
  'network-send',
  sources,
  name_prefix: '',
  include_directories: plugin_include,
  dependencies: plugin_deps,
  install: true,
  install_dir: bundle_dir,
)

shared_library(
  'network-send-ui',
  'src/ui_x11.c',
  name_prefix: '',
  include_directories: [lv2_include, source_include, x11_include],
  dependencies: [x11_dep],
  install: true,
  install_dir: bundle_dir,
)

install_data(
  'network-send.lv2/manifest.ttl',
  'network-send.lv2/network-send.ttl',
  'network-send.lv2/network-send-ui.ttl',
  install_dir: bundle_dir,
)

test_include = [lv2_include, pulse_include, source_include]

ring_test = executable(
  'test-ring',
  'test/test_ring.c',
  'src/ring.c',
  include_directories: test_include,
  dependencies: [threads_dep, math_dep],
)
test('ring', ring_test)

plugin_test = executable(
  'test-plugin',
  'test/test_plugin.c',
  sources,
  include_directories: test_include,
  dependencies: plugin_deps,
)
test('plugin', plugin_test)
