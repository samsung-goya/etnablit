# SPDX-License-Identifier: GPL-2.0-or-later
project('etnablit', 'cpp', version: '0.1.0', license: 'GPL-2.0-or-later',
  meson_version: '>=1.0',
  default_options: ['cpp_std=c++20', 'cpp_eh=none', 'cpp_rtti=false', 'warning_level=2',
                    'buildtype=release', 'default_library=static'])

public = include_directories('include')
private = include_directories('src', 'uapi')

lib = library('etnablit', 'src/api.cpp', 'src/device.cpp', 'src/emit.cpp',
  'src/format.cpp', 'src/plan.cpp', 'src/scale.cpp',
  include_directories: [public, private], install: true)
install_headers('include/etnablit.h')

executable('etnablit-info', 'tools/etnablit-info.cpp', link_with: lib,
  include_directories: [public, private], install: true)
# needs the GPU, so "meson test" does not run it
executable('test_gpu', 'tests/test_gpu.cpp', 'tests/reference.cpp', link_with: lib,
  include_directories: [public, private])

# These run anywhere. Pass more time or a seed by hand: test_plan [seconds] [seed]
foreach name, extra : {
  'reference': [],
  'plan': [],
  'stream': ['tests/check_stream.cpp'],
}
  test(name, executable('test_' + name, 'tests/test_@0@.cpp'.format(name),
    'tests/reference.cpp', extra, link_with: lib, include_directories: [public, private]))
endforeach
