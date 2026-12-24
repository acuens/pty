#!/usr/bin/env python3
"""audit.py - the hard gates of acuens/pty, Python standard library only.

    audit.py --binaries build --os windows|linux|macos --cli-max N [--glibc-max 2.34]
    audit.py --wasm build/acuens-pty-vt.wasm --wasm-max 28000 --exports "apty_wasm_version ..." [--js node]
    audit.py --source .            layout, includes, no system call in the freestanding core, the ConPTY / Job
                                   Object / POSIX rules in the code, no PowerShell, ASCII and LF
    audit.py --workflows .github/workflows
    audit.py --privacy . [--any-author]
    audit.py --sections OBJ --os macos|linux|windows [--via otool|size]
                                   apty_wcwidth.o built for another system: its code and tables counted as there
"""
import glob
import os
import re
import subprocess
import sys

FAILS = []


def check(ok, msg):
    if not ok:
        FAILS.append(msg)
        print("FAIL " + msg)
    return ok


def read(path):
    with open(path, "rb") as f:
        return f.read()


def run(*cmd):
    try:
        p = subprocess.run(list(cmd), capture_output=True)
    except OSError as e:
        return 127, "", str(e)
    return p.returncode, p.stdout.decode("utf-8", "replace").replace("\r", ""), p.stderr.decode("utf-8", "replace")


def tool(*names):
    for n in names:
        for d in os.environ.get("PATH", "").split(os.pathsep):
            for ext in ("", ".exe"):
                if os.path.isfile(os.path.join(d, n + ext)):
                    return n
    return None


def tracked(root):
    rc, out, _ = run("git", "-C", root, "ls-files", "-z")
    if rc == 0 and out:
        return [f for f in out.split("\0") if f]
    files = []
    for d, dirs, fs in os.walk(root):
        dirs[:] = [x for x in dirs if x not in (".git", "build", ".venv", "__pycache__")]
        files += [os.path.relpath(os.path.join(d, f), root).replace("\\", "/") for f in fs]
    return files


def code_only(text):
    """C source without comments and string literals"""
    out, i, n = [], 0, len(text)
    while i < n:
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
            out.append(" ")
        elif text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
        elif text[i] in "\"'":
            q, j = text[i], i + 1
            while j < n and text[j] != q:
                j += 2 if text[j] == "\\" else 1
            out.append(q + q)
            i = j + 1
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


# PowerShell must not be in the repository; package installers must not be in build.sh nor, outside the two runner steps
# below, in the workflows. Spelled so that this file does not hold the words either.
PS_WORDS = re.compile("(?i)" + "power" + "shell|" + r"\bpw" + "sh\\b|\\.ps" + "1\\b")
INSTALLERS = re.compile(r"(?i)apt(-get)? +install|\bpac" + r"man\b|brew +install|choco +install|npm +(install|ci)\b|pip3? +install|\bwin" + "get\\b")

# ---------------------------------------------------------------- binaries

UCRT = re.compile(r"(?i)api-ms-win-crt-[a-z0-9-]+\.dll|ucrtbase\.dll|msvcrt\.dll")
CONPTY = ("CreatePseudoConsole", "ResizePseudoConsole", "ClosePseudoConsole")
LIB_OBJS = {"apty_util.o", "apty_wcwidth.o", "apty_vt.o", "apty_screen.o", "apty_self.o", "apty_win.o", "apty_posix.o"}


MACHO_SECT = re.compile(r"^__(text|const|cstring|literal\w*|data)$")
MACHO_SEGS = ("__TEXT", "__DATA_CONST", "__DATA")
GNU_SECT = re.compile(r"^\.(text|rdata|rodata|data)")


def llvm_tool(*names):
    """a tool on PATH, else in Debian's and Ubuntu's /usr/lib/llvm-*/bin"""
    t = tool(*names)
    if t:
        return t
    for n in names:
        for p in sorted(glob.glob("/usr/lib/llvm-*/bin/" + n), reverse=True):
            if os.access(p, os.X_OK):
                return p
    return None


def section_bytes(obj, osname, via=None):
    """the code and constant data of one object: (bytes, how, True), or (None, why, found) when the tool failed
    or saw no such section (found False: no tool for that format here). Never a silent 0. Mach-O: otool -l (Apple's
    or llvm-otool), __text / __const / __cstring / __literal* / __data of __TEXT, __DATA_CONST, __DATA; else
    llvm-size -A. ELF and COFF: size -A (llvm-size -A on a Mac, whose size has no -A), .text / .rdata / .rodata / .data."""
    if osname == "macos" and via != "size":
        ot = llvm_tool("otool", "llvm-otool")
        if ot:
            rc, out, err = run(ot, "-l", obj)
            if rc != 0:
                return None, "%s -l failed (exit %d): %s" % (ot, rc, (err or out).strip()[:200]), True
            total = n = 0
            for blk in re.split(r"(?m)^Section$", out)[1:]:
                f = dict(re.findall(r"(?m)^\s*(sectname|segname|size)\s+(\S+)", re.split(r"(?m)^Load command", blk)[0]))
                if MACHO_SECT.match(f.get("sectname", "")) and f.get("segname") in MACHO_SEGS and f.get("size", "").startswith("0x"):
                    total += int(f["size"], 16)
                    n += 1
            how = "%s -l, %d sections" % (os.path.basename(ot), n)
            return (total, how, True) if n else (None, how + ": no __text, __const, __cstring, __literal or __data", True)
        if via == "otool":
            return None, "no otool or llvm-otool", False
    if osname == "macos" or sys.platform == "darwin":
        sz = llvm_tool("llvm-size")
    else:
        sz = tool("size", "llvm-size")
    if not sz:
        return None, "no size tool for this object here", False
    rc, out, err = run(sz, "-A", obj)
    if rc != 0:
        return None, "%s -A failed (exit %d): %s" % (sz, rc, (err or out).strip()[:200]), True
    total = n = 0
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[1].isdigit() and (GNU_SECT.match(parts[0]) or MACHO_SECT.match(parts[0])):
            total += int(parts[1])
            n += 1
    how = "%s -A, %d sections" % (os.path.basename(sz), n)
    return (total, how, True) if n else (None, how + ": no code or data section", True)


def audit_sections(obj, osname, via):
    """apty_wcwidth.o for another system, counted as audit_binaries counts it there"""
    n, how, found = section_bytes(obj, osname, via)
    if not found:
        print("audit sections: %s (%s): skipped, %s" % (obj, osname, how))
        return
    if check(n is not None, "sections: %s (%s): %s" % (obj, osname, how)):
        check(0 < n < 3072, "sections: %s (%s): %d bytes of code and tables, limit 3072 (%s)" % (obj, osname, n, how))
        if not FAILS:
            print("audit sections: %s (%s): %d B of code and tables, under 3072 (%s)" % (obj, osname, n, how))


def audit_binaries(d, osname, cli_max, glibc_max):
    exe = ".exe" if osname == "windows" else ""
    notes = []
    path = os.path.join(d, "acuens-pty" + exe)
    if check(os.path.isfile(path), "binaries: %s missing" % path):
        size = os.path.getsize(path)
        check(size <= cli_max, "binaries: acuens-pty is %d bytes, limit %d" % (size, cli_max))
        note = "acuens-pty %d B (limit %d, %d to spare)" % (size, cli_max, cli_max - size)
        if osname == "windows":
            od = tool("objdump", "llvm-objdump")
            rc, pe, _ = run(od, "-p", path)
            dlls = re.findall(r"DLL Name: (\S+)", pe)
            bad = [x for x in dlls if x.lower() != "kernel32.dll" and not UCRT.fullmatch(x)]
            check(dlls and not bad, "binaries: acuens-pty imports %s (allowed: KERNEL32 and the UCRT / MSVCRT)" % bad)
            check(not any(re.search(r"\b%s\b" % f, pe) for f in CONPTY), "binaries: ConPTY is imported statically (it must come from GetProcAddress)")
            check(re.search(r"\bGetProcAddress\b", pe) and re.search(r"\bGetModuleHandleA\b", pe), "binaries: no GetProcAddress / GetModuleHandleA")
            for flag in ("DYNAMIC_BASE", "HIGH_ENTROPY_VA", "NX_COMPAT"):
                check(flag in pe, "binaries: acuens-pty lacks %s" % flag)
            ucrt = len([x for x in dlls if UCRT.fullmatch(x)])
            note += ", imports KERNEL32 + %d UCRT sets (ConPTY through GetProcAddress), DYNAMIC_BASE HIGH_ENTROPY_VA NX_COMPAT" % ucrt
        elif osname == "linux":
            re_ = tool("readelf", "llvm-readelf")
            _, dyn, _ = run(re_, "-dW", path)
            _, seg, _ = run(re_, "-lW", path)
            _, syms, _ = run(re_, "--dyn-syms", "-W", path)
            needed = re.findall(r"\(NEEDED\).*\[(.*)\]", dyn)
            check(needed == ["libc.so.6"], "binaries: NEEDED %s (allowed: libc.so.6, never libutil)" % needed)
            check("PIE" in dyn, "binaries: not a PIE")
            check("GNU_RELRO" in seg and ("BIND_NOW" in dyn or "NOW" in dyn), "binaries: no full RELRO")
            stack = [ln for ln in seg.splitlines() if "GNU_STACK" in ln]
            check(stack and "RWE" not in stack[0], "binaries: an executable stack")
            check(not re.search(r" (openpty|forkpty|login_tty|dlopen)(@|\s|$)", syms), "binaries: imports openpty, forkpty, login_tty or dlopen")
            vers = sorted({tuple(int(x) for x in v.split(".")) for v in re.findall(r"GLIBC_([0-9.]+)", syms)})
            newest = ".".join(str(x) for x in vers[-1]) if vers else "none"
            check(not vers or vers[-1] <= tuple(int(x) for x in glibc_max.split(".")), "binaries: needs GLIBC_%s" % newest)
            note += ", NEEDED libc.so.6 only, PIE, full RELRO, NX stack, newest GLIBC_%s" % newest
        elif osname == "macos":
            rc, libs, _ = run("otool", "-L", path)
            deps = [ln.strip().split()[0] for ln in libs.splitlines()[1:] if ln.strip()]
            check(deps and all(x.startswith("/usr/lib/libSystem.B.dylib") for x in deps), "binaries: links %s (allowed: libSystem)" % deps)
            note += ", links %s only" % ", ".join(deps)
        rc, out, _ = run(path, "--selftest")
        check(rc == 0 and "all PASS" in out, "binaries: --selftest failed:\n%s" % out)
        notes.append(note + ", --selftest PASS")
    lib = os.path.join(d, "libacuens_pty.a")
    if check(os.path.isfile(lib), "binaries: libacuens_pty.a missing"):
        rc, out, _ = run(tool("nm", "llvm-nm"), "-g", "--defined-only", lib)
        syms = [s for s in re.findall(r"^[0-9a-fA-F]+ [TDRBCSV] (\S+)$", out, re.M) if not s.startswith(".")]
        bad = [s for s in syms if not re.match(r"_?apty_", s)]
        check(syms and not bad, "binaries: libacuens_pty.a defines symbols outside apty_: %s" % bad[:10])
        check(not any(re.fullmatch(r"_?w?main", s) for s in syms), "binaries: libacuens_pty.a defines main")
        rc, members, _ = run(tool("ar", "llvm-ar"), "t", lib)
        members = {m.strip() for m in members.splitlines() if m.strip() and not m.strip().startswith("__.SYMDEF")}
        check(rc == 0 and members == LIB_OBJS, "binaries: libacuens_pty.a holds %s (want %s)" % (sorted(members), sorted(LIB_OBJS)))
        notes.append("libacuens_pty.a: %d objects, all apty_*.o, no CLI or WASM glue; %d global symbols, all apty_, no main" % (len(members), len(syms)))
    wobj = os.path.join(d, "obj", "apty_wcwidth.o")
    if os.path.isfile(wobj):
        n, how, _ = section_bytes(wobj, osname)
        if check(n is not None, "binaries: apty_wcwidth.o: %s" % how):
            check(0 < n < 3072, "binaries: apty_wcwidth code and tables are %d bytes, limit 3072 (%s)" % (n, how))
            notes.append("apty_wcwidth: %d B of code and tables (%s)" % (n, how))
    if not FAILS:
        print("audit binaries (%s): %s" % (osname, "; ".join(notes)))


# ---------------------------------------------------------------- wasm


def leb(b, i):
    v = s = 0
    while True:
        c = b[i]
        i += 1
        v |= (c & 0x7F) << s
        s += 7
        if c < 0x80:
            return v, i


def audit_wasm(path, limit, exports, js):
    b = read(path)
    check(b[:8] == b"\0asm\x01\0\0\0", "wasm: not a WebAssembly 1 module")
    check(len(b) <= limit, "wasm: %d bytes, limit %d" % (len(b), limit))
    i, imports, names, customs, sections = 8, 0, [], 0, []
    while i < len(b):
        sid = b[i]
        size, j = leb(b, i + 1)
        body = b[j:j + size]
        sections.append(sid)
        if sid == 0:
            customs += 1
        elif sid == 2:
            imports, _ = leb(body, 0)
        elif sid == 7:
            n, k = leb(body, 0)
            for _ in range(n):
                ln, k = leb(body, k)
                names.append(body[k:k + ln].decode())
                k += ln + 1
                _, k = leb(body, k)
        i = j + size
    want = set(exports.split()) | {"memory"}
    check(imports == 0 and 2 not in sections, "wasm: %d imports (allowed: none)" % imports)
    check(set(names) == want, "wasm: exports %s, want %s" % (sorted(set(names) ^ want), sorted(want)))
    check(customs == 0, "wasm: %d custom sections (names, producers: strip them)" % customs)
    ran = "no node or bun: not run"
    if js:
        rc, out, err = run(js, "test/wasm_test.mjs", path)
        check(rc == 0 and "wasm_test: PASS" in out, "wasm: test/wasm_test.mjs failed in %s:\n%s%s" % (js, out, err))
        ran = "test/wasm_test.mjs PASS in %s" % js
    if not FAILS:
        print("audit wasm: %d bytes (limit %d), 0 imports (no import section), exactly %d exports + memory, no custom section; %s" % (
            len(b), limit, len(want) - 1, ran))


# ---------------------------------------------------------------- source

CORE = ["src/apty_util.c", "src/apty_wcwidth.c", "src/apty_vt.c", "src/apty_screen.c", "src/apty_self.c", "src/apty_wasm.c"]
LAYOUT = ["LICENSE", "README.md", "README_CN.md", "CHANGELOG.md", "AGENTS.md", "build.sh", ".gitignore", ".gitattributes", "compile_flags.txt",
          ".github/workflows/ci.yml", ".github/workflows/release.yml", "docs/ARCHITECTURE.md", "skills/acuens-pty/SKILL.md", "include/acuens_pty.h",
          "src/apty_internal.h", "src/apty_win.c", "src/apty_posix.c", "src/apty_cli.c", "test/test_pty.c", "test/embed_test.c", "test/cli_test.py",
          "test/wasm_test.mjs", "test/audit.py"] + CORE
POSIX_H = {"errno.h", "fcntl.h", "poll.h", "signal.h", "stdlib.h", "sys/ioctl.h", "sys/stat.h", "sys/types.h", "sys/wait.h", "termios.h", "time.h",
           "unistd.h", "sys/syscall.h"}
ALLOWED = {
    "include/acuens_pty.h": {"stddef.h", "stdint.h"},
    "src/apty_internal.h": {"acuens_pty.h"},
    "src/apty_win.c": {"windows.h", "stdlib.h", "apty_internal.h"},
    "src/apty_posix.c": POSIX_H | {"apty_internal.h"},
    "src/apty_cli.c": {"windows.h", "fcntl.h", "io.h", "signal.h", "errno.h", "time.h", "unistd.h", "stdio.h", "stdlib.h", "string.h", "apty_internal.h"},
    "test/test_pty.c": {"windows.h", "direct.h", "errno.h", "fcntl.h", "signal.h", "sys/ioctl.h", "sys/stat.h", "time.h", "unistd.h", "stdio.h",
                        "stdlib.h", "string.h", "apty_internal.h"},
    "test/embed_test.c": {"stdio.h", "stdlib.h", "string.h", "acuens_pty.h"},
}
for _f in CORE:
    ALLOWED[_f] = {"apty_internal.h"}
API = ["apty_strerror", "apty_version", "apty_set_allocator", "apty_free", "apty_spawn", "apty_read", "apty_write", "apty_poll", "apty_poll_stdin",
       "apty_resize", "apty_signal", "apty_wait", "apty_kill", "apty_close", "apty_pid", "apty_backend_name", "apty_backend_available",
       "apty_tty_isatty", "apty_tty_size", "apty_tty_enter_raw", "apty_tty_restore", "apty_wcwidth", "apty_vt_new", "apty_vt_feed", "apty_vt_reset",
       "apty_vt_free", "apty_screen_new", "apty_screen_free", "apty_screen_feed", "apty_screen_resize", "apty_screen_row", "apty_screen_row_gen",
       "apty_screen_scrollback_count", "apty_screen_scrollback_row", "apty_screen_cursor", "apty_screen_modes", "apty_screen_title",
       "apty_screen_cwd", "apty_screen_link", "apty_screen_is_dirty", "apty_screen_clear_dirty", "apty_screen_dump_text", "apty_selftest"]
ERRORS = ["APTY_OK", "APTY_EOF", "APTY_WOULDBLOCK", "APTY_TIMEOUT", "APTY_ERR_ARG", "APTY_ERR_NOMEM", "APTY_ERR_IO", "APTY_ERR_NOT_FOUND",
          "APTY_ERR_PERM", "APTY_ERR_SPAWN", "APTY_ERR_UNSUPPORTED", "APTY_ERR_STATE", "APTY_ERR_LIMIT"]
# the freestanding core: no C library and no operating system
OS_CALLS = re.compile(r"(?<![\w.>])(?:malloc|calloc|realloc|free|f?printf|s?n?printf|puts|fputs|fopen|fread|fwrite|memcpy|memset|memmove|strlen|"
                      r"strcmp|strcpy|getenv|exit|_exit|abort|time|clock|read|write|open|close|ioctl|poll|fork|exec\w*|kill|signal|sigaction|"
                      r"[A-Z][a-z]+[A-Z]\w*)\s*\(")
LIBM = re.compile(r"#\s*include\s*<(?:math|tgmath|complex|fenv)\.h>")
THIRD = re.compile(r"(?i)#\s*include\s*[<\"](?:vterm|libvterm|winpty|pty\.h|util\.h|libutil|pthread)")


def func_body(code, name):
    m = re.search(r"\n[^\n;]*\b%s\([^;{]*\)\s*\{" % re.escape(name), code)
    if not m:
        return ""
    i, depth = m.end(), 1
    while i < len(code) and depth:
        depth += {"{": 1, "}": -1}.get(code[i], 0)
        i += 1
    return code[m.end():i]


def in_order(text, *needles):
    pos = -1
    for n in needles:
        p = text.find(n, pos + 1)
        if p < 0:
            return False
        pos = p
    return True


def audit_source(root):
    files = tracked(root)
    n = 0
    for f in LAYOUT:
        n += 1
        check(f in files or os.path.isfile(os.path.join(root, f)), "source: %s missing" % f)
    for f in files:
        b = read(os.path.join(root, f))
        n += 1
        check(not f.lower().endswith(".ps" + "1"), "source: %s is a PowerShell script" % f)
        if not re.search(r"\.(c|h|py|sh|md|yml|txt|mjs)$|^LICENSE$|^\.git", f):
            continue
        check(b"\r\n" not in b, "source: %s has CRLF line endings" % f)
        if f.startswith(("src/", "include/", ".github/")) or f in ("build.sh", "test/audit.py", "compile_flags.txt"):
            check(all(c < 128 for c in b), "source: %s has non-ASCII bytes" % f)
        else:
            try:
                b.decode("utf-8")
            except UnicodeDecodeError:
                check(False, "source: %s is not UTF-8" % f)
        if f.endswith((".sh", ".py", ".mjs", ".yml", ".c", ".h")) and f != "test/audit.py":
            check(not PS_WORDS.search(b.decode("utf-8", "replace")), "source: %s mentions or calls PowerShell" % f)
    for f in [x for x in files if x.endswith((".c", ".h"))]:
        text = read(os.path.join(root, f)).decode("utf-8")
        code = code_only(text)
        inc = re.findall(r"^\s*#\s*include\s*[<\"]([^>\"]+)[>\"]", text, re.M)
        allow = ALLOWED.get(f, {"apty_internal.h"})
        n += 5
        check(not [i for i in inc if i not in allow], "source: %s includes %s" % (f, [i for i in inc if i not in allow]))
        check(not LIBM.search(text), "source: %s includes math.h" % f)
        check(not THIRD.search(text), "source: %s includes a third-party or libutil / pthread header" % f)
        check(not re.search(r"#\s*define\s+_GNU_SOURCE", text) and "__int128" not in code, "source: %s defines _GNU_SOURCE or uses __int128" % f)
        check(not re.search(r"(?<![\w.>])(?:openpty|forkpty|login_tty|ptsname)\s*\(", code), "source: %s calls openpty, forkpty, login_tty or ptsname" % f)
        if f in CORE:
            m = OS_CALLS.search(code)
            n += 1
            check(not m, "source: %s (freestanding core) calls %s" % (f, m.group(0) if m else ""))
        if f.startswith("src/") and f != "src/apty_win.c":
            check(not re.search(r"(?<![\w.>])(?:LoadLibrary\w*|GetProcAddress)\s*\(", code), "source: %s loads a library (only apty_win.c may)" % f)
    h = read(os.path.join(root, "include/acuens_pty.h")).decode()
    check('#define APTY_VERSION "1.0.0"' in h and '#define APTY_SCHEMA "acuens-pty/1"' in h and 'extern "C"' in h, "source: version, schema, extern C")
    for fn in API:
        n += 1
        check(re.search(r"\b%s\(" % fn, h), "source: acuens_pty.h lacks %s" % fn)
    for e in ERRORS:
        n += 1
        check(re.search(r"#define %s\b" % e, h), "source: acuens_pty.h lacks %s" % e)
    check(not re.search(r"\b(HANDLE|DWORD|pid_t|termios|winsize|HPCON)\b", code_only(h)), "source: the public header leaks an OS type")
    # Windows: the ConPTY rules
    w = code_only(read(os.path.join(root, "src/apty_win.c")).decode())
    wt = read(os.path.join(root, "src/apty_win.c")).decode()
    spawn, close = func_body(w, "apty_spawn"), func_body(w, "apty_close")
    rules = [
        (all('GetProcAddress(k, "%s")' % f in wt for f in CONPTY) and 'GetModuleHandleA("kernel32.dll")' in wt and
         not any(re.search(r"(?<![\w.>])%s\s*\(" % f, w) for f in CONPTY), "ConPTY resolved with GetProcAddress(GetModuleHandleA(\"kernel32.dll\"))"),
        ("JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE" in w and "BREAKAWAY" not in w and "CreateJobObjectW(0, 0)" in w, "a Job Object with KILL_ON_JOB_CLOSE, no breakaway"),
        ("CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT" in spawn, "CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | "
                                                                                              "CREATE_UNICODE_ENVIRONMENT"),
        (in_order(spawn, "CreateProcessW(", "AssignProcessToJobObject(", "TerminateProcess(", "ResumeThread("), "into the job before ResumeThread, "
                                                                                                               "TerminateProcess when that fails"),
        ("PSEUDOCONSOLE_INHERIT_CURSOR" not in w and "p_create(size, in_read, out_write, 0, &p->pc)" in w, "no PSEUDOCONSOLE_INHERIT_CURSOR"),
        ("acuens_pty_out_" in wt and "FILE_FLAG_OVERLAPPED" in w and "PIPE_ACCESS_INBOUND" in w and "WaitForMultipleObjects(" in w and
         "CreateThread" not in w, "an overlapped inbound named pipe and WaitForMultipleObjects, no thread"),
        (in_order(spawn, "ResumeThread(", "close_h(&in_read)", "close_h(&out_write)"), "the client ends closed right after the process starts"),
        (in_order(close, "TerminateJobObject(", "CancelIoEx(", "close_h(&p->out_read)", "close_h(&p->in_write)", "p_close(p->pc)", "close_h(&p->job)"),
         "apty_close: TerminateJobObject, CancelIoEx, our pipe ends, then ClosePseudoConsole, then the job"),
        ('"TERM=xterm-256color"' in wt and '"COLORTERM=truecolor"' in wt and "qsort(" in w, "TERM / COLORTERM defaults, a sorted environment block"),
        ("TerminateJobObject(p->job, EXIT_KILLED)" in w and '"\\x03"' in wt and '"\\x04"' in wt, "Ctrl+C and Ctrl+D as bytes, TERM / KILL end the job"),
    ]
    for ok, what in rules:
        n += 1
        check(ok, "source: apty_win.c: " + what)
    p = code_only(read(os.path.join(root, "src/apty_posix.c")).decode())
    pt = read(os.path.join(root, "src/apty_posix.c")).decode()
    in_child = func_body(p, "child") + func_body(p, "close_from") + func_body(p, "report")
    rules = [
        ("posix_openpt(O_RDWR | O_NOCTTY)" in p and "grantpt(" in p and "unlockpt(" in p and "ptsname_r(" in p and "TIOCPTYGNAME" in p,
         "posix_openpt, grantpt, unlockpt, ptsname_r / TIOCPTYGNAME"),
        (in_order(func_body(p, "child"), "setsid()", "TIOCSCTTY", "dup2(slave, 0)", "close_from(4, max_fd)", "chdir(", "execve(exe, argv, envp)"),
         "the child: setsid, TIOCSCTTY, dup2, close the rest, chdir, execve with the environment built before fork"),
        (in_child and not re.search(r"\b(sysconf|malloc|calloc|realloc|free|apty__alloc|apty__free|execvp|execlp|execl|getenv|setenv|putenv|printf|"
                                    r"fprintf|snprintf|strerror|exit)\s*\(|\benviron\b", in_child),
         "the child calls no sysconf, allocator, execvp, getenv, stdio or exit and leaves environ alone"),
        (in_order(func_body(p, "apty_spawn"), "sysconf(_SC_OPEN_MAX)", "find_program(", "fork()") and "S_ISREG(" in func_body(p, "find_program"),
         "sysconf(_SC_OPEN_MAX) and the PATH search (execvp's rules) before fork"),
        (in_order(func_body(p, "apty_spawn"), "unlockpt(", "open(name, O_RDWR | O_NOCTTY | O_CLOEXEC)", "ioctl(slave, TIOCSWINSZ", "F_SETFL", "fork()") and
         not re.search(r"TIOCSWINSZ|F_SETFL", func_body(p, "apty_spawn").split("open(name", 1)[0]) and "read_ahead(p)" in func_body(p, "apty_wait"),
         "macOS: the slave opened before the size and O_NONBLOCK are set (ENOTTY before that), apty_wait reads ahead (an exit waits for its output)"),
        ("_exit(127)" in p and "syscall(SYS_pipe2, ep, O_CLOEXEC) < 0) goto fail" in p and
         "pipe(ep) < 0 || set_cloexec(ep[0]) < 0 || set_cloexec(ep[1]) < 0) goto fail" in p and "F_GETFD" in func_body(p, "set_cloexec") and
         len(re.findall(r"\bset_cloexec\(", p)) - 1 == len(re.findall(r"\bset_cloexec\([^()]*\) < 0", p)),
         "the exec error pipe: pipe2 with O_CLOEXEC on Linux, pipe and a checked FD_CLOEXEC on macOS, every set_cloexec checked, _exit(127)"),
        ("kill(-p->pid" in p and "errno == EIO" in p and "WNOHANG" in p and "poll(" in p, "signals to the process group, EIO is the end, poll + WNOHANG"),
        ("SIGPIPE" in p and "SIGTSTP" in p and "SIGCHLD" in p and "SIG_DFL" in p, "default signals in the child"),
        ('"TERM=xterm-256color"' in pt and '"COLORTERM=truecolor"' in pt, "TERM / COLORTERM defaults"),
    ]
    for ok, what in rules:
        n += 1
        check(ok, "source: apty_posix.c: " + what)
    sh = read(os.path.join(root, "build.sh")).decode()
    for pat, what in ((r"declare -A", "associative arrays"), (r"\$\{\w+,,\}|\$\{\w+\^\^\}", "case conversion"), (r"\bmapfile\b|\breadarray\b", "mapfile"),
                      (r"\|&|&>>", "|& or &>>"), (r"(?<![\w-])-l(m|util|pthread)\b", "-lm, -lutil or -lpthread"),
                      (r"/home/|(?<![A-Za-z])[A-Za-z]:[\\/]", "a machine path"), (r"\bcoproc\b", "coproc")):
        n += 1
        check(not re.search(pat, sh), "source: build.sh uses %s" % what)
    check(sh.startswith("#!/usr/bin/env bash") and "set -euo pipefail" in sh, "source: build.sh header")
    check("-std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -ffp-contract=off" in sh and "-march=native" not in sh, "source: build.sh warning flags")
    check("-fsanitize=undefined,float-cast-overflow -fsanitize-trap=all" in sh and "aarch64-w64-mingw32" in sh and "--target=wasm32" in sh and
          "-nostdlib" in sh, "source: build.sh trapping UBSan, ARM64 and the freestanding WASM")
    check(not INSTALLERS.search(sh), "source: build.sh installs software")
    rc, out, _ = run("git", "-C", root, "ls-files", "-s", "--", "build.sh", "*.py")
    if rc == 0 and out.strip():
        for line in out.splitlines():
            mode, path = line.split()[0], line.split("\t", 1)[1]
            n += 1
            first = read(os.path.join(root, path))[:2]
            check(mode == "100755" or first != b"#!", "source: %s starts with #! but is mode %s in git" % (path, mode))
    skill = read(os.path.join(root, "skills/acuens-pty/SKILL.md")).decode()
    check(80 <= skill.count("\n") <= 110, "source: SKILL.md has %d lines (80 to 110)" % skill.count("\n"))
    if not FAILS:
        print("audit source: layout of %d files; the public header includes stddef.h and stdint.h only, shows no OS type, has the whole API "
              "and every status; the core (%d files) includes apty_internal.h only and calls no C library or OS function; LoadLibrary / "
              "GetProcAddress only in apty_win.c; ConPTY from GetProcAddress, KILL_ON_JOB_CLOSE without breakaway, the job before "
              "ResumeThread, no INHERIT_CURSOR, an overlapped pipe, the close order; posix_openpt without libutil, the slave opened before anything is set, the child's order and "
              "async-signal-safe calls up to execve (sysconf and the PATH search before fork), the close-on-exec error pipe (pipe2 on Linux, "
              "a checked FD_CLOEXEC on macOS), process groups, EIO; no math.h, openpty, _GNU_SOURCE, third-party header, -lutil, -lm or "
              "-lpthread; no PowerShell anywhere; Bash 3.2-safe build.sh that installs nothing; ASCII sources, UTF-8 docs, LF (%d checks)"
              % (len(LAYOUT), len(CORE), n))


# ---------------------------------------------------------------- workflows

PINS = {"actions/checkout": "3d3c42e5aac5ba805825da76410c181273ba90b1", "actions/upload-artifact": "cf430e030ddbb5b0abf93d22962f4752f3646cd9",
        "actions/download-artifact": "9000827ccba6bdab643e8b6fd33ac0654aef8333",
        "actions/attest-build-provenance": "4d101475d8b20a2381f78447822ac1eab6504dd8"}


def yaml_lines_ok(text, name):
    block = None
    for i, line in enumerate(text.split("\n"), 1):
        if "\t" in line:
            check(False, "workflows: %s:%d has a tab" % (name, i))
        s = line.strip()
        ind = len(line) - len(line.lstrip(" "))
        if block is not None:
            if s and ind <= block:
                block = None
            else:
                continue
        if not s or s.startswith("#"):
            continue
        if ind % 2:
            check(False, "workflows: %s:%d odd indentation" % (name, i))
        m = re.match(r"^(?:- )?([A-Za-z0-9_.-]+|'[^']*'|\"[^\"]*\"):(?:\s+(.*))?$", s)
        if m and m.group(2):
            v = re.sub(r"\s+#.*$", "", m.group(2))
            if v in ("|", ">", "|-", ">-"):
                block = ind
            elif not (v[0] in "'\"[{" or re.match(r"^\$\{\{.*\}\}$", v)) and ": " in v:
                check(False, "workflows: %s:%d an unquoted value with ': '" % (name, i))


# The only installing a workflow may do: on the one-off cloud runners, what the image lacks, only when it lacks it, in bash.
# build.sh installs nothing (audit_source), on the cloud as on any machine.
PREP_LINUX = """      - name: Ensure Clang and lld for wasm32 (Linux runner)
        if: runner.os == 'Linux'
        run: |
          if ! command -v wasm-ld >/dev/null 2>&1 && ! ls /usr/lib/llvm-*/bin/wasm-ld >/dev/null 2>&1; then
            sudo apt-get update -qq
            sudo apt-get """ + "install" + """ -y -qq clang lld
          fi
"""
PREP_WINDOWS = """      - name: Ensure MinGW-w64 UCRT64 GCC on PATH (Windows runner)
        if: runner.os == 'Windows'
        run: |
          if [ ! -x /c/msys64/ucrt64/bin/gcc.exe ]; then
            /c/msys64/usr/bin/pac""" + """man.exe -Sy --noconfirm --needed mingw-w64-ucrt-x86_64-gcc
          fi
          echo "C:\\\\msys64\\\\ucrt64\\\\bin" >> "$GITHUB_PATH"
"""


def job_text(t, name):
    """the lines of one job of a workflow"""
    m = re.search(r"(?m)^  %s:\n" % re.escape(name), t)
    if not m:
        return ""
    e = re.search(r"(?m)^  [A-Za-z0-9_-]+:\n", t[m.end():])
    return t[m.start():m.end() + (e.start() if e else len(t) - m.end())]


def step_texts(t):
    """every step of a workflow, its lines joined"""
    out, cur = [], None
    for line in t.split("\n"):
        if line.startswith("      - "):
            cur = [line]
            out.append(cur)
        elif cur is not None and (not line.strip() or line.startswith("        ")):
            cur.append(line)
        else:
            cur = None
    return ["\n".join(s) for s in out]


def before(text, first, then):
    i, j = text.find(first), text.find(then)
    return 0 <= i < j


def audit_workflows(d):
    ci = read(os.path.join(d, "ci.yml")).decode()
    rel = read(os.path.join(d, "release.yml")).decode()
    for name, t in (("ci.yml", ci), ("release.yml", rel)):
        yaml_lines_ok(t, name)
        check(re.search(r"^on:\n  workflow_dispatch:", t, re.M) and not re.search(r"^\s+(push|pull_request|schedule):", t, re.M),
              "workflows: %s must start by hand only" % name)
        for use in re.findall(r"uses: (\S+)", t):
            act, _, ref = use.partition("@")
            check(act in PINS and ref == PINS[act], "workflows: %s uses %s not pinned to the agreed commit" % (name, use))
        check("ubuntu-24.04" in t and "macos-26" in t and "windows-latest" in t, "workflows: %s runners" % name)
        check("retention-days: 1" in t and "persist-credentials: false" in t, "workflows: %s artifact retention / credentials" % name)
        check(not PS_WORDS.search(t), "workflows: %s uses PowerShell" % name)
        rest = t.replace(PREP_LINUX, "").replace(PREP_WINDOWS, "")
        check(not INSTALLERS.search(rest), "workflows: %s installs software outside the two runner steps (lld on Linux, UCRT64 GCC on "
              "Windows, each only when missing)" % name)
        check(re.search(r"^defaults:\n  run:\n    shell: bash$", t, re.M) and set(re.findall(r"shell: *(\S+)", t)) == {"bash"},
              "workflows: %s runs bash, and only bash, on every system" % name)
    check("all_platforms" in ci and "CC: clang" in ci and "AUDIT_IDENTITY: 0" in ci and "./build.sh wasm" in ci, "workflows: ci (Clang, WASM, all_platforms)")
    for name, jt, prep, then in (("ci.yml linux", job_text(ci, "linux"), PREP_LINUX, "./build.sh wasm"),
                                 ("ci.yml other", job_text(ci, "other"), PREP_WINDOWS, "./build.sh build"),
                                 ("release.yml build", job_text(rel, "build"), PREP_LINUX, "./build.sh wasm"),
                                 ("release.yml build", job_text(rel, "build"), PREP_WINDOWS, "./build.sh build")):
        check(before(jt, prep, then), "workflows: %s: the runner step %r must come before %s" % (name, prep.split("\n")[0].split(": ", 1)[1], then))
    ups = [s for s in step_texts(job_text(rel, "build")) if "upload-artifact@" in s]
    check(len(ups) == 2 and "name: programs-${{ matrix.platform }}" in ups[0] and ".wasm" not in ups[0] and "name: programs-wasm" in ups[1] and
          "if: runner.os == 'Linux'" in ups[1] and "build/acuens-pty-vt-${{ inputs.tag }}.wasm" in ups[1],
          "workflows: release.yml build: the program and, on Linux only, the WASM module (programs-wasm) as two artifacts")
    for needle in ("Extract release highlights", "### What's changed", "### Highlights", "**Full Changelog**", "release-changelog", "path: notes",
                   "SHA256SUMS.txt", "acuens-release.json", "attest-build-provenance", "dry_run", "APTY_VERSION", "git archive", "gh release create",
                   "acuens-pty-vt"):
        check(needle in rel, "workflows: release.yml lacks %r" % needle)
    try:
        import yaml
        for t in (ci, rel):
            yaml.safe_load(t)
        parsed = "PyYAML parses both"
    except ImportError:
        parsed = "PyYAML not installed: line checks only"
    if not FAILS:
        print("audit workflows: ci.yml and release.yml start by hand only, the four actions pinned to the agreed commits, ubuntu-24.04 / "
              "macos-26 / windows-latest, bash everywhere and no PowerShell; nothing installed but, on the cloud runners and only when missing, "
              "lld (Linux, before the WASM build) and MSYS2 UCRT64 GCC put on PATH (Windows, before the build); artifacts kept 1 day, the "
              "WASM module its own artifact; release notes standard "
              "(CHANGELOG section, git log fallback, Full Changelog), SHA256SUMS.txt, acuens-release.json, SLSA attestation; %s" % parsed)


# ---------------------------------------------------------------- privacy

def banned_words():
    """private code and machine names: never in the repository"""
    return [("iz" + "an"), ("virtual" + "box")]


USER = re.compile(r"(?i)\b" + "de" + "an" + r"\b")
PRIV = [("a Windows user directory", re.compile(rb"(?i)\b[a-z]:[/\\]+(?:users|home)[/\\]+[a-z0-9._-]+")),
        ("an MSYS drive path to a user directory", re.compile(rb"(?i)/[a-z]/(?:users|home)/[a-z0-9._-]+")),
        ("a Unix home directory", re.compile(rb"/(?:home|Users)/[a-z][a-z0-9._-]+/")),
        ("a Windows host name", re.compile(rb"\bDESKTOP-[A-Z0-9]{6,}\b")),
        ("a GitHub token", re.compile(rb"github_pat_[A-Za-z0-9_]{20,}|\bgh[pousr]_[A-Za-z0-9]{30,}")),
        ("a private key", re.compile(rb"-----BEGIN [A-Z ]*PRIV" + rb"ATE KEY-----")),
        ("an API key", re.compile(rb"\bsk-[A-Za-z0-9]{32,}|\bAKIA[0-9A-Z]{16}\b"))]
EMAIL = re.compile(rb"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}")
EMAIL_OK = re.compile(rb"[0-9]+\+[a-z0-9-]+@users\.noreply\.github\.com|noreply@github\.com")
IDENTITY = "Acuens <367625276+acuens@users.noreply.github.com>"


def leaks(data):
    out = [what for what, rx in PRIV if rx.search(data)]
    out += ["an e-mail address %s" % m.group(0).decode("utf-8", "replace") for m in EMAIL.finditer(data) if not EMAIL_OK.fullmatch(m.group(0))]
    low = data.lower()
    out += ["a private name" for wd in banned_words() if wd.encode() in low]
    if USER.search(data.decode("utf-8", "replace")):
        out.append("this machine's user name")
    return out


OFFICIAL = re.compile(r"https://github\.com/acuens/pty(?:\.git)?/?")


def audit_privacy(root, any_author):
    nfiles = nobj = 0
    remotes = []
    for f in tracked(root):
        p = os.path.join(root, f)
        if os.path.isfile(p):
            nfiles += 1
            for what in leaks(read(p)):
                check(False, "privacy: %s in %s" % (what, f))
    rc, out, _ = run("git", "-C", root, "cat-file", "--batch-all-objects", "--batch-check")
    if rc == 0:
        for line in out.splitlines():
            sha = line.split()[0]
            rc2, body, _ = run("git", "-C", root, "cat-file", "-p", sha)
            nobj += 1
            for what in leaks(body.encode("utf-8", "replace")):
                check(False, "privacy: %s in git object %s" % (what, sha))
        rc, who, _ = run("git", "-C", root, "log", "--all", "--format=%an <%ae>%n%cn <%ce>")
        if not any_author and rc == 0:
            for w in set(who.split("\n")) - {""}:
                check(w == IDENTITY, "privacy: commit identity %s (want %s)" % (w, IDENTITY))
        rc, tags, _ = run("git", "-C", root, "tag")
        check(any_author or not tags.strip(), "privacy: tags exist before the release")
        rc, rem, _ = run("git", "-C", root, "remote", "-v")
        for name, url in sorted({tuple(ln.split()[:2]) for ln in rem.splitlines() if len(ln.split()) >= 2}):
            ok = bool(OFFICIAL.fullmatch(url)) or (any_author and not leaks(url.encode()))
            remotes.append(name)
            check(ok, "privacy: remote %s is not https://github.com/acuens/pty" % name)
    if not FAILS:
        print("audit privacy: %d tracked files and %d git objects without personal paths, host or user names, tokens, keys, e-mail addresses "
              "other than GitHub noreply or private names; %s; remotes: %s" % (nfiles, nobj, "any author accepted" if any_author else
                                                                               "every commit by " + IDENTITY + ", no tag", ", ".join(remotes) or "none"))


def main(argv):
    a = argv[1:]
    if not a:
        print(__doc__)
        return 2
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="backslashreplace")
    get = lambda k, d=None: a[a.index(k) + 1] if k in a else d
    if "--binaries" in a:
        audit_binaries(get("--binaries"), get("--os"), int(get("--cli-max")), get("--glibc-max", "2.34"))
    if "--wasm" in a:
        audit_wasm(get("--wasm"), int(get("--wasm-max")), get("--exports", ""), get("--js"))
    if "--source" in a:
        audit_source(get("--source"))
    if "--workflows" in a:
        audit_workflows(get("--workflows"))
    if "--privacy" in a:
        audit_privacy(get("--privacy"), "--any-author" in a)
    if "--sections" in a:
        audit_sections(get("--sections"), get("--os"), get("--via"))
    if FAILS:
        print("audit: %d failures" % len(FAILS))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
