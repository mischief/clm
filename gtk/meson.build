# clm-gtk shares the frontends' helpers, in ../libclmfront.
# System includes, so warnings in GTK's own headers do not fail -Werror.
gtk_dep = dependency('gtk4', version: '>=4.12', required: get_option('gtk'),
  include_type: 'system')
adw_dep = dependency('libadwaita-1', version: '>=1.6',
  required: get_option('gtk'), include_type: 'system')

# clm-gtk needs the lua plugin layer, like the cli. Asked for outright, say
# so instead of quietly building nothing.
if get_option('gtk').enabled() and not have_lua
  error('-Dgtk=enabled needs lua support; -Dlua is disabled or not found')
endif

if have_lua and gtk_dep.found() and adw_dep.found()
  clm_gtk_exe = executable('clm-gtk',
    files('main.c', 'chat.c', 'mdview.c', 'uvsource.c'),
    install_rpath: clm_rpath,
    dependencies: [clmfront_dep, clmuv_dep, clmlua_dep, clmsession_dep,
      cjson_dep, gtk_dep, adw_dep, md_dep],
    include_directories: [clm_bin_inc, md_render_inc, clm_inc],
    c_args: clm_hardening_args,
    install: true,
  )
endif
