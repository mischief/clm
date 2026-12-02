# SPDX-License-Identifier: ISC
#
# ncursesw for static builds. ncurses has no meson port, so this runs its
# own configure and make through the external_project module. It works
# native and cross; the cross target comes from the cross file.
project('ncurses', 'c', version: '6.5', meson_version: '>=1.4')

add_languages('c', native: true)
ep = import('unstable-external_project')
cc = meson.get_compiler('c')
build_cc = meson.get_compiler('c', native: true)

env = environment()
# The terminal that runs the build must not pick the terminfo tree.
env.unset('TERMINFO')
env.unset('TERMINFO_DIRS')
# zig cc has no ar of its own name for configure to find.
if cc.cmd_array()[0].endswith('zig')
  env.set('AR', 'zig ar')
  env.set('RANLIB', 'zig ranlib')
endif

# --build names the build machine, so ncurses builds its helper programs
# with build_cc even when the target is the same cpu.
build_triplet = run_command(build_cc.cmd_array(), '-dumpmachine',
  check: true).stdout().strip()

# --with-install-prefix: the Makefiles set DESTDIR themselves and ignore
#   the one external_project puts in the environment.
# CFLAGS -fPIC: a static PIE link rejects non-PIC relocations.
# --with-fallbacks: a target with no terminfo database still needs an
#   entry, or the TUI stops at startup whatever TERM says.
# --disable-db-install: the program reads the database of the system it
#   runs on; the build does not need to make one.
proj = ep.add_project('configure',
  configure_options: [
    '--prefix=@PREFIX@',
    '--libdir=@PREFIX@/@LIBDIR@',
    '--includedir=@PREFIX@/@INCLUDEDIR@',
    '--build=' + build_triplet,
    '--with-build-cc=' + ' '.join(build_cc.cmd_array()),
    '--with-install-prefix=' + meson.current_build_dir() / 'dist',
    '--without-shared',
    '--with-normal',
    '--without-debug',
    'CFLAGS=-fPIC -O2',
    '--enable-widec',
    '--without-cxx',
    '--without-cxx-binding',
    '--without-ada',
    '--without-manpages',
    '--without-progs',
    '--without-tests',
    '--disable-stripping',
    '--disable-db-install',
    '--without-pkg-config',
    '--with-default-terminfo-dir=/usr/share/terminfo',
    '--with-fallbacks=ansi,dumb,linux,screen,screen-256color,vt100,vt220,' +
      'xterm,xterm-color,xterm-256color',
  ],
  env: env,
)

# The headers include each other as <ncursesw/...>, and programs include
# <curses.h>: both directories go on the include path.
ncursesw_dep = declare_dependency(dependencies: [
  proj.dependency('ncursesw', subdir: 'ncursesw'),
  proj.dependency('ncursesw'),
])
meson.override_dependency('ncursesw', ncursesw_dep)
