# AGENTS.md: working on acuens/pty

acuens/pty is pseudo terminals with process-tree control and a VT100 / xterm screen in pure C99:
`libacuens_pty.a`, `include/acuens_pty.h`, the CLI `acuens-pty` and `acuens-pty-vt.wasm`. Using it
rather than changing it? Read `skills/acuens-pty/SKILL.md`.

## Hard rules

- **Pure C99, nothing added**: no third-party code or header (no libvterm, winpty, libutil, pthread,
  `<math.h>`, `-lm`). The public header includes `<stddef.h>` and `<stdint.h>` only and shows no OS
  type. New includes go on `ALLOWED` in `test/audit.py`.
- **Two layers**: the freestanding core (`apty_util`, `apty_wcwidth`, `apty_vt`, `apty_screen`,
  `apty_self`, `apty_wasm`) includes `apty_internal.h` only and calls no C library or OS function
  (memory through `apty__alloc`, copies through `APTY_MEMCPY`); it must keep building for wasm32
  with no import. Every system call lives in `src/apty_win.c` or `src/apty_posix.c`.
- **No allocation while feeding**: `apty_screen_feed` and `apty_vt_feed` allocate nothing (the
  scrollback swaps row buffers); `test_pty` and `--bench` count it.
- **Windows rules**: ConPTY only through `GetProcAddress(GetModuleHandleA("kernel32.dll"), ...)`;
  `CREATE_SUSPENDED`, `AssignProcessToJobObject` before `ResumeThread`, `KILL_ON_JOB_CLOSE` and never
  breakaway; no `PSEUDOCONSOLE_INHERIT_CURSOR`; no thread; `apty_close` ends the job, cancels the
  read and closes our pipe ends before `ClosePseudoConsole`. Imports: KERNEL32 and the UCRT only.
- **POSIX rules**: `posix_openpt` (never openpty / forkpty / libutil), `ptsname_r` or
  `TIOCPTYGNAME`, the slave opened before the size or `O_NONBLOCK` is set (else `ENOTTY` on macOS),
  `setsid` + `TIOCSCTTY` in the child; allocation, the PATH search and `sysconf` before `fork`, then
  async-signal-safe calls only (plus `ioctl`, Linux `close_range`) up to `execve`, never `environ`
  changed; the errno through a close-on-exec pipe (`pipe2` with `O_CLOEXEC` on Linux, a checked
  `FD_CLOEXEC` on macOS), signals to `-pid`, `EIO` (macOS: 0 bytes) is the end of output; on macOS
  `apty_wait` reads ahead (an exit waits until its output is read).
  No `_GNU_SOURCE`. Linux links libc.so.6 only (glibc 2.34); macOS libSystem only.
- **Strict inputs**: every length checked, every loop bounded; 16 CSI parameters, values stop at
  65535, OSC payloads over 4096 bytes are dropped whole, malformed UTF-8 is U+FFFD.
- **Zero warnings**: `-std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -ffp-contract=off`, GCC and
  Clang, `aarch64-w64-mingw32` (`./build.sh audit arm64`), wasm32.
- **Size gates**: the CLI at most 78,000 B (Linux GCC), 88,000 B (Windows GCC), 95,000 B (Clang),
  105,000 B (macOS: 16 KiB pages; no `strip` or `codesign` after the link, the linker signs); the
  WASM module 28,000 B.
- **Tests are known answers**: never edit an expected screen to make a test pass; find the bug.
- **CLI contract**: table-driven arguments in `apty_cli.c`; `--json` everywhere but `--help` /
  `--version`; exit 2 for any bad argument, 1 for runtime errors; one JSON object on stdout and
  nothing on stderr with `--json`; whole UTF-8 everywhere.
- **Scripts**: POSIX Bash (3.2-safe) and Python 3 only, LF; no PowerShell anywhere (workflows run
  `shell: bash` on every runner). `build.sh` and the tests install nothing; only the workflows'
  two cloud-runner steps may, and only what the image lacks: lld (Linux) and MSYS2 UCRT64 GCC
  (Windows), as `audit_workflows` pins them. No private data in files, commits or remotes
  (`./build.sh audit privacy`).

## Commands

```sh
./build.sh build    # build/acuens-pty, build/libacuens_pty.a
./build.sh wasm     # build/acuens-pty-vt.wasm
./build.sh test     # test_pty (+ trapping UBSan, ASan on Linux), embed_test, --selftest, cli_test.py, wasm_test.mjs
./build.sh bench    # --bench
./build.sh audit    # binaries, wasm, source, workflows, privacy, arm64
```

Environment: `CC`, `AR`, `WASM_CC`, `PYTHON`, `JS`, `FUZZ` (mutated inputs, default 10000),
`SANITIZE=0`, `AUDIT_IDENTITY=0`.
