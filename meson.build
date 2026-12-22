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

# The demo and the benchmark can also draw with OpenGL ES, to compare
gles = [dependency('egl', required: false), dependency('glesv2', required: false)]
have_gles = gles[0].found() and gles[1].found()
executable('etnablit-demo', 'tools/etnablit-demo.cpp', 'tools/display.cpp', 'tools/scene.cpp',
  'tools/player.cpp', 'tools/video.cpp',
  have_gles ? files('tools/gles.cpp') : [], cpp_args: have_gles ? ['-DHAVE_GLES'] : [],
  dependencies: have_gles ? gles : [], link_with: lib, include_directories: [public, private])
if have_gles
  executable('etnablit-bench', 'tools/etnablit-bench.cpp', 'tools/display.cpp',
    'tools/scene.cpp', 'tools/gles.cpp', dependencies: gles, link_with: lib,
    include_directories: [public, private])
endif

# need the GPU, so "meson test" does not run them
executable('test_gpu', 'tests/test_gpu.cpp', 'tests/reference.cpp', link_with: lib,
  include_directories: [public, private])
executable('test_fence', 'tests/test_fence.cpp', 'tools/display.cpp', link_with: lib,
  include_directories: [public, private, 'tools'])

# These run anywhere. Pass more time or a seed by hand: test_plan [seconds] [seed]
foreach name, extra : {
  'reference': [],
  'plan': [],
  'stream': ['tests/check_stream.cpp'],
}
  test(name, executable('test_' + name, 'tests/test_@0@.cpp'.format(name),
    'tests/reference.cpp', extra, link_with: lib, include_directories: [public, private]))
endforeach
