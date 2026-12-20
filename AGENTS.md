# AGENTS.md

## clm - Embeddable LLM Agent in C

`clm` is an embeddable LLM agent library and CLI written in C. It provides a
core agent engine with tool execution capabilities (shell commands, file
read/write) and integrates with OpenAI-compatible chat completion APIs.

### Features

- Core agent engine with state management (idle, thinking, calling tool, complete, error)
- Tool execution: shell commands, file read, file write
- OpenAI-compatible API integration (ollama, openai, anthropic providers)
- libuv event loop integration for async I/O
- libcurl for HTTP requests
- cJSON for JSON parsing
- Meson build system with hardening flags and UBSan
- Shared library (`libclm`) with versioned symbol map and pkg-config
- CLI binary (`clm`) with interactive REPL and oneshot mode
- Lua module (`require("clm")`) to drive agents from host scripts, with
  connection and credentials resolved from the same `config.lua` /
  `secrets.lua` the CLI uses; see [lua/README.md](lua/README.md)

### Build

```sh
meson setup build
meson compile -C build
meson test -C build
```

For ASan + UBSan (Linux):

```sh
meson setup build-asan \
  -Db_sanitize=address,undefined \
  -Db_lundef=false \
  -Ddefault_library=static \
  -Dc_link_args='-static-libasan'
meson test -C build-asan
```

ASan is not available on OpenBSD. See README.md for the OpenBSD trap-based
UBSan alternative.

### Before committing

Both `build` and `build-asan` must compile with no warnings and pass
`meson test`. A sanitizer report or test failure blocks the commit, even
when your change did not cause it. If you changed a parser, also run its
fuzz target (see README.md).

A bug fix needs a test that fails without the fix. Revert the fix, run
the test, and see it fail for the reason in the bug. The test must
check the behavior the bug names, not only that the program runs.

A change that users can see updates its man page in `man/` in the same
commit. Then run `sh man/docs-sync.sh mandoc man docs` and commit the
changes in `docs/`.

In the bug comment, give the test results for both `build` and
`build-asan`, and say how you saw the new test fail.

### Tooling

These require clang-tools-extra and cppcheck (ports on OpenBSD, standard
packages on Linux). The CI runner installs llvm-21, clang-tools-extra, and
cppcheck.

| Command | What it does |
|---|---|
| `ninja -C build clang-format` | Format all source files in place (BSD KNF via `.clang-format`) |
| `ninja -C build clang-format-check` | Verify formatting without modifying files |
| `ninja -C build clang-tidy` | Static analysis via clang-tidy (bugprone, clang-analyzer) |
| `ninja -C build cppcheck` | Static analysis via cppcheck |
| `meson test -C build --suite docs` | Man page lint and symbol/doc coverage check |

### Conventions

See [CODING_STYLE.md](CODING_STYLE.md) for the full coding standard.

No buffered stdio in C: `banned.h` poisons `FILE`, `fopen`, `fread`,
`fwrite`, `getline`, `fprintf`, `printf`, and the rest at compile time
(`snprintf`/`vsnprintf`/`sscanf` stay). Use raw `open`/`read`/`write`/`close`
and the helpers in `include/fileio.h` (`clm_read_file`, `clm_write_file`,
`clm_dprintf`, ...). Keep file I/O minimal and in the right places. Lua
plugins may do their own file I/O.

Tests live in `test/`, fuzz corpora in `fuzz/corpus/`. Fuzz targets are
AFL++ persistent-mode binaries; see README.md for how to build and run them.
