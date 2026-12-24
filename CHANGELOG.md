# Changelog

All notable user-facing changes to this project are documented here.

## v1.0.0

- **Initial release**: pseudo terminals and a VT100 / xterm screen in pure C99 with no third-party
  code: one static library, one header, a command-line program of about 75 KB (100 KB on
  macOS) and a WebAssembly module of about 21 KB with no import, for Windows, Linux and macOS.
- **Programs on a pseudo terminal with their whole tree under control**: Windows ConPTY in a Job
  Object (`KILL_ON_JOB_CLOSE`, the process assigned before it runs), Linux and macOS `posix_openpt`
  with a session and process group; killing or closing ends every grandchild, and closing never
  hangs on a full pipe.
- **An xterm screen for renderers**: 16, 256 and 24-bit colors, wide CJK and emoji cells, the
  alternate screen, `?2026` synchronized output, mouse and paste modes, OSC titles, directories,
  hyperlinks and clipboard events, answers to cursor and device queries, scrollback and dirty rows.
- **`acuens-pty run / exec / render`**: pass a program through this terminal, drive it headless
  with JSON results for scripts and agents, or render a recorded byte stream.
- **Hardened input**: strict UTF-8, bounded CSI / OSC / DCS, no allocation while bytes are fed;
  every build fuzzed with 10,000 mutated inputs and resizes in between.
