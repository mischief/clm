# -Wframe-larger-than (meson.build) is meant to catch a real library/frontend
# function with an unreasonably large stack frame. In test drivers it just
# fires on inlining artifacts instead: at -O2, GCC/clang can inline several
# independent, individually-small test helpers into one caller (every
# test_*() into main(), a canned-response builder into its one call site,
# etc.), and the combined frame trips the limit even though none of the
# actual functions involved are a problem. Not worth restructuring test-only
# code around (no attributes/pragmas needed either -- this is scoped to the
# test targets below, so it doesn't loosen the check anywhere real).
# Layered on top of clm_hardening_args so tests are subject to the same
# -Werror + extra-warning set as production code; only -Wframe-larger-than
# is relaxed.
# Probe the "=" form: meson before 1.10 tests a -Wno-X flag by pairing it
# with a bare -Wframe-larger-than, which GCC rejects, so the suppression is
# silently dropped and the test targets keep the limit.
test_cflags = []
if cc.has_argument('-Wframe-larger-than=2048')
  test_cflags += ['-Wno-frame-larger-than']
endif
test_hardening_args = clm_test_base_args + test_cflags

# Tiny TAP 13 harness shared by C test binaries. It intentionally has no
# production dependency or install target.
tap_inc = include_directories('../libtap')
tap_src = files('../libtap/tap.c')

test_tap = executable('test_tap',
  files('test_tap.c') + tap_src,
  include_directories: [tap_inc],
  c_args: test_hardening_args,
)
test('tap', test_tap, protocol: 'tap')

# Uses the uv host (clm_host_uv) + shell_exec, so it links the uv layer.
test_agent = executable('test_agent',
  files('test_agent.c', 'canned.c', '../libclm/props.c', '../libclm/history.c', '../libclm/image.c', '../libclm/models_list.c', '../libclm/text_clean.c') + tap_src,
  dependencies: [clmuv_dep],
  include_directories: [tap_inc, include_directories('.'), clm_inc, include_directories('../include')],
  c_args: test_hardening_args,
)
test('agent', test_agent, protocol: 'tap')

test_image = executable('test_image',
  files('test_image.c', '../libclm/image.c', '../libclm/files.c') + tap_src,
  dependencies: [cjson_dep],
  include_directories: [tap_inc, clm_inc, include_directories('../include')],
  c_args: test_hardening_args,
)
test('image', test_image, protocol: 'tap')

test_ratelimit = executable('test_ratelimit',
  files('test_ratelimit.c', '../libclm/ratelimit.c') + tap_src,
  include_directories: [tap_inc, clm_inc, include_directories('../include')],
  c_args: test_hardening_args,
)
test('ratelimit', test_ratelimit, protocol: 'tap')

# Subscription OAuth crypto (PKCE / SHA-256 / base64url). Only built when
# the oauth feature is enabled; depends on curl + cJSON like libclmfront/oauth.c.
if get_option('oauth').allowed()
  test_oauth = executable('test_oauth',
    files('test_oauth.c'),
    dependencies: [cjson_dep, dependency('libcurl'), dependency('threads')],
    include_directories: [clmfront_inc, clm_inc,
      include_directories('../include')],
    c_args: test_hardening_args,
  )
  test('oauth', test_oauth)
endif

# Child processes: the library under the shell, bg and monitor tools.
test_proc = executable('test_proc',
  files('test_proc.c') + tap_src,
  dependencies: [clmuv_dep],
  include_directories: [tap_inc],
  c_args: test_hardening_args,
)
test('proc', test_proc, protocol: 'tap')

# Peer socket delivery uses the uv host and a plain client socket.
test_peer = executable('test_peer',
  files('test_peer.c') + tap_src,
  dependencies: [clmuv_dep],
  include_directories: [tap_inc, include_directories('.'), clm_inc, include_directories('../include')],
  c_args: test_hardening_args,
)
test('peer', test_peer, protocol: 'tap')

# The frontends' exit path: teardown schedules uv closes, and the drain in
# libclmfront/loop_drain.h is what settles them.
test_drain = executable('test_drain',
  files('test_drain.c', 'canned.c') + tap_src,
  dependencies: [clmuv_dep],
  include_directories: [tap_inc, include_directories('.'), clmfront_inc, clm_inc, include_directories('../include')],
  c_args: test_hardening_args,
)
test('drain', test_drain, protocol: 'tap')

# mcp transport regressions use the uv host plus the local canned http server.
test_mcp = executable('test_mcp',
  files('test_mcp.c', 'canned.c') + tap_src,
  dependencies: [clmuv_dep],
  include_directories: [tap_inc, include_directories('.'), clm_inc, include_directories('../include')],
  c_args: test_hardening_args,
)
test('mcp', test_mcp, protocol: 'tap')

# compile the mcp client against a delayed http stub so teardown can settle
# each cancelled request after clm_mcp_client_free returns.
test_mcp_client = executable('test_mcp_client',
  files('test_mcp_client.c', '../libclmuv/mcp_client.c') + tap_src + clm_core_src + [version_h],
  dependencies: clmuv_deps,
  include_directories: [tap_inc, clm_lib_inc, clm_inc, include_directories('../include')],
  c_args: ['-DCLM_BUILDING'] + clm_hardening_args + test_cflags,
)
test('mcp_client', test_mcp_client, protocol: 'tap')

# the callback lifetime test runs itself as a stdio server, lets that server
# exit after one handshake, and verifies status callbacks across the restart.
test_mcp_ready = executable('test_mcp_ready',
  files('test_mcp_ready.c') + tap_src,
  dependencies: [clmuv_dep],
  include_directories: [tap_inc, clm_inc, include_directories('../include')],
  c_args: test_hardening_args,
)
test('mcp_ready', test_mcp_ready, protocol: 'tap', timeout: 15)

# malformed urls complete in curl's initial socket action. this checks that
# completion does not publish a dead cancellation handle.
test_http_async = executable('test_http_async',
  files('test_http_async.c', 'canned.c') + tap_src,
  dependencies: [clmuv_dep],
  include_directories: [tap_inc, clm_inc, include_directories('../include')],
  c_args: test_hardening_args,
)
test('http_async', test_http_async, protocol: 'tap')

# response accounting is pure and uses tiny limits so overflow and cap tests
# do not need a server or large allocations.
test_http_response_buffer = executable('test_http_response_buffer',
  files('test_http_response_buffer.c',
    '../libclmuv/http_response_buffer.c') + tap_src,
  include_directories: [tap_inc, include_directories('../libclmuv'),
    include_directories('..')],
  c_args: test_hardening_args,
)
test('http_response_buffer', test_http_response_buffer, protocol: 'tap')

# Session persistence test: pure (no network, no loop). Compiles history.c
# and session.c directly, same pattern as test_agent, so internals are
# reachable without going through the shared library's export list.
test_session = executable('test_session',
  files('test_session.c', '../libclm/history.c', '../libclm/image.c', '../libclm/log.c', '../libclmsession/session.c') + tap_src,
  dependencies: [cjson_dep],
  include_directories: [tap_inc, include_directories('.'), clm_inc,
    include_directories('../include'), include_directories('../libclmsession')],
  c_args: test_hardening_args,
)
test('session', test_session, protocol: 'tap')

# Lua plugin test: loads plugins from ../plugins/ and verifies tool dispatch.
# Builds a clm_host_uv, so it links the uv layer too. Only built when
# have_lua (src/meson.build) -- clmlua_dep, needed for clm_lua_env_new etc,
# only exists in that case (../libclmlua's own lua_dep.found() guard). No more
# CLM_LUA-guarded skip-stub main() in the .c file: the target itself is now
# the seam, not a preprocessor branch inside it.
if have_lua
  test_lua = executable('test_lua_plugin',
    files('test_lua_plugin.c', 'canned.c') + tap_src,
    dependencies: [clmuv_dep, clmlua_dep],
    include_directories: [tap_inc, clm_inc, include_directories('../include'),
      clmfront_inc],
    c_args: test_hardening_args,
  )
  test('lua_plugin', test_lua, protocol: 'tap', workdir: meson.project_source_root())
endif

# TUI test harness: a Lua interpreter with a pty module and the canned
# completions server built in, so the end-to-end TUI tests need nothing
# installed beyond what clm already builds against. Only built when have_lua,
# same as the clm desktop binary it drives.
if have_lua
  tui_harness = executable('tui_harness',
    files('tui/harness.c', 'tui/mock_server.c',
      '../libclmlua/lua_json.c'),
    dependencies: [lua_dep, clmuv_deps],
    include_directories: [include_directories('tui'),
      include_directories('..')],
    c_args: test_hardening_args,
  )
endif

# md_render unit test: pure, links only the internal md_render static library
# (no ncurses, no libclm), so the markdown-to-runs logic is tested in isolation.
test_md = executable('test_md',
  files('test_md.c') + tap_src,
  link_with: [md_render_lib],
  # md_render allocates through clm_af_* under -Dalloc_fail.
  dependencies: get_option('alloc_fail') ? [clm_dep] : [],
  include_directories: [tap_inc, md_render_inc],
  c_args: ['-D_XOPEN_SOURCE=700'], # wcwidth(3) is XSI
)
test('md', test_md, protocol: 'tap', suite: 'md')

# End-to-end TUI test: drives the real clm binary on a pty against the
# built-in mock server, rendering its output through the Lua terminal
# emulator. clm_exe and tui_harness both only exist when have_lua
# (src/meson.build) -- the desktop binary requires the clmlua archive -- so
# these are skipped under -Dlua=disabled rather than referencing targets that
# were never built.
if have_lua
  lua_binding = executable('lua_binding',
    files('lua_binding.c', 'tui/mock_server.c', '../lua/clm_lua.c'),
    dependencies: [dependency('threads'), lua_dep, clmuv_deps, clm_dep,
      clmlua_dep, clmuv_dep],
    include_directories: [include_directories('tui'),
      include_directories('..'), include_directories('../include')],
    c_args: test_hardening_args,
  )
  test('lua_binding', lua_binding,
    args: [files('lua_binding_test.lua')],
    # A short grace, so the clm.exec kill paths do not wait 5 seconds.
    env: ['CLM_SHELL_KILL_GRACE_MS=200'],
    timeout: 60,
  )

  test('cron', lua_bin,
    args: [files('cron_test.lua'), files('../plugins/opt/cron.lua')],
  )

  tui_script = files('tui/test_tui.lua')
  # One meson test per case, so the cases run in parallel. Each harness
  # process has its own mock server and state directory.
  tui_cases = ['connection', 'offline', 'agent', 'markdown', 'resize',
    'margin', 'editing', 'input_wrap', 'history', 'paste', 'scrollback',
    'scroll_stable', 'end_key', 'commands', 'effort', 'queueing',
    'permission', 'allow_all', 'cancel', 'cancel_tools', 'tool_escapes',
    'clear_gauge', 'help_popup', 'narrow_status', 'plugin_commands',
    'plugin_load', 'expand_command', 'shell_escape', 'session',
    'session_compact', 'resume_collapse', 'scratch', 'scratch_clear',
    'peers', 'agent_switch', 'mcp_spawn_fail', 'pipe', 'peer_midstream',
    'config_error', 'auto_no_hook', 'queue_two', 'queue_status', 'models']
  foreach case : tui_cases
    test('tui_' + case,
      tui_harness,
      args: [tui_script, case],
      env: {'CLM_BIN': clm_exe.full_path()},
      depends: clm_exe,
      suite: 'tui',
      timeout: 120,
    )
  endforeach
  # clm-gtk on Xvfb, driven through AT-SPI by latspi (a separate project:
  # point LATSPI_DIR at its source tree, built in build/). Skipped, exit 77,
  # without latspi, and not registered without clm-gtk or the tools.
  if is_variable('clm_gtk_exe')
    gtk_tools = [find_program('dbus-run-session', required: false),
      find_program('Xvfb', required: false),
      find_program('xdotool', required: false)]
    if gtk_tools[0].found() and gtk_tools[1].found() and gtk_tools[2].found()
      test('gtk',
        find_program('sh'),
        args: [files('gtk/run.sh'), tui_harness, files('gtk/test_gtk.lua')],
        env: {
          'CLM_GTK_BIN': clm_gtk_exe.full_path(),
          'LATSPI_DIR': get_option('latspi_dir'),
        },
        depends: [clm_gtk_exe, tui_harness],
        suite: 'gtk',
        timeout: 180,
      )
    else
      message('clm-gtk test needs dbus-run-session, Xvfb and xdotool')
    endif
  endif
else
  message('lua disabled; skipping TUI test (needs the clm desktop binary)')
endif
