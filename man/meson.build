mandoc = find_program('mandoc', required: false)

man_pages = files(
  'clm.1',
  'clm_agent.3',
  'clm_history_init.3',
  'clm_host.3',
  'clm_lua_env_new.3',
  'clm_mcp_connect.3',
  'clm_peer_start.3',
  'clm_session_open.3',
  'clm_tool_add.3',
  'clm_tools_register_shell.3',
  'clm-config.5',
  'clm-session.5',
  'clm-tool.5',
)
install_man(man_pages)

# Doc coverage: every exported clm_* symbol in libclm has a .Fn/.Fo entry
# in some man/*.3 page. A test, so a new function without a page fails
# `meson test`; `ninja -C build check-docs` runs it alone. It reads
# `nm -D`, so it needs the shared libclm.so, not a static archive.
if mandoc.found() and not want_static
  check_docs = find_program('check-docs.sh')
  run_target('check-docs',
    command: [check_docs, clm_lib.full_path(), meson.current_source_dir()],
  )
  if get_option('tests')
    test('doc-coverage', check_docs,
      args: [clm_lib.full_path(), meson.current_source_dir()],
      depends: clm_lib,
      suite: 'docs',
    )
    test('man-lint', mandoc,
      args: ['-Tlint', '-Wwarning'] + man_pages,
      suite: 'docs',
    )
  endif
endif

# Header doc coverage: every CLM_API function in an installed header has a
# .Fn/.Fo entry. It reads the headers, so it covers the static archives
# and static builds too.
if get_option('tests')
  test('header-doc-coverage', find_program('check-header-docs.sh'),
    args: [meson.current_source_dir()] + clm_public_headers,
    suite: 'docs',
  )
endif

# Committed markdown mirrors of the man pages, in ../docs/, generated via
# mandoc's own "-T markdown" mode (not pandoc -- see docs-sync.sh's
# comment). `ninja -C build docs-sync`, then git add the changed files in
# docs/ (they're real, tracked, generated-but-committed output, same as
# e.g. a vendored lockfile -- not a build artifact to .gitignore).
if mandoc.found()
  run_target('docs-sync',
    command: [find_program('docs-sync.sh'),
      mandoc, meson.current_source_dir(),
      meson.current_source_dir() / '../docs'],
  )
endif
