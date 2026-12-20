# Coding Style

C17 on POSIX.1-2024. Formatting is BSD KNF, style(9). The safety rules come
from the JPL C coding standard and the Power of Ten (Holzmann, 2006).
AGENTS.md has the build, test, and before-commit steps.

## What the tools check

- Formatting: `ninja -C build clang-format` formats the source in place, and
  `clang-format-check` fails on a difference.
- Warnings are errors. The list in `meson.build` rejects VLAs, `alloca`,
  shadowed names, an unmarked fall-through, a function with no prototype
  (make each file-local symbol `static`), and a stack frame over 2048 bytes
  outside the tests. ASan adds redzones, so a frame near the limit can pass
  the normal build and fail the ASan build.
- `banned.h` poisons these at compile time: `strcpy`, `strcat`, `strncpy`,
  `strncat`, `sprintf`, `gets`, `strtok`, `atoi`, `alloca`, and all buffered
  stdio (`FILE`, `fopen`, `printf`, `fprintf`, `getline`, and the rest).
  Include it last, after all system headers. Use `strlcpy`, `strlcat`,
  `snprintf`, `strtok_r`, `strtol`, and the helpers in `include/fileio.h`:
  `clm_read_file`, `clm_read_fd`, `clm_write_file`, `clm_write_all`,
  `clm_write_str`, `clm_dprintf`. `snprintf`, `vsnprintf` and `sscanf`
  stay. Tests can use stdio, and Lua plugins do their own file I/O. In a
  poisoned file, write a format attribute as `format(__printf__, ...)`.
- Stdio is banned because a buffered write reports success before the data
  reaches the file: `ENOSPC` shows only at `fclose`. Use `open`, `read`,
  `write` and `close`, and check the write and the close.
- `ninja -C build clang-tidy` and `ninja -C build cppcheck` do static
  analysis.

## Control flow

- No recursion; write a loop. An acyclic call graph gives a stack bound.
- No `setjmp` or `longjmp`.
- `goto` jumps forward only, to a cleanup label at the end of the function.
- A loop that must end has a bound that the reader can see. A loop over
  untrusted data has an iteration limit, or a bound from the input size.
- Cap each allocation that the input controls.
- Before you subtract from a `size_t`, check that the result cannot wrap.
  `count - 1` with a `count` of 0 is `SIZE_MAX`.
- Prefer an early return to nested `if` blocks. At three levels, split the
  function. Keep a function under about 60 lines, with one job.
- An infinite loop is `for (;;)`. Each `switch` has a `default`.

## Errors

- A library function returns a negative errno value on failure, and 0 or a
  positive value on success. A constructor can return `NULL` instead.
- Convert a libc failure at once: `if (fd < 0) return -errno;`.
- Check every return value. To discard one on purpose, cast it:
  `(void)close(fd);`.
- Library code returns the code. It does not print errors or call `err(3)`;
  debug logging is fine. Program code can use `err(3)` and `warn(3)`.
- A public function checks its arguments with `ASSERT_RETURN` from
  `include/useful.h`. It is on in every build, and it returns the error
  where `assert()` aborts:

  ```c
  ASSERT_RETURN(t != NULL, -EINVAL);
  ASSERT_RETURN(len > 0, -EINVAL);
  ```

- Use `assert()` only for invariants inside the library, never for OOM, I/O
  errors or bad input. An assertion has no side effects.
- `abort()` only guards unreachable code.

## Memory and cleanup

- Check every allocation. Use `calloc` for zeroed memory.
- A destructor accepts `NULL`. Do not use a pointer after you free its
  object; set it to `NULL`.
- `include/clm/cleanup.h` has the cleanup attributes: `autofree` for a heap
  pointer, `autofreev` for a `NULL`-terminated string vector, `autoclose`
  for a descriptor (start it at -1), `autoclosedir` for a `DIR *`, and
  `json_cleanup` for the root of a cJSON tree. Start the pointers at `NULL`.
  Read the cJSON ownership rules in that header before you build JSON.
  Declare cleanup variables at the top of their scope. To return or keep
  the value, take it first: `ret = p; p = NULL;`.
- The cleanup attribute has these traps:
  - The destructor runs at the `}` of the enclosing scope, not at the end of
    each loop iteration. Declare the variable inside the loop body:

    ```c
    /* Wrong: all but the last line leak. */
    autofree char *line = NULL;
    while (more) {
            line = next_line();
    }

    /* Right: each line is freed at the end of its iteration. */
    while (more) {
            autofree char *line = next_line();
    }
    ```

  - A backward `goto` over the declaration skips its initializer.
  - `longjmp` skips the destructors, and a Lua error is a `longjmp`. In a
    function with cleanup variables, call Lua through `lua_pcall` and do
    not call `lua_error`, so that no Lua error leaves the function.

## Platform

- Open every descriptor with `O_CLOEXEC` or its equivalent. No descriptor
  leaks into a child process.
- No undefined behavior. Do not depend on the width of `int`, `long` or a
  pointer.
- Library code uses a Linux-only or BSD-only interface only behind a shim,
  with a comment.
- Avoid new library dependencies.
- Floating-point formatting depends on the locale. Parse and print values
  that leave the process with `LC_NUMERIC=C`.

## Types and names

- `bool` for truth values. `<stdint.h>` types where the width matters.
  `uint8_t` for bytes, `char` for text. `size_t` for sizes and counts.
- `const` on each pointer parameter that the function does not write
  through.
- Names are `lowercase_with_underscores`. Public symbols have the prefix
  `clm_`. Types are `struct clm_agent` and `enum clm_role`; a typedef is
  only for a function pointer type.
- An object has `clm_thing_new` and `clm_thing_free`. Output parameters come
  last.
- Do not start a name with `_`.
- Prefer a `static inline` function to a function-like macro. A macro
  evaluates its argument at each use, so `MIN(i++, j)` is wrong.
- Keep `#if` and `#ifdef` rare. Give the reason in a comment.

## Files

- Each file starts with an SPDX license line. A header has an include guard
  `CLM_NAME_H`, not `#pragma once`.
- Include order: system headers, public project headers, internal project
  headers, then `banned.h`.
- A public header has only what callers need: opaque struct declarations,
  prototypes and essential macros. It includes no private header.
- Source files are ASCII. UTF-8 is allowed only inside string constants.

## Comments

- Use `/* */`. `//` is for the SPDX line and for debug notes that you do
  not commit.
- Write few comments. Say why, not what. If code needs a comment to be
  understood, first try to make the code clearer.
- No banners. `/* XXX */` marks risky or broken code, `/* TODO */` marks
  unfinished code.

## Testing

- Code that parses external input has a fuzz harness in `fuzz/`. Code that
  the fuzzer reaches is deterministic in a fuzz build: fix random ids, hash
  seeds and clocks under `#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION`.
- Show that each test can fail. After a test passes, break the code it
  covers (skip the check, reverse the compare, drop the call), and run the
  test again. If it still passes, it tests something else: change the test,
  not the code. Then restore the code.
- A test waits for a condition, never for a fixed time. Poll for the state
  the check reads, with a deadline.
- Register one Meson test per independent case, so that `meson test` runs
  them in parallel. Each case gets its own temporary directories and
  servers. Keep every test under 10 seconds.
- A test that the system cannot run exits with 77. `meson test` reports it
  as skipped.
- Code that waits (retry backoff, grace periods, timeouts) reads its delay
  through something a test can change: a config struct field, an
  environment variable read on every call, or a timer the test supplies.
- A duration in a config struct is in milliseconds, with the unit in its
  name: `connect_timeout_ms`, with 0 for the default.
- Compare times as monotonic milliseconds (`CLOCK_MONOTONIC`), not as
  `time(NULL)` seconds.
- To test a protocol, let the test be the other side: a socketpair or a
  loopback socket, with raw bytes. Then the test can send what a good peer
  never sends.
- To test static functions, a test can include the `.c` file. Include it
  after the system headers, because `banned.h` poisons names that those
  headers declare.
- Tests that use sockets have these traps:
  - A socketpair can hold less than 16 KiB, and a write to a full one
    blocks. Set `SO_SNDBUF` and `SO_RCVBUF` on both ends.
  - Some systems deliver a loopback datagram after `sendto` returns. Use
    `poll` with a deadline before `recv`.
  - `recvfrom` with `MSG_TRUNC` gives the real datagram length on Linux and
    the truncated length on OpenBSD. To find an oversized datagram, read
    into a buffer one byte larger than the largest you accept.
  - The side that closes a TCP connection first holds it in TIME-WAIT for
    about a minute, and many short connections can use all local ports.
    Close test connections with `SO_LINGER` set to {1, 0}, with no
    `shutdown(SHUT_WR)` first.
- The default test setup sets `CLM_DEBUG_LOG=/dev/null`, so that the
  sanitizers see the log calls format their arguments. Keep it.
