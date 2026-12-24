#!/usr/bin/env bash
# Builds, tests, benchmarks and audits acuens/pty. Linux, macOS, Windows (MSYS2 or Git Bash with
# MinGW-w64). Runs under Bash 3.2 (macOS /bin/bash) to 5.x. Nothing here installs anything.
#
#   ./build.sh               build, wasm, test, bench, audit
#   ./build.sh build         build/acuens-pty, build/libacuens_pty.a (apty_*.o only)
#   ./build.sh wasm          build/acuens-pty-vt.wasm: the parser and the screen, freestanding, no imports
#   ./build.sh test          test_pty (VT and screen units, real PTY runs, orphan and flood checks, allocation
#                            failures, fuzzing) and again under Clang's trapping UBSan (Linux: ASan + UBSan +
#                            LSan too); embed_test on the archive; --selftest; test/cli_test.py (GCC against Clang
#                            output where both exist); test/wasm_test.mjs in node or bun when present
#   ./build.sh bench         the CLI's --bench (plain text >= 150 MB/s, dense SGR >= 80 MB/s, no allocation)
#   ./build.sh audit [PART]  hard gates; PART: binaries, wasm, source, workflows, privacy, arm64 or all (default)
#
# Environment (all optional):
#   CC          C compiler. Default: cc (gcc on Windows)
#   AR          archiver. Default: ar (llvm-ar where there is no ar)
#   WASM_CC     clang with the wasm32 target and wasm-ld. Default: clang
#   PYTHON      Python 3.8+. Default: .venv's python, then python3, then python
#   JS          node or bun for test/wasm_test.mjs. Default: node, then bun
#   SANITIZE=0  skip the sanitizer builds of test_pty
#   FUZZ        mutated inputs in test_pty. Default: 10000
#   AUDIT_IDENTITY=0  audit privacy without checking commit authors
set -euo pipefail
cd "$(dirname "$0")"

# the CLI's size in bytes, at most: Linux GCC, Windows GCC, Clang on both, macOS (arm64 pages are 16 KiB:
# __TEXT 64 KiB, __DATA_CONST and __DATA 16 KiB each come to 98,304 before __LINKEDIT's 3 to 4 KiB)
MAX_LINUX_GCC=78000
MAX_WIN_GCC=88000
MAX_CLANG=95000
MAX_MACOS=105000
MAX_WASM=28000
MACOS_MIN=12.0
GLIBC_MAX=2.34
WARN=(-std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -ffp-contract=off -Iinclude -Isrc)
CORE_SRC=(src/apty_util.c src/apty_wcwidth.c src/apty_vt.c src/apty_screen.c src/apty_self.c)
LIB_SRC=("${CORE_SRC[@]}" src/apty_win.c src/apty_posix.c)
WASM_EXPORTS="apty_wasm_version apty_wasm_alloc apty_wasm_free apty_wasm_screen_new apty_wasm_screen_free apty_wasm_feed
apty_wasm_resize apty_wasm_cols apty_wasm_rows apty_wasm_cursor_x apty_wasm_cursor_y apty_wasm_modes apty_wasm_title apty_wasm_row_ptr
apty_wasm_row_dirty apty_wasm_clear_dirty apty_wasm_dump_text apty_wasm_take_reply"
TRAP=(-O1 -g -fsanitize=undefined,float-cast-overflow -fsanitize-trap=all)
SAN=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined,float-cast-overflow -fno-sanitize-recover=all)

die() { echo "build.sh: $*" >&2; exit 1; }

case "$(uname -s)" in
    MINGW* | MSYS* | CYGWIN*) OS=windows EXE=.exe ;;
    Darwin) OS=macos EXE='' ;;
    Linux) OS=linux EXE='' ;;
    *) die "unsupported system $(uname -s)" ;;
esac
CLI=build/acuens-pty$EXE
LIB=build/libacuens_pty.a
WASM=build/acuens-pty-vt.wasm

find_python() {
    local c
    for c in "${PYTHON:-}" .venv/bin/python .venv/Scripts/python.exe python3 python; do
        [ -n "$c" ] || continue
        if command -v "$c" >/dev/null 2>&1 && "$c" -c 'import sys; sys.exit(sys.version_info < (3, 8))' >/dev/null 2>&1; then
            echo "$c"
            return 0
        fi
    done
    return 1
}

find_js() {
    local c
    for c in "${JS:-}" node bun; do
        [ -n "$c" ] || continue
        if command -v "$c" >/dev/null 2>&1; then echo "$c"; return 0; fi
    done
    return 1
}

compiler() {
    local cc=${CC:-cc}
    if [ "$OS" = windows ]; then
        cc=${CC:-gcc}
        "$cc" -dumpmachine 2>/dev/null | grep -Eq 'mingw|windows-gnu' ||
            die "on Windows, CC must be a MinGW-w64 gcc or clang (got $("$cc" -dumpmachine 2>&1))"
    fi
    echo "$cc"
}

is_host_cc() {
    command -v "$1" >/dev/null 2>&1 || return 1
    [ "$OS" != windows ] || "$1" -dumpmachine 2>/dev/null | grep -Eq 'mingw|windows-gnu'
}

is_clang() {
    local defs
    defs=$("$1" -dM -E -x c - </dev/null 2>/dev/null || true)
    case $defs in *__clang__*) return 0 ;; *) return 1 ;; esac
}

# ------------------------------------------------------------------ flags

# code generation for size: no unrolling, no jump tables, no vectorizing; GCC packs code
size_flags() {
    if is_clang "$1"; then
        echo -fno-unroll-loops -fno-jump-tables -fno-inline-functions -fno-vectorize -fno-slp-vectorize
    else
        echo -fno-unroll-loops -fno-inline-small-functions -fno-inline-functions-called-once -falign-functions=1 -falign-jumps=1 \
            -falign-loops=1 -falign-labels=1 -fno-tree-vectorize -fno-ipa-cp-clone -fno-partial-inlining
    fi
}

target_flags() {
    case $OS in
        linux) echo -fPIE -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2 ;;
        macos) echo "-mmacosx-version-min=$MACOS_MIN" -fstack-protector-strong ;;
        windows) ;;
    esac
}

link_flags() {
    local cc=$1 f
    case $OS in
        linux)
            f="-pie -fno-asynchronous-unwind-tables -fno-unwind-tables -ffunction-sections -fdata-sections -Wl,--gc-sections"
            f="$f -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack -s"
            if ! is_clang "$cc"; then f="$f -flto -flto-partition=one"; fi
            echo "$f" ;;
        macos) # no symbols from the start: strip would break the linker's own ad-hoc signature (1 KB), and
               # codesign's replacement keeps 18,000 bytes of room for a certificate
            f="-flto -fno-asynchronous-unwind-tables -fno-unwind-tables -Wl,-dead_strip"
            echo "$f -Wl,-x -Wl,-S -Wl,-exported_symbol,_main" ;;
        windows)
            f="-static -s -Wl,--gc-sections -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va -flto -municode"
            f="$f -fno-asynchronous-unwind-tables -fno-unwind-tables -ffunction-sections -fdata-sections"
            if is_clang "$cc"; then
                f="$f -fuse-ld=lld -Wl,-Xlink=-merge:.eh_frame=.rdata -Wl,-Xlink=-merge:.pdata=.rdata"
            else
                f="$f -flto-partition=one"
            fi
            echo "$f" ;;
    esac
}

cli_max() {
    if [ "$OS" = macos ]; then echo $MAX_MACOS
    elif is_clang "$1"; then echo $MAX_CLANG
    elif [ "$OS" = windows ]; then echo $MAX_WIN_GCC
    else echo $MAX_LINUX_GCC; fi
}

archiver() {
    local ar=${AR:-ar}
    command -v "$ar" >/dev/null 2>&1 || ar=llvm-ar
    command -v "$ar" >/dev/null 2>&1 || die "no archiver (set AR)"
    echo "$ar"
}

# ------------------------------------------------------------------ build

build_cli() {
    local cc
    cc=$(compiler)
    mkdir -p build
    # shellcheck disable=SC2046
    "$cc" "${WARN[@]}" $(size_flags "$cc") $(target_flags "$cc") $(link_flags "$cc") -o "$CLI" "${LIB_SRC[@]}" src/apty_cli.c
    echo "cli: $CLI $(wc -c <"$CLI" | tr -d ' ') bytes ($("$CLI" --version), $("$cc" -dumpmachine), limit $(cli_max "$cc"))"
}

build_lib() {
    local cc ar src obj objs=()
    cc=$(compiler)
    ar=$(archiver)
    rm -rf build/obj
    mkdir -p build/obj
    for src in "${LIB_SRC[@]}"; do
        obj=build/obj/$(basename "${src%.c}").o
        # shellcheck disable=SC2046
        "$cc" "${WARN[@]}" $(size_flags "$cc") $(target_flags "$cc") -ffunction-sections -fdata-sections -c -o "$obj" "$src"
        objs+=("$obj")
    done
    rm -f "$LIB"
    "$ar" rcs "$LIB" "${objs[@]}"
    echo "lib: $LIB $(wc -c <"$LIB" | tr -d ' ') bytes, ${#objs[@]} objects"
}

wasm_cc() {
    local c d l
    for c in "${WASM_CC:-}" clang; do
        [ -n "$c" ] && command -v "$c" >/dev/null 2>&1 && is_clang "$c" || continue
        d=$(dirname "$(command -v "$c")")
        if [ -x "$d/wasm-ld" ] || [ -x "$d/wasm-ld.exe" ] || command -v wasm-ld >/dev/null 2>&1; then echo "$c"; return 0; fi
        for l in /usr/lib/llvm-*/bin/wasm-ld; do # Debian and Ubuntu keep it there
            if [ -x "$l" ]; then echo "$c|$(dirname "$l")"; return 0; fi
        done
    done
    return 1
}

build_wasm() {
    local cc ex=() f
    cc=$(wasm_cc) || die "wasm: needs clang with the wasm32 target and wasm-ld (set WASM_CC)"
    case $cc in *"|"*) PATH="${cc#*|}:$PATH" && cc=${cc%%|*} ;; esac
    for f in $WASM_EXPORTS; do ex+=("-Wl,--export=$f"); done
    mkdir -p build
    # freestanding: no libc, no WASI, no import; bulk memory for memcpy / memset; the stack first so
    # an overflow traps; the memory grows from __heap_base as screens are made
    "$cc" --target=wasm32 -std=c99 -nostdlib -ffreestanding -Os -flto -mbulk-memory -Wall -Wextra -Wpedantic -Werror \
        -ffp-contract=off -Iinclude -Isrc -Wl,--no-entry -Wl,--gc-sections -Wl,--strip-all -Wl,--stack-first \
        -Wl,-z,stack-size=65536 "${ex[@]}" -o "$WASM" src/apty_wasm.c "${CORE_SRC[@]}" ||
        die "wasm: clang --target=wasm32 failed"
    echo "wasm: $WASM $(wc -c <"$WASM" | tr -d ' ') bytes (limit $MAX_WASM), $(echo $WASM_EXPORTS | wc -w | tr -d ' ') exports"
}

build() {
    build_cli
    build_lib
}

# ------------------------------------------------------------------ tests

build_test() { # cc out extra flags...
    local cc=$1 out=$2
    shift 2
    # shellcheck disable=SC2046
    "$cc" "${WARN[@]}" "$@" $(target_flags "$cc") -o "$out" test/test_pty.c "${LIB_SRC[@]}"
}

sanitizer_works() {
    local cc=$1
    shift
    mkdir -p build
    echo 'int main(void){return 0;}' >build/san_probe.c
    "$cc" "$@" -o "build/san_probe$EXE" build/san_probe.c >/dev/null 2>&1 && "./build/san_probe$EXE"
}

other_compiler() {
    local cc c
    cc=$(compiler)
    if is_clang "$cc"; then
        for c in gcc cc; do if is_host_cc "$c" && ! is_clang "$c"; then echo "$c"; return 0; fi; done
    elif is_host_cc clang && is_clang clang; then
        echo clang
        return 0
    fi
    return 1
}

host_clang() {
    local c
    for c in "${CC:-}" clang; do
        if [ -n "$c" ] && is_host_cc "$c" && is_clang "$c"; then echo "$c"; return 0; fi
    done
    return 1
}

run_tests() {
    local py cc fuzz=${FUZZ:-10000} alt="" occ clang js
    py=$(find_python) || die "test: needs Python 3.8+ (set PYTHON)"
    cc=$(compiler)
    mkdir -p build
    build_test "$cc" "build/test_pty$EXE"
    "./build/test_pty$EXE" --fuzz "$fuzz" --work build/test-work
    if [ "${SANITIZE:-1}" != 0 ]; then
        if clang=$(host_clang) && sanitizer_works "$clang" "${TRAP[@]}"; then
            build_test "$clang" "build/test_pty_ubsan$EXE" "${TRAP[@]}"
            "./build/test_pty_ubsan$EXE" --fuzz "$fuzz" --work build/test-work-ubsan | tail -n 1 | sed 's/^/UBSan (trap): /'
        else
            echo "test_pty UBSan (trap): skipped (no clang for this host that builds -fsanitize-trap=all; on Windows a MinGW-w64 clang)"
        fi
        if [ "$OS" = linux ]; then
            sanitizer_works "$cc" -fsanitize=address,undefined,float-cast-overflow ||
                die "test: the compiler cannot build with -fsanitize=address,undefined,float-cast-overflow (SANITIZE=0 to skip)"
            build_test "$cc" build/test_pty_asan "${SAN[@]}"
            ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1 ./build/test_pty_asan --fuzz "$fuzz" --work build/test-work-asan |
                tail -n 1 | sed 's/^/ASan + UBSan + LSan: /'
        fi
    fi
    build_lib
    # embedding: the public header and the archive alone (no -Isrc)
    "$cc" -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Iinclude -o "build/embed_test$EXE" test/embed_test.c "$LIB"
    "./build/embed_test$EXE"
    build_cli
    "$CLI" --selftest | tail -n 1
    if occ=$(other_compiler); then
        # shellcheck disable=SC2046
        "$occ" "${WARN[@]}" $(target_flags "$occ") $([ "$OS" = windows ] && echo -municode) -o "build/acuens-pty-alt$EXE" \
            "${LIB_SRC[@]}" src/apty_cli.c && alt="--cli2 build/acuens-pty-alt$EXE"
    else
        echo "acuens-pty-alt: skipped (no other compiler for this host; on Windows a MinGW-w64 one)"
    fi
    # shellcheck disable=SC2086
    "$py" -I test/cli_test.py --cli "$CLI" --helper "build/test_pty$EXE" --work build/cli $alt
    if [ -f "$WASM" ]; then
        if js=$(find_js); then
            "$js" test/wasm_test.mjs "$WASM"
        else
            echo "wasm_test: skipped (no node or bun)"
        fi
    else
        echo "wasm_test: skipped (no $WASM: ./build.sh wasm)"
    fi
}

# ------------------------------------------------------------------ audit

# apty_wcwidth.o built for macOS arm64 (Mach-O) and Linux aarch64 (ELF), freestanding, counted by test/audit.py as
# audit binaries counts it on those systems (otool -l and llvm-size -A for Mach-O, size -A for ELF)
cross_objects() {
    local c=$1 py t os o
    py=$(find_python) || die "audit: needs Python 3.8+"
    mkdir -p build/cross
    for t in arm64-apple-macos12:macos aarch64-linux-gnu:linux; do
        os=${t#*:}
        o=build/cross/apty_wcwidth-$os.o
        "$c" --target="${t%%:*}" -ffreestanding -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Iinclude -Isrc -c -o "$o" src/apty_wcwidth.c ||
            die "audit arm64: $c --target=${t%%:*} -c src/apty_wcwidth.c failed"
        if [ "$os" = macos ]; then
            "$py" -I test/audit.py --sections "$o" --os macos --via otool
            "$py" -I test/audit.py --sections "$o" --os macos --via size
        else
            "$py" -I test/audit.py --sections "$o" --os linux
        fi
    done
}

arm64_check() {
    local c d inc="" sys=()
    for c in clang "${CC:-}"; do
        [ -n "$c" ] && command -v "$c" >/dev/null 2>&1 && is_clang "$c" || continue
        cross_objects "$c"
        # windows.h, not a C header any libc has: a Linux /usr/include must never pass for MinGW's
        if ! echo '#include <windows.h>' | "$c" --target=aarch64-w64-mingw32 -x c -fsyntax-only - >/dev/null 2>&1; then
            d=$(dirname "$(command -v "$c")")
            for inc in "$d/../aarch64-w64-mingw32/include" "$d/../x86_64-w64-mingw32/include" "$d/../include" \
                /usr/aarch64-w64-mingw32/include /usr/x86_64-w64-mingw32/include /usr/share/mingw-w64/include; do
                [ -f "$inc/windows.h" ] && break
            done
            [ -f "$inc/windows.h" ] || { echo "audit arm64: skipped (no MinGW headers for clang)"; return 0; }
            if command -v cygpath >/dev/null 2>&1; then inc=$(cygpath -m "$inc"); fi
            sys=(-isystem "$inc")
        fi
        "$c" --target=aarch64-w64-mingw32 ${sys[@]+"${sys[@]}"} "${WARN[@]}" -fsyntax-only "${LIB_SRC[@]}" src/apty_cli.c test/test_pty.c \
            test/embed_test.c
        echo "audit arm64: ${#LIB_SRC[@]} library sources, the CLI and the tests compile for aarch64-w64-mingw32 with -Werror"
        return 0
    done
    echo "audit arm64: skipped (no clang)"
}

audit() {
    local py cc js
    py=$(find_python) || die "audit: needs Python 3.8+"
    cc=$(compiler)
    case ${1:-all} in
        binaries)
            [ -x "$CLI" ] || build_cli
            [ -f "$LIB" ] || build_lib
            "$py" -I test/audit.py --binaries build --os "$OS" --cli-max "$(cli_max "$cc")" --glibc-max "$GLIBC_MAX" ;;
        wasm)
            [ -f "$WASM" ] || build_wasm
            js=$(find_js || true)
            "$py" -I test/audit.py --wasm "$WASM" --wasm-max "$MAX_WASM" --exports "$(echo $WASM_EXPORTS)" ${js:+--js "$js"} ;;
        source) "$py" -I test/audit.py --source . ;;
        workflows) "$py" -I test/audit.py --workflows .github/workflows ;;
        privacy)
            if [ "${AUDIT_IDENTITY:-1}" = 0 ]; then "$py" -I test/audit.py --privacy . --any-author
            else "$py" -I test/audit.py --privacy .; fi ;;
        arm64) arm64_check ;;
        all)
            audit binaries
            audit wasm
            "$py" -I test/audit.py --source . --workflows .github/workflows
            audit privacy
            audit arm64
            echo "audit: all gates PASS" ;;
        *) die "audit: unknown part $1 (binaries, wasm, source, workflows, privacy, arm64, all)" ;;
    esac
}

case ${1:-all} in
    build) build ;;
    wasm) build_wasm ;;
    test) run_tests ;;
    bench) [ -x "$CLI" ] || build_cli; "$CLI" --bench ;;
    audit) audit "${2:-all}" ;;
    all) build; build_wasm; run_tests; "$CLI" --bench; audit all ;;
    *) die "unknown command $1 (build, wasm, test, bench, audit)" ;;
esac
