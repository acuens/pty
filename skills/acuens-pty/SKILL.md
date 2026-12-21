---
name: acuens-pty
description: Run a program on a real pseudo terminal (Windows ConPTY, Linux and macOS posix_openpt) and read its screen as clean text or JSON with acuens-pty, pure C99 with no winpty, libutil or libvterm. Use it to drive a TUI or REPL headless (send keys, wait for text, get the screen), give an AI agent a terminal that answers cursor queries, run a command with a timeout that kills its whole process tree, render a recorded ANSI stream to text, pass a program through this terminal with a log, or embed a PTY, a VT100 / xterm parser and a virtual screen (C or a 0-import WebAssembly module) in another program.
---

# Terminals with acuens-pty

One program, `acuens-pty`, built with `./build.sh build` (see `AGENTS.md`). With `--json`, a command
prints exactly one object on stdout and nothing on stderr: `"schema": "acuens-pty/1"`, `"version"`,
`"command"`, `"ok"`, and on failure `"error"`. Exit status: 0 done, 1 failed or timed out, 2 bad
arguments. Never parse the plain-text output when `--json` is available.

```sh
acuens-pty exec --json -- python3 -c 'print(6*7)'                  # run, wait for the end, get the screen
acuens-pty exec --send 'ls -la\r' --wait '$ ' --json -- bash --norc # type, then stop when text shows up
acuens-pty exec --timeout-ms 3000 --json -- top                    # a TUI for 3 s: its screen, tree killed
acuens-pty exec --cols 120 --rows 40 --env LANG=C.UTF-8 --cwd /tmp --json -- htop
acuens-pty render --cols 100 --rows 30 --in session.log --json     # a recorded byte stream to text
acuens-pty run --log out.bin -- make                               # pass through this terminal, keep bytes
acuens-pty run --raw -- vim notes.txt                              # full-screen program, raw keys
acuens-pty --selftest --json                                       # run this first when anything looks wrong
```

## Arguments

- The program goes after `--`, always: `exec --json -- prog args`. Everything after `--` is the
  program's. A word before `--` that is not an option is exit 2.
- Each option at most once, except `--env NAME=value`. A value never starts with `--`.
- `--cols` / `--rows` 1 to 1000 (default 80 x 24; `run` takes this terminal's size);
  `--timeout-ms` 1 to 86400000 (`exec` default 30000, `run` none).
- `--send` escapes: `\r` (Enter), `\n`, `\t`, `\e` (Esc), `\a`, `\b`, `\\`, `\xHH`. Anything else after
  a backslash is exit 2. Enter is `\r`, not `\n`. Arrow up is `\e[A`, Ctrl+C is `\x03`.
- `--wait TEXT`: plain substring of the screen text (scrollback included), not a pattern.
- On Windows, give `cmd.exe /d /c ...` or a full program name; `build/x.exe` works (slashes are fixed).
  From MSYS2 bash, set `MSYS2_ARG_CONV_EXCL='*'` before passing `/c`-style switches.

## Fields

- `exec`: `argv`, `pid`, `exit_code` (null when the program did not end by itself), `timed_out`,
  `matched` (null without `--wait`), `elapsed_ms`, `bytes`, `replies` (terminal queries answered),
  `cols`, `rows`, `cursor` `{x, y, visible}` (0-based), `title` (OSC 0 / 2), `cwd` (OSC 7 URI),
  `modes` (names such as `alt_screen`, `bracketed_paste`, `sync_output`, `mouse_sgr`), `scrollback`
  (rows kept above), `text` (the screen: one line per row, trailing blanks and blank last rows cut).
- `ok` for `exec`: not timed out, and with `--wait` the text was seen. A program that exits 1 is
  still `ok: true` with `exit_code: 1`: check `exit_code` yourself.
- `render`: `bytes`, `replies` (what the stream asked the terminal, e.g. `"\u001b[1;9R"`), then the
  same screen fields as `exec`.
- `run --json`: `exit_code`, `timed_out`, `cols`, `rows`, `bytes`, `elapsed_ms` (no passthrough).
  Without `--json`, `run` exits with the program's code, 124 after `--timeout-ms`.
- `info`: `backend` (`conpty` or `posix`), `available`, `os`, `stdin_tty`, `stdout_tty`, `tty_cols`,
  `tty_rows` (null without a terminal), limits.

## Behavior to rely on

- The whole tree ends when `exec` stops (match, timeout) and when `run` times out: grandchildren
  too (Windows Job Object, POSIX process group). Nothing is left running.
- Programs see `TERM=xterm-256color` and `COLORTERM=truecolor` unless `--env` sets them, and the
  rest of this environment.
- Cursor position (`ESC[6n`), device attributes and window-size queries are answered, so programs
  that probe the terminal do not hang.
- Wide characters take two columns in `cursor.x`; `text` is valid UTF-8 (bad bytes become U+FFFD).
- The screen text is what a user would see, not the raw bytes: use `run --log` for raw bytes.

## Embedding

- C: `include/acuens_pty.h` and `build/libacuens_pty.a`, nothing else to link. `apty_spawn`,
  `apty_poll` (no busy loop), `apty_read` (`APTY_EOF` at the end), `apty_write`, `apty_resize`,
  `apty_signal`, `apty_kill`, `apty_wait`, `apty_close`; `apty_screen_new` / `feed` / `row` /
  `dump_text`; the `reply` callback's bytes go back with `apty_write`.
- WebAssembly: `build/acuens-pty-vt.wasm`, no import; `apty_wasm_screen_new(cols, rows, scrollback)`,
  `apty_wasm_feed(h, ptr, len)` after `apty_wasm_alloc`, `apty_wasm_row_ptr` (16-byte cells as four
  uint32: cp, fg, bg, attrs | link << 16), `apty_wasm_take_reply`, `apty_wasm_dump_text`.
- Colors: 0 default, `0x01RRGGBB` RGB, `0x020000NN` palette index. Attributes: bold 1, dim 2,
  italic 4, underline 8, blink 16, inverse 32, hidden 64, strike 128, wide lead 256, wide trail 512.

## When something fails

- Exit 2: the message names the argument; fix the command line, do not retry as is.
- `"cannot start 'x': no such program or directory (os error 2)"`: wrong name or `--cwd`.
- `timed_out: true`: raise `--timeout-ms`, or add `--wait` for the text that means done.
- `available: false` in `info` on Windows: ConPTY needs Windows 10 1809 or newer.
