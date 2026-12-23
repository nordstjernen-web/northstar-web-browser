project(
  'quickjs',
  'c',
  version: files('VERSION'),
  license: 'MIT',
  default_options: [
    'c_std=gnu11',
    'warning_level=0',
    'werror=false',
  ],
  meson_version: '>=1.0',
)

cc = meson.get_compiler('c')

quickjs_c_args = [
  '-D_GNU_SOURCE',
  '-DCONFIG_VERSION="@0@"'.format(meson.project_version()),
]
# -fno-strict-aliasing: the reference-count header is read through more
# than one struct type, which GCC's LTO at -O3 miscompiles; the top-level
# meson.build has the whole account.
quickjs_c_args += cc.get_supported_arguments(['-fwrapv', '-w', '-fno-strict-aliasing'])
if host_machine.system() == 'windows'
  quickjs_c_args += ['-D__USE_MINGW_ANSI_STDIO']
endif

# Not the threads dependency on Windows: it puts -pthread on the link line,
# which clang's MinGW driver drops unclaimed and -Werror then rejects under
# LTO. The MinGW toolchain links winpthreads without it.
quickjs_deps = [cc.find_library('m', required: false)]
if host_machine.system() != 'windows'
  quickjs_deps += dependency('threads')
endif

# Atomics on 64-bit integers are calls into libatomic where the CPU has no
# 8-byte compare-and-swap, such as an 80486.
if not cc.links('''
    static unsigned long long v;
    int main(void) { return (int)__atomic_fetch_add(&v, 1, __ATOMIC_SEQ_CST); }
    ''', name: '64-bit atomics without libatomic')
  # The shared one first: OpenSSL loads it, and glibc refuses to start a
  # program that has a static copy as well.
  atomic_dep = cc.find_library('atomic', static: false, required: false)
  if not atomic_dep.found()
    atomic_dep = cc.find_library('atomic', required: false)
  endif
  quickjs_deps += atomic_dep
endif

quickjs_lib = static_library(
  'quickjs',
  'quickjs.c',
  'dtoa.c',
  'libregexp.c',
  'libunicode.c',
  'cutils.c',
  c_args: quickjs_c_args,
  dependencies: quickjs_deps,
)

quickjs_dep = declare_dependency(
  link_with: quickjs_lib,
  include_directories: include_directories('.', is_system: true),
  dependencies: quickjs_deps,
)

meson.override_dependency('quickjs', quickjs_dep)
