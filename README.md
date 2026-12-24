# acuens/pty

Pseudo terminals with process-tree control, and a VT100 / xterm parser with a virtual screen, in
pure C99 with no third-party code. One static library, one header, one command-line program of
about 75 KB (100 KB on macOS), and the parser and the screen as a WebAssembly module of about 23 KB with no import.

It is the bottom layer of the Acuens terminal stack (`pty -> sh -> term`) and the engine under the
terminals of acuens/files, acuens/ssh, acuens/dock, acuens/vm and the browser.

| Layer | What | Where |
|---|---|---|
| 0 | a program on a pseudo terminal: Windows ConPTY (resolved at run time) in a Job Object with `KILL_ON_JOB_CLOSE`, an overlapped named pipe and one event (no thread, no busy loop); Linux and macOS `posix_openpt` (no libutil), a new session and process group, exec errors through an `O_CLOEXEC` pipe, `EIO` read as the end | `src/apty_win.c`, `src/apty_posix.c` |
| 0 | this process's terminal: raw mode in and out (VT input and output, UTF-8 code pages on Windows), its size | same |
| 1 | Paul Williams' DEC VT500 state machine with strict streaming UTF-8, 16 CSI parameters with `:` sub-parameters, a 4 KiB OSC limit | `src/apty_vt.c` |
| 1 | an xterm screen: SGR with 16, 256 and 24-bit colors (`;` and `:`), wide CJK and emoji cells, scrolling regions, the alternate screen (`?47`, `?1047`, `?1049`), `?2026` synchronized output, mouse and paste modes, OSC 0 / 2 / 7 / 8 / 52, DSR / DA answers, a scrollback ring, dirty rows | `src/apty_screen.c`, `src/apty_wcwidth.c` |

Layer 1 makes no system call and allocates nothing while bytes are fed; the same files build for
wasm32 (`build/acuens-pty-vt.wasm`, 0 imports).

## Build

```sh
./build.sh              # build, wasm, test, bench, audit
./build.sh build        # build/acuens-pty, build/libacuens_pty.a
./build.sh wasm         # build/acuens-pty-vt.wasm (clang --target=wasm32 -nostdlib)
CC=clang ./build.sh     # the same with Clang
```

Windows needs MinGW-w64 GCC or Clang (MSYS2 or Git Bash) and Windows 10 1809 or newer for ConPTY;
the program links KERNEL32 and the UCRT only. Linux: libc.so.6 only (glibc 2.34), PIE, full RELRO,
NX. macOS 12+: libSystem only. Python 3 runs the tests and the audit; node or bun runs the WASM test.
`build.sh` installs nothing.

## The command line

```sh
acuens-pty run -- vim notes.txt                       # this terminal, passed through (--raw: raw mode)
acuens-pty exec --send 'ls\r' --wait '$ ' --json -- bash   # headless: the screen as JSON
acuens-pty exec --timeout-ms 5000 --json -- python3 -i   # the whole tree ends at the timeout
printf '\033[31mred\033[0m' | acuens-pty render --json     # a byte stream through the screen
acuens-pty info --json | acuens-pty --selftest | acuens-pty --bench
```

With `--json` every command prints one JSON object (`"schema": "acuens-pty/1"`) on stdout and
nothing on stderr, also on failure. Exit status: 0 done, 1 failed or timed out, 2 bad arguments
(`run` without `--json` exits with the program's code, 124 after `--timeout-ms`).

## The library

```c
#include "acuens_pty.h"

const char *argv[] = {"bash", "-l", 0};
apty_spawn_opts o = {0};
apty_proc *p;
apty_screen *s;
o.argv = argv;
o.cols = 120;
o.rows = 40;
apty_spawn(&o, &p, 0);
apty_screen_new(0, &s);                     /* 80 x 24 unless given */
for (;;) {
    char buf[4096];
    size_t got;
    unsigned ev;
    int rc;
    apty_poll(p, -1, &ev);
    while ((rc = apty_read(p, buf, sizeof buf, &got)) == APTY_OK) apty_screen_feed(s, buf, got);
    if (rc == APTY_EOF) break;
}
apty_close(p);                              /* ends whatever is left of the tree */
```

Rows are arrays of 16-byte `apty_cell` (code point, foreground, background, attributes, link);
`apty_screen_is_dirty` and `apty_screen_row_gen` say which rows changed; `apty_screen_dump_text`
gives clean UTF-8. Answers to the program's queries (cursor position, device attributes) arrive
through the `reply` callback: write them back with `apty_write`.

## WebAssembly

```js
const { exports: w } = await WebAssembly.instantiate(bytes, {});   // no import
const h = w.apty_wasm_screen_new(80, 24, 1000);
// copy bytes into w.apty_wasm_alloc(n), then w.apty_wasm_feed(h, ptr, n)
const row = new Uint32Array(w.memory.buffer, w.apty_wasm_row_ptr(h, 0), 80 * 4);
```

`apty_wasm_take_reply` hands over the answers owed to the remote program (an SSH channel, a VM).
The module queues up to 4,096 bytes of them, whole answers only: one that does not fit is dropped
whole, never cut, and that `apty_wasm_feed` returns `APTY_ERR_LIMIT` (-9); the answers queued before
it and the screen are intact. Take the answers after every feed.

## Guarantees

- Killing (`apty_kill`) or closing (`apty_close`) ends the program and every process it started: on
  Windows the process enters the Job Object before its first instruction; on POSIX the signal goes
  to the process group. On Windows the tree also dies when the host itself is killed.
- `apty_close` never hangs on a full pipe: on Windows the job ends, the read is cancelled and our
  pipe ends close before `ClosePseudoConsole` (tested with 9 MiB of unread output: well under a second).
- A program's last frame arrives whole, then the end of output, then its exit code. On Windows the
  pseudo console is closed after the exit with a 64 KiB read waiting and the pipe's 128 KiB free
  (192 KiB for conhost's last frame): Windows 10 1809 to Windows 11 23H2 need that room, as their
  `ClosePseudoConsole` waits for conhost; from Windows 11 24H2 (build 26100) it returns at once.
- The output may end before the exit status shows (Linux closes the terminal first; a program may
  close it and go on): `exec` and `run` wait for the real exit code, until their timeout.
- OSC 8: up to 64 different URIs at a time (`APTY_SCREEN_LINKS`). A link id in use by any cell, pen
  or saved cursor keeps its URI; a new URI past that gets no link instead of changing an old one.
- Every input to the parser and the screen is bounded: malformed UTF-8, overlong CSI / OSC / DCS,
  random control bytes and resizes in between keep the cursor inside and wide characters whole
  (10,000 mutated inputs per test run).

MIT License.
