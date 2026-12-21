#!/usr/bin/env python3
"""cli_test.py - the contract of acuens-pty, Python standard library only.

    cli_test.py --cli build/acuens-pty --helper build/test_pty --work build/cli [--cli2 build/acuens-pty-alt]

Every command right and wrong: exit status 0 / 1 / 2, one RFC 8259 JSON object on stdout with
--json and nothing on stderr, UTF-8 everywhere; render on crafted streams (and the same bytes from
the second compiler's build when given); exec as a headless terminal for a real program (input,
waiting for text, a terminal query answered, a timeout that ends the tree); run with its exit
code, a log and a timeout; the exit code whichever comes first, the end of the output or the exit
(also when the program closes its terminal and goes on); --env names as the system compares them.
The helper is test_pty in --helper mode.
"""
import json
import os
import random
import subprocess
import sys
import time

FAILS = []
COUNT = [0]


def check(ok, what):
    COUNT[0] += 1
    if not ok:
        FAILS.append(what)
        print("FAIL " + what)
    return ok


def run(cli, *args, stdin=None, timeout=60):
    p = subprocess.run([cli] + list(args), input=stdin, stdin=None if stdin is not None else subprocess.DEVNULL,
                       capture_output=True, timeout=timeout)
    return p.returncode, p.stdout, p.stderr


def strict_json(raw):
    """one JSON object, strict UTF-8, no NaN or Infinity, ends with a newline"""
    text = raw.decode("utf-8")

    def bad_const(name):
        raise ValueError("non-RFC 8259 constant " + name)

    obj = json.loads(text, parse_constant=bad_const)
    if not isinstance(obj, dict) or not text.endswith("\n") or text.count("\n") != 1:
        raise ValueError("not one JSON object on one line")
    return obj


def run_json(cli, *args, stdin=None, timeout=60):
    rc, out, err = run(cli, *args, stdin=stdin, timeout=timeout)
    try:
        obj = strict_json(out)
    except (ValueError, UnicodeDecodeError) as e:
        check(False, "%s: stdout is not one JSON object (%s): %r" % (" ".join(args), e, out[:200]))
        obj = {}
    check(err == b"", "%s: stderr not empty with --json: %r" % (" ".join(args), err[:200]))
    check(obj.get("schema") == "acuens-pty/1" and obj.get("version") == "1.0.0", "%s: schema and version" % " ".join(args))
    return rc, obj


def test_basics(cli):
    rc, out, err = run(cli, "--version")
    check(rc == 0 and out == b"acuens-pty 1.0.0\n" and err == b"", "--version")
    rc, out, err = run(cli, "--help")
    check(rc == 0 and b"acuens-pty render" in out and err == b"", "--help")
    for extra in (["--version", "x"], ["--help", "--json"]):
        rc, out, err = run(cli, *extra)
        check(rc == 2, "%s: exit 2" % extra)
    rc, obj = run_json(cli, "--version", "--json")
    check(rc == 2 and obj.get("ok") is False and obj.get("command") == "version", "--version --json: a JSON error, exit 2")
    rc, obj = run_json(cli, "info", "--json")
    check(rc == 0 and obj.get("ok") is True and obj.get("backend") in ("conpty", "posix") and obj.get("available") is True and
          obj.get("max_cols") == 1000 and obj.get("csi_params") == 16, "info --json")
    rc, out, err = run(cli, "info")
    check(rc == 0 and b"backend:" in out and err == b"", "info")
    rc, obj = run_json(cli, "--selftest", "--json")
    check(rc == 0 and obj.get("ok") is True and obj.get("failed") == 0 and obj.get("checks", 0) >= 30 and
          all(r.get("ok") for r in obj.get("results", [])) and any(r["name"].startswith("pty:") for r in obj.get("results", [])),
          "--selftest --json: every check, the real terminal one too")


BAD = [
    ([], "no command"),
    (["frobnicate"], "an unknown command"),
    (["info", "--bogus"], "an unknown option"),
    (["info", "extra"], "a stray argument"),
    (["render", "--cols", "80", "--cols", "80"], "a repeated option"),
    (["render", "--cols", "--rows", "5"], "a missing value swallowing a flag"),
    (["render", "--cols"], "a missing value at the end"),
    (["render", "--cols", "0"], "zero columns"),
    (["render", "--rows", "1001"], "too many rows"),
    (["render", "--cols", "-5"], "a negative size"),
    (["render", "--cols", "8x"], "not a number"),
    (["render", "--send", "x"], "an option of another command"),
    (["render", "--", "x"], "-- where no program goes"),
    (["exec"], "exec without a program"),
    (["exec", "--"], "exec with nothing after --"),
    (["exec", "prog"], "exec: the program before --"),
    (["exec", "--timeout-ms", "0", "--", "x"], "a zero timeout"),
    (["exec", "--timeout-ms", "86400001", "--", "x"], "too long a timeout"),
    (["exec", "--env", "NOEQUALS", "--", "x"], "--env without ="),
    (["exec", "--env", "=x", "--", "x"], "--env with no name"),
    (["exec", "--send", "\\q", "--", "x"], "a bad --send escape"),
    (["exec", "--send", "\\x4", "--", "x"], "a short \\x escape"),
    (["exec", "--wait", "", "--", "x"], "an empty --wait"),
    (["run", "--raw", "--raw", "--", "x"], "--raw twice"),
    (["run", "--wait", "x", "--", "x"], "--wait on run"),
    (["--selftest", "--cols", "5"], "--cols on --selftest"),
    (["--bench", "x"], "a stray argument to --bench"),
]


def test_bad_arguments(cli):
    for args, what in BAD:
        rc, out, err = run(cli, *args)
        check(rc == 2 and out == b"" and err.startswith(b"acuens-pty: "), "%s: exit 2, a message on stderr only" % what)
        rc, obj = run_json(cli, *(args + ["--json"]) if "--" not in args else args[:args.index("--")] + ["--json"] + args[args.index("--"):])
        check(rc == 2 and obj.get("ok") is False and isinstance(obj.get("error"), str) and obj["error"], "%s --json: exit 2, a JSON error" % what)
    rc, obj = run_json(cli, "info", "--json", "--json")
    check(rc == 2 and obj.get("ok") is False, "--json twice is an error too")


STREAMS = [
    b"plain text\r\nsecond line",
    b"\x1b]0;\xe7\xbb\x88\xe7\xab\xaf\x07\x1b[1;31mRed\x1b[0m \xe4\xb8\xad\xe6\x96\x87\x1b[6n\x1b[c",
    b"\x1b[?1049h\x1b[2Jalt\x1b[?2004h\x1b[?1000;1006h",
    b"\x1b[3;4r\x1b[?6h\x1b[1;1Hin region\x1b[?25l\x1b]7;file://h/tmp\x1b\\",
    b"bad \xff\xfe utf-8 \xed\xa0\x80 \xf0\x9f\x98\x80 \x1b[38;2;1;2;3m\x1b[48:2::4:5:6mtc",
    b"\x1b(0lqqk\r\nx  x\r\nmqqj\x1b(B\r\n\x1b#8",
    b"\x00\x01\x02\x7f\x1b\x1b[\x1b]\x07" + b"a" * 300 + b"\r\n" * 40,
]


def test_render(cli, cli2, work):
    os.makedirs(work, exist_ok=True)
    rc, obj = run_json(cli, "render", "--cols", "20", "--rows", "4", "--json", stdin=STREAMS[1])
    check(rc == 0 and obj.get("ok") is True and obj.get("text") == "Red \u4e2d\u6587\n" and obj.get("title") == "\u7ec8\u7aef" and
          obj.get("cursor") == {"x": 8, "y": 0, "visible": True} and obj.get("replies") == "\x1b[1;9R\x1b[?62;22c" and obj.get("bytes") == len(STREAMS[1]),
          "render --json: text, title, cursor, the answers a program would get")
    rc, obj = run_json(cli, "render", "--json", stdin=STREAMS[2])
    check(rc == 0 and "alt_screen" in obj.get("modes", []) and "bracketed_paste" in obj["modes"] and "mouse_sgr" in obj["modes"] and
          obj.get("text") == "alt\n" and obj.get("cols") == 80 and obj.get("rows") == 24, "render: modes")
    rc, obj = run_json(cli, "render", "--json", stdin=STREAMS[4])
    check(rc == 0 and "\ufffd" in obj.get("text", "") and "\U0001f600" in obj["text"], "render: malformed UTF-8 becomes U+FFFD, emoji survive")
    path = os.path.join(work, "stream.bin")
    with open(path, "wb") as f:
        f.write(STREAMS[0])
    rc, out, err = run(cli, "render", "--in", path, "--cols", "12")
    check(rc == 0 and out == b"plain text\nsecond line\n" and err == b"", "render --in: plain text")
    rc, obj = run_json(cli, "render", "--in", os.path.join(work, "missing.bin"), "--json")
    check(rc == 1 and obj.get("ok") is False, "render --in a missing file: exit 1")
    rnd = random.Random(8)
    streams = list(STREAMS)
    for _ in range(12):
        streams.append(bytes(rnd.choice(b"\x1b[;:?0123456789mHJKhlr\r\n\x07]P\\abc\xe4\xb8\xad\xff") for _ in range(rnd.randint(50, 3000))))
    same = 0
    for i, data in enumerate(streams):
        rc, out, err = run(cli, "render", "--cols", str(10 + i * 7 % 120), "--rows", str(3 + i % 30), "--json", stdin=data)
        try:
            strict_json(out)
            ok = rc == 0 and err == b""
        except (ValueError, UnicodeDecodeError):
            ok = False
        check(ok, "render stream %d: one valid JSON object" % i)
        if cli2:
            rc2, out2, err2 = run(cli2, "render", "--cols", str(10 + i * 7 % 120), "--rows", str(3 + i % 30), "--json", stdin=data)
            same += check(out2 == out and rc2 == rc, "render stream %d: the second compiler's build gives the same bytes" % i)
    return len(streams), same


def test_exec(cli, helper):
    rc, obj = run_json(cli, "exec", "--json", "--", helper, "--helper", "env", "TERM")
    check(rc == 0 and obj.get("ok") is True and obj.get("exit_code") == 0 and "VAR=xterm-256color" in obj.get("text", "") and
          obj.get("timed_out") is False and obj.get("matched") is None, "exec: TERM=xterm-256color, exit code, text")
    rc, obj = run_json(cli, "exec", "--env", "APTY_X=\u00e9\u4e2d", "--env", "APTY_Y=2", "--json", "--", helper, "--helper", "env", "APTY_X")
    check(rc == 0 and "VAR=\u00e9\u4e2d" in obj.get("text", ""), "exec --env (UTF-8)")
    rc, obj = run_json(cli, "exec", "--json", "--", helper, "--helper", "exit", "5")
    check(rc == 0 and obj.get("ok") is True and obj.get("exit_code") == 5, "exec: a non-zero exit code is reported, exec itself succeeded")
    rc, obj = run_json(cli, "exec", "--send", "\u4f60\u597d \\x41\\r", "--wait", "ECHO:\u4f60\u597d A", "--json", "--", helper, "--helper", "echo")
    check(rc == 0 and obj.get("ok") is True and obj.get("matched") is True, "exec --send (UTF-8, escapes) --wait: a headless round trip")
    rc, obj = run_json(cli, "exec", "--wait", "DSR-REPLY", "--json", "--", helper, "--helper", "dsr")
    check(rc == 0 and obj.get("matched") is True and "DSR-REPLY ^[[1;1R" in obj.get("text", ""), "exec: the program's cursor query is answered")
    t0 = time.time()
    rc, obj = run_json(cli, "exec", "--timeout-ms", "700", "--json", "--", helper, "--helper", "sleep", "60")
    check(rc == 1 and obj.get("ok") is False and obj.get("timed_out") is True and obj.get("exit_code") is None and "SLEEPING" in obj.get("text", "") and
          time.time() - t0 < 10, "exec --timeout-ms: timed out, the tree ended, the screen so far")
    rc, obj = run_json(cli, "exec", "--wait", "never shown", "--timeout-ms", "20000", "--json", "--", helper, "--helper", "exit", "0")
    check(rc == 1 and obj.get("ok") is False and obj.get("matched") is False and obj.get("timed_out") is False, "exec --wait: the program ended first")
    rc, obj = run_json(cli, "exec", "--json", "--", "apty-no-such-program-0815")
    check(rc == 1 and obj.get("ok") is False and "cannot start" in obj.get("error", ""), "exec: a missing program, exit 1")
    rc, obj = run_json(cli, "exec", "--cols", "100", "--rows", "30", "--wait", "SIZE 100x30", "--json", "--", helper, "--helper", "size")
    check(rc == 0 and obj.get("matched") is True and obj.get("cols") == 100 and obj.get("rows") == 30, "exec --cols --rows: the program sees that size")
    rc, out, err = run(cli, "exec", "--", helper, "--helper", "env", "COLORTERM")
    check(rc == 0 and b"VAR=truecolor\n" in out and err == b"", "exec without --json: the screen as text")


def test_run(cli, helper, work):
    rc, obj = run_json(cli, "run", "--json", "--", helper, "--helper", "exit", "3")
    check(rc == 0 and obj.get("ok") is True and obj.get("exit_code") == 3, "run --json: the exit code")
    rc, out, err = run(cli, "run", "--", helper, "--helper", "exit", "3")
    check(rc == 3 and err == b"", "run: exits with the program's code")
    log = os.path.join(work, "run.log")
    rc, out, err = run(cli, "run", "--log", log, "--", helper, "--helper", "env", "TERM")
    with open(log, "rb") as f:
        logged = f.read()
    check(rc == 0 and b"VAR=xterm-256color" in out and b"VAR=xterm-256color" in logged, "run --log: output passed through and kept")
    t0 = time.time()
    rc, out, err = run(cli, "run", "--timeout-ms", "700", "--", helper, "--helper", "sleep", "60")
    check(rc == 124 and time.time() - t0 < 10, "run --timeout-ms: exit 124")
    rc, obj = run_json(cli, "run", "--timeout-ms", "700", "--json", "--", helper, "--helper", "sleep", "60")
    check(rc == 1 and obj.get("timed_out") is True and obj.get("exit_code") is None, "run --timeout-ms --json")
    rc, obj = run_json(cli, "run", "--json", "--", helper, "--helper", "echo", stdin="piped \u00e9\r\n".encode("utf-8"))
    check(rc == 0 and obj.get("exit_code") == 0, "run: piped input reaches the program")


def test_exit_status(cli, helper):
    """the exit code, also when the output ends first (Linux) or the program closes its terminal and goes on"""
    rounds = 5 if os.name == "nt" else 20
    bad = []
    for _ in range(rounds):
        rc, obj = run_json(cli, "exec", "--json", "--", helper, "--helper", "exit", "7")
        if rc != 0 or obj.get("ok") is not True or obj.get("exit_code") != 7:
            bad.append("exec --json: rc %s, exit_code %r" % (rc, obj.get("exit_code")))
        rc, obj = run_json(cli, "run", "--json", "--", helper, "--helper", "exit", "7")
        if rc != 0 or obj.get("exit_code") != 7:
            bad.append("run --json: rc %s, exit_code %r" % (rc, obj.get("exit_code")))
        rc, out, err = run(cli, "run", "--", helper, "--helper", "exit", "7")
        if rc != 7:
            bad.append("run: rc %s" % rc)
    check(not bad, "exit 7, %d rounds: exec --json, run --json and run report 7 every time %s" % (rounds, bad[:3]))
    progs = [("closes its terminal and exits 7 100 ms later", [helper, "--helper", "close-exit", "100"])]
    if os.name != "nt":
        progs.append(("runs exec </dev/null >/dev/null 2>&1; sleep 0.1; exit 7",
                      ["/bin/sh", "-c", "exec </dev/null >/dev/null 2>&1; sleep 0.1; exit 7"]))
    for what, prog in progs:
        bad = []
        for _ in range(5):
            rc, obj = run_json(cli, "exec", "--json", "--", *prog)
            if rc != 0 or obj.get("exit_code") != 7 or obj.get("timed_out") is not False:
                bad.append("exec --json: rc %s, exit_code %r" % (rc, obj.get("exit_code")))
            rc, obj = run_json(cli, "run", "--json", "--", *prog)
            if rc != 0 or obj.get("exit_code") != 7 or obj.get("timed_out") is not False:
                bad.append("run --json: rc %s, exit_code %r" % (rc, obj.get("exit_code")))
            rc, out, err = run(cli, "run", "--", *prog)
            if rc != 7:
                bad.append("run: rc %s" % rc)
        check(not bad, "a program that %s: exec --json, run --json and run get 7, nothing killed, 5 rounds %s" % (what, bad[:3]))
    return rounds


def test_env_names(cli, helper):
    """APTY_DEMO_\u00c9 and APTY_DEMO_\u00e9: one variable on Windows, where the last given wins; two elsewhere"""
    big, small = "APTY_DEMO_\u00c9", "APTY_DEMO_\u00e9"
    rc, a = run_json(cli, "exec", "--env", big + "=first", "--env", small + "=last", "--json", "--", helper, "--helper", "env", "APTY_DEMO_%C3%89")
    rc, b = run_json(cli, "exec", "--env", small + "=first", "--env", big + "=last", "--json", "--", helper, "--helper", "env", "APTY_DEMO_%C3%89")
    ta, tb = a.get("text", ""), b.get("text", "")
    if os.name == "nt":
        check("VAR=last" in ta and "VAR=last" in tb, "Windows: --env \u00c9=first --env \u00e9=last, and the other way round: one variable, the last wins")
    else:
        check("VAR=first" in ta and "VAR=last" in tb, "POSIX: \u00c9 and \u00e9 are two variables, each keeps its value")


def main(argv):
    a = argv[1:]
    get = lambda k: a[a.index(k) + 1] if k in a else None
    cli, helper, work, cli2 = get("--cli"), get("--helper"), get("--work") or "build/cli", get("--cli2")
    if not cli or not helper:
        print(__doc__)
        return 2
    # the programs run by absolute path; the helper goes to acuens-pty as given (build/test_pty: apty_spawn
    # turns its slashes into backslashes on Windows, where CreateProcessW wants them)
    cli = os.path.abspath(cli)
    cli2 = os.path.abspath(cli2) if cli2 else None
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="backslashreplace")
    os.makedirs(work, exist_ok=True)
    t0 = time.time()
    test_basics(cli)
    test_bad_arguments(cli)
    nstreams, same = test_render(cli, cli2, work)
    test_exec(cli, helper)
    test_run(cli, helper, work)
    rounds = test_exit_status(cli, helper)
    test_env_names(cli, helper)
    if FAILS:
        print("cli_test: %d of %d checks FAILED" % (len(FAILS), COUNT[0]))
        return 1
    print("cli_test: %d checks, all PASS (%d bad argument lists exit 2 with and without --json; render on %d streams%s; exec and run on real "
          "programs; exit code 7 in %d rounds of exec --json, run --json and run, also after the program closed its terminal; --env names as "
          "the system compares them; %.1f s)" % (COUNT[0], len(BAD), nstreams, ", byte for byte the same from the second compiler's build" if cli2 else "",
                                                 rounds, time.time() - t0))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
