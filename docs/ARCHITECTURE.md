# acuens/pty: architecture

## Files

| File | What it holds |
| --- | --- |
| `include/acuens_pty.h` | the whole public API; `<stddef.h>` and `<stdint.h>` only, no OS type |
| `src/apty_internal.h` | what the sources share: the allocator, UTF-8 helpers, the parser's state and sink; no system header |
| `src/apty_util.c` | the allocator hook, status texts, UTF-8 encoding and cleaning (freestanding) |
| `src/apty_wcwidth.c` | column widths from Unicode 16.0: two packed range tables searched by bisection (freestanding) |
| `src/apty_vt.c` | the Paul Williams state machine, the streaming UTF-8 decoder, the public `apty_vt_*` events (freestanding) |
| `src/apty_screen.c` | the xterm screen on the parser (freestanding) |
| `src/apty_self.c` | `apty_selftest`: known answers in memory (freestanding) |
| `src/apty_win.c` | ConPTY, the Job Object, the overlapped pipe, the console helpers; `malloc` for the allocator |
| `src/apty_posix.c` | `posix_openpt`, fork / exec, process groups, termios; `malloc` for the allocator |
| `src/apty_wasm.c` | the WASM glue: a heap on `memory.grow` and the flat exports (wasm32 only) |
| `src/apty_cli.c` | the CLI; not in the library |

Dependencies point one way: the core (util, wcwidth, vt, screen, self) knows nothing of an
operating system; the two platform files implement the process layer, the terminal helpers and the
system allocator; the CLI and the WASM glue sit on top.

## The parser

One byte at a time, a switch on the state: GROUND, ESCAPE, ESCAPE_INTERMEDIATE, CSI_ENTRY / PARAM /
INTERMEDIATE / IGNORE, DCS_ENTRY / PARAM / INTERMEDIATE / PASSTHROUGH / IGNORE, OSC_STRING and
SOS / PM / APC. ESC, CAN and SUB act from any state. Bytes from 0x80 are UTF-8 in GROUND (Unicode
table 3-7: overlongs, surrogates and values past U+10FFFF become U+FFFD per maximal subpart), data in
OSC and DCS, and ignored elsewhere, so C1 bytes never act inside UTF-8 text (0x9C is a continuation
byte of many CJK characters). In GROUND a run of printable ASCII goes to the sink in one call: the hot
path. The decoder and the parser keep their whole state in the struct, so any split of the input
gives the same calls; `test_pty` checks one byte at a time and random pieces against all at once.

## The screen

A row is `cols` cells of 16 bytes. One allocation per geometry holds the row pointers of the main
and the alternate screen, the scrollback ring's pointers, the row generations, the cells of every
row (screen and scrollback), the dirty flags and the tab stops. Scrolling moves pointers; a row that
leaves the top of the main screen trades its buffer with the oldest row of the ring, which becomes
the new blank row, so feeding never allocates or copies whole screens. Resizing builds a new block
and copies: rows above the cursor that no longer fit go to the scrollback, every row is cut or padded,
a wide character cut in half is blanked, and a failure leaves the old screen untouched.

A wide character is a lead cell (the code point) and a trail cell (code point 0). Every write that
hits half of one blanks the other half (print, erase, insert and delete re-check the row), so the
invariant "a lead is followed by its trail" holds after any input; the fuzzer checks it.

## Windows

`apty_spawn` makes an inbound overlapped pipe `\\.\pipe\acuens_pty_out_<pid>_<seq>` (one instance,
no remote clients) and its client end, an anonymous pipe for input, the pseudo console, a Job Object
with `KILL_ON_JOB_CLOSE`, and the process: `CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT |
CREATE_UNICODE_ENVIRONMENT` with the pseudo console attribute and explicit invalid standard handles
(so a redirected parent never leaks its own). The process joins the job before `ResumeThread`, so no
grandchild can be born outside it; if joining fails the process is terminated. Our copies of the
client ends close right away. The command line follows the `CommandLineToArgvW` rules; the
environment block is UTF-16, sorted by name without regard to case.

One `ReadFile` is always in flight into a 64 KiB buffer with a manual-reset event; `apty_poll` waits
on that event and the process handle (and the console input for `apty_poll_stdin`). ConPTY keeps its
output open after the program ends: when the program has exited and the read is waiting on an empty
pipe, `ClosePseudoConsole` is called, conhost paints its last frame and leaves, and the read ends with
a broken pipe, which is `APTY_EOF`. The exit wakes `apty_poll` once, so a caller waiting for the end of
the output never spins.

`apty_close`: `TerminateJobObject`, `CancelIoEx` and wait for the cancelled read, close our output
and input ends, then `ClosePseudoConsole` (conhost's blocked writes fail at once, so this cannot hang
with a full pipe), then the job, the process and the event.

## POSIX

`posix_openpt(O_RDWR | O_NOCTTY)`, close-on-exec, `grantpt`, `unlockpt`, the slave's name from
`ptsname_r` (Linux) or `TIOCPTYGNAME` (macOS). The parent opens the slave before `fork` so the master
never reads `EIO` before the child has it, and closes it after. Only then come the size
(`TIOCSWINSZ`, on the slave) and the non-blocking master: until its slave has been opened once, a
macOS master answers `TIOCSWINSZ` (and on older systems `O_NONBLOCK`) with `ENOTTY`.
The child resets signals and the mask, calls `setsid`, takes the slave as its controlling terminal,
moves the error pipe to fd 3, puts the slave on 0, 1 and 2, closes everything above 3 (Linux
`close_range`, else up to `sysconf(_SC_OPEN_MAX)` taken before `fork`), changes directory and calls
`execve` with the file the parent found in `PATH` by `execvp`'s rules and the environment it built,
both before `fork`: nothing in the child allocates, locks or changes `environ`. The error pipe is
close-on-exec from its creation on Linux (`pipe2` with `O_CLOEXEC`) and by a checked `FD_CLOEXEC` on
macOS; a failure writes errno to the pipe and exits 127, and the parent reaps it and returns
`APTY_ERR_NOT_FOUND` / `APTY_ERR_PERM` with the errno (a program missing from `PATH` is found missing
before `fork`). Signals go to the process group (`kill(-pid, ...)`); `EIO` (Linux) or 0 bytes (macOS)
from the master is the end of output.

On macOS the exit of a session leader waits until the output in its terminal has been read. A caller
that waits first and reads later would wait for ever, so there `apty_wait` reads ahead, up to 8 KiB
kept in the `apty_proc`, and `apty_read` and `apty_poll` give it later.

## WebAssembly

`apty_wasm.c` and the core build with `clang --target=wasm32 -nostdlib -ffreestanding -Os -flto
-mbulk-memory`: no libc, no WASI, no import. The heap is first fit with coalescing on top of
`memory.grow` from `__heap_base`; the stack comes first so an overflow traps. Handles are pointers
into the exported memory; a row is read in place with a `Uint32Array`.
