project('virtio-kbase', 'c',
  version : '0.1.0',
  default_options : [
    'c_std=gnu11',
    'warning_level=2',
    'optimization=2',
  ],
)

cc = meson.get_compiler('c')
threads_dep = dependency('threads')

inc = include_directories('include', 'src')

lib_srcs = files(
  'src/vkbase_arena.c',
  'src/vkbase_mali.c',
  'src/vkbase_submit.c',
  'src/vkbase_device.c',
  'src/vkbase_ccmd.c',
  'src/vkbase_events.c',
)

libvirtio_kbase = static_library('virtio_kbase',
  lib_srcs,
  include_directories : inc,
  dependencies : [threads_dep],
  install : true,
)

virtio_kbase_dep = declare_dependency(
  link_with : libvirtio_kbase,
  include_directories : include_directories('include'),
  dependencies : [threads_dep],
)

install_headers(
  'include/kbase_proto.h',
  'include/virtio_kbase.h',
  subdir : 'virtio-kbase',
)

pkg = import('pkgconfig')
pkg.generate(libvirtio_kbase,
  name : 'virtio-kbase',
  description : 'Mali kbase Native Context library for VirtIO-GPU',
  subdirs : 'virtio-kbase',
)

if get_option('hardware_tests')
  test_loopback = executable('test_mali_loopback',
    'tests/test_mali_loopback.c',
    include_directories : inc,
    dependencies : [virtio_kbase_dep],
  )

  test('mali_loopback', test_loopback, suite : 'hardware')
endif

if not meson.is_cross_build()
  test_dvfs = executable('test_dvfs', 'tests/test_dvfs.c',
    include_directories : inc, dependencies : [virtio_kbase_dep],
    link_args : ['-Wl,--wrap=connect', '-Wl,--wrap=clock_gettime'])
  test('dvfs', test_dvfs, suite : 'offline', timeout : 10)
  test_events = executable('test_csf_events', 'tests/test_csf_events.c',
    include_directories : inc, dependencies : [virtio_kbase_dep],
    link_args : ['-Wl,--wrap=ioctl'])
  test_submit = executable('test_submit', 'tests/test_submit.c',
    include_directories : inc, dependencies : [virtio_kbase_dep],
    link_args : ['-Wl,--wrap=ioctl', '-Wl,--wrap=open'])
  test_import = executable('test_dmabuf_import', 'tests/test_dmabuf_import.c',
    include_directories : inc, dependencies : [virtio_kbase_dep],
    link_args : ['-Wl,--wrap=ioctl'])
  test_fuzz = executable('test_ccmd_fuzz', 'tests/test_ccmd_fuzz.c',
    include_directories : inc, dependencies : [virtio_kbase_dep],
    link_args : ['-Wl,--wrap=ioctl'])
  test('dmabuf_import', test_import, suite : 'offline', timeout : 10)
  test('ccmd_fuzz', test_fuzz, suite : 'offline', timeout : 10)
  test('submit', test_submit, suite : 'offline', timeout : 10)
  test('csf_events', test_events, suite : 'offline', timeout : 10)
endif
