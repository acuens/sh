#!/usr/bin/env python3
"""cli_test.py - the program from outside: options, exit codes, scripts from everywhere, arguments of
other programs, signals, the terminal.

    cli_test.py --cli PROGRAM [--cli2 PROGRAM] [--work DIR] [--only PART]

    options    --version, --help, --selftest, --restricted, --allow, --max-steps, -c, files, standard input
    arguments  random and nasty arguments through another program and back: every byte the same
    programs   environment, exit codes, pipes between built-ins and programs, long and foreign file names
    signals    traps, cancelled children, closed pipes (POSIX)
    terminal   the interactive shell on a pseudo terminal: editing, history, ^C, ^D (POSIX)
    twins      with --cli2 (another compiler): every script of test/cases gives the same bytes from both

Python standard library only, offline.
"""
import argparse
import concurrent.futures as cf
import json
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import parity  # noqa: E402

WIN = os.name == "nt"
FAILS, COUNT, LOCK = [], [0], threading.Lock()
CLI, CLI2, WORK = "", None, ""


def check(ok, msg):
    with LOCK:
        COUNT[0] += 1
        if not ok:
            FAILS.append(msg)
            print("FAIL " + msg)
    return ok


def sh(*args, data=b"", env=None, cwd=None, timeout=60, exe=None):
    p = subprocess.run([exe or CLI] + list(args), input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, cwd=cwd or WORK, timeout=timeout)
    return p.returncode, p.stdout.decode("utf-8", "backslashreplace"), p.stderr.decode("utf-8", "backslashreplace")


def want(got, code, out=None, err=None, what=""):
    ok = got[0] == code and (out is None or got[1] == out) and (err is None or (re.search(err, got[2]) if err else not got[2]))
    check(ok, "%s: got %r, want %r" % (what or "a command", got, (code, out, err)))


def write(name, text, mode=0o644):
    path = os.path.join(WORK, name)
    with open(path, "wb") as f:
        f.write(text if isinstance(text, bytes) else text.encode())
    os.chmod(path, mode)
    return path


# ------------------------------------------------------------------ options


def options():
    want(sh("--version"), 0, "acuens-sh 1.0.0\n", "", "--version")
    code, out, err = sh("--help")
    check(code == 0 and "acuens-sh [" in out and "--restricted" in out and not err, "--help")
    want(sh("--nosuch"), 2, "", "no such option", "an unknown option")
    code, out, err = sh("--selftest")
    m = re.search(r"selftest: (\d+) of (\d+) passed", out)
    check(code == 0 and m and m.group(1) == m.group(2) and int(m.group(1)) >= 10, "--selftest: " + out[-200:])
    want(sh("-c", 'echo "$0" "$#" "$1"; exit 3', "name", "a b"), 3, "name 1 a b\n", "", "-c with arguments")
    want(sh("-c", "echo $0"), 0, "acuens-sh\n", "", "-c without a name")
    want(sh("-c"), 2, "", "requires an argument", "-c alone")
    for code in (0, 1, 2, 127, 255):
        want(sh("-c", "exit %d" % code), code, "", "", "exit %d" % code)
    want(sh("-c", "exit 256"), 0, "", "", "exit 256")
    want(sh("-ec", "false; echo never"), 1, "", "", "-e")
    want(sh("-uc", "echo $nosuch"), 127 if WIN else 127, "", "unbound variable", "-u")
    want(sh("-xc", "echo a"), 0, "a\n", r"^\+ echo a\s*$", "-x")
    want(sh("-e", "-o", "pipefail", "-c", "false | true; echo never"), 1, "", "", "-o pipefail")
    want(sh("-c", "nosuch_program"), 127, "", "command not found", "no such command")
    want(sh("-c", "if"), 2, "", "syntax error", "a syntax error")
    # scripts
    s = write("a script.sh", '#!/bin/sh\necho "$0|$*"\nexit 4\n', 0o755)
    want(sh("a script.sh", "x", "y z"), 4, "a script.sh|x y z\n", "", "a script")
    want(sh("-c", '"./a script.sh" 1 2; echo $?'), 0, "./a script.sh|1 2\n4\n", "", "a script as a command")
    want(sh(s, "q"), 4, None, "", "a script by its full path")
    want(sh("nosuch.sh"), 127, "", "No such file", "no such script")
    want(sh(data=b"echo from stdin; read x\nthe next line\necho \"<$x>\"\n"), 0, "from stdin\n<the next line>\n", "", "a script on standard input")
    want(sh("-s", "a", "b", data=b"echo $# $2"), 0, "2 b\n", "", "-s")
    write("crlf.sh", b"if true; then\r\n  echo a\r\nfi\r\nx='b c'\r\necho \"$x\" | tr a-z A-Z\r\n")
    write("bom.sh", b"\xef\xbb\xbfecho bom\n")
    write("notail.sh", b"echo a\necho b")
    want(sh("crlf.sh"), 0, "a\nB C\n", "", "a script with CR LF")
    want(sh("bom.sh"), 0, "bom\n", "", "a script with a byte order mark")
    want(sh("notail.sh"), 0, "a\nb\n", "", "a script without a last newline")
    write("bin.sh", bytes(range(256)))
    check(sh("bin.sh")[0] in (126, 127, 2, 1), "a binary file as a script")
    # limits, restricted
    t = time.time()
    want(sh("--max-steps=20000", "-c", "while :; do :; done"), 124, "", None, "--max-steps")
    check(time.time() - t < 10, "--max-steps is soon over")
    want(sh("--max-steps=x", "-c", ":"), 2, "", "not a number", "--max-steps=x")
    want(sh("--restricted", "-c", "echo x >made; ls made"), 2, "", "restricted", "--restricted")
    check(not os.path.exists(os.path.join(WORK, "made")), "--restricted wrote a file")
    py = os.path.basename(sys.executable)
    py = py[:-4] if py.lower().endswith(".exe") else py
    env = dict(os.environ, PATH=os.path.dirname(sys.executable) + os.pathsep + os.environ["PATH"])
    check(sh("--restricted", "-c", py + " -c 'print(1)'", env=env)[0] == 126, "--restricted runs no program")
    want(sh("--restricted", "--allow=git," + py, "-c", py + " -c 'print(1)' | cat -n", env=env), 0, "     1\t1" + ("\r\n" if WIN else "\n"), "", "--allow")
    code, out, err = sh("--bench", "--json", timeout=300)
    check(code == 0 and json.loads(out)["schema"] == "acuens-sh/1" and json.loads(out)["bench"]["tree"]["value"] > 0, "--bench --json: " + out[:300])


# ------------------------------------------------------------------ arguments of other programs

ECHO = "import sys,os\nsys.stdout.buffer.write(b''.join(os.fsencode(a).hex().encode() + b'\\n' for a in sys.argv[1:]))\n"
NASTY = ["", " ", "a b", '"', "\\", "\\\\", '\\"', '\\\\"', "a\\", "a b\\", "a b\\\\", "%PATH%", "%%", "^", "^^", "&", "|", "<", ">", "a&b", '""', '"a" "b"', '" "', "'", "`x`", "$HOME", "$(x)", "*", "?", "[a]", "{a,b}", "~", "#", "!x!",
         "(", ")", ";", "\t", "a\nb", "中文", "中 文", "é", "\U0001f600", "--x=a b", "-", "a=b", "\\\\host\\share\\", "C:\\a b\\", 'x"y z"w', "a\\\\\\\"b c", "=", ",", "@file", "/c", "//c", "1>2"]


def arguments():
    script = write("echo args.py", ECHO)
    py = sys.executable.replace("\\", "/")
    rnd = random.Random(7)
    pieces = [" ", '"', "\\", "\\\\", "&", "|", "%", "^", "a", "b c", "'", "中", "%PATH%", '""', "<", ">", "!", "\t", "=", "$", "*", ";", "(", ")", ",", "é", "~", "`"]
    sets = [NASTY] + [["".join(rnd.choice(pieces) for _ in range(rnd.randrange(12))) for _ in range(60)] for _ in range(12)]
    env = dict(os.environ, MSYS_NO_PATHCONV="1", MSYS2_ARG_CONV_EXCL="*")

    def quoted(a):
        return "'" + a.replace("'", "'\\''") + "'"

    def one(args):
        text = "%s %s %s\n" % (quoted(py), quoted(script), " ".join(quoted(a) for a in args))
        code, out, err = sh(data=text.encode("utf-8"), env=env)
        got = [bytes.fromhex(x).decode("utf-8") for x in out.split()] if code == 0 else []
        lines = [bytes.fromhex(x).decode("utf-8") for x in out.replace("\r", "").split("\n")[:-1]] if code == 0 else []
        for a, b in zip(args, lines):
            check(a == b, "an argument: %r came as %r" % (a, b))
        check(len(lines) == len(args), "%d arguments, %d came (%s) %d" % (len(args), len(lines), err[:200], len(got)))
        # and in at our own door, as a program of this system passes them
        code, out, err = sh("-c", 'printf "%s\\0" "$@"', "x", *args, env=env)
        check(out.split("\0")[:-1] == list(args), "arguments given to acuens-sh: %r" % (out[:300],))

    with cf.ThreadPoolExecutor(4) as ex:
        list(ex.map(one, sets))
    if WIN:  # a batch file: cmd.exe has rules of its own
        write("show args.bat", '@echo off\r\n"%s" "%s" %%*\r\n' % (sys.executable, script))
        args = [a for a in NASTY if "\n" not in a and "%" not in a and '"' not in a]
        code, out, err = sh("-c", '"./show args.bat" "$@"', "x", *args, env=env)
        got = [bytes.fromhex(x).decode("utf-8") for x in out.replace("\r", "").split("\n")[:-1]]
        check(got == args, "arguments through a batch file: %r %r" % ([(a, b) for a, b in zip(args, got) if a != b][:5], err[:200]))
        code, out, err = sh("-c", '"./show args.bat" "$@"; echo $?; [ ! -e pwned ]', "x", "a&echo x>pwned", '"&echo x>pwned&"', "%PATH%", "x\ny", env=env)
        check(code == 0 and not os.path.exists(os.path.join(WORK, "pwned")), "a batch file ran an argument: %r" % (out[:300],))


# ------------------------------------------------------------------ programs


def programs():
    py = sys.executable.replace("\\", "/")
    env = dict(os.environ, P=py, PYTHONUTF8="1")
    want(sh("-c", 'A=1 B="x y" "$P" -c "import os;print(os.environ[\'A\'],os.environ[\'B\'],os.environ.get(\'C\'))" | tr -d "\\r"; echo "<$A>"', env=env), 0, "1 x y None\n<>\n", "", "the environment of a command")
    want(sh("-c", 'export C="中 文"; D=no; "$P" -c "import os;print(os.environ[\'C\'],os.environ.get(\'D\'))" | tr -d "\\r"', env=env), 0, "中 文 None\n", "", "exported variables")
    want(sh("-c", '"$P" -c "import sys;sys.exit(77)"; echo $?; (exit 5); echo $?', env=env), 0, "77\n5\n", "", "exit codes")
    want(sh("-c", 'seq 100000 | "$P" -c "import sys;print(sum(map(int,sys.stdin)))" | tr -d "\\r"', env=env), 0, "5000050000\n", "", "a built-in into a program")
    want(sh("-c", '"$P" -c "for i in range(100000):print(i)" | grep -c 7', env=env), 0, "40951\n", "", "a program into a built-in")
    want(sh("-c", '"$P" -c "for i in range(10**7):print(i)" 2>/dev/null | head -n 2 | tr -d "\\r"; echo ok', env=env), 0, "0\n1\nok\n", "", "a reader that goes away")
    want(sh("-c", '{ echo a; "$P" -c "print(1)"; echo b; } | tr -d "\\r" | cat -n; x=$("$P" -c "print(5)" | tr -d "\\r"); echo "[$x]"', env=env), 0, "     1\ta\n     2\t1\n     3\tb\n[5]\n", "", "mixed groups")
    want(sh("-c", '"$P" -c "import sys;print(sys.stdin.read())" <<<"here $((1+1))" | tr -d "\\r"', env=env), 0, "here 2\n\n", "", "a here-string for a program")
    want(sh("-c", '"$P" -c "import sys;sys.stderr.write(\'e\');sys.stdout.write(\'o\')" 2>err.txt >out.txt; cat err.txt out.txt; "$P" -c "import sys;sys.stderr.write(\'x\')" 2>&1 | cat', env=env), 0, "eox", "", "redirections of a program")
    want(sh("-c", 'mkdir -p "d r/ü"; cd "d r/ü"; "$P" -c "import os;print(os.path.basename(os.getcwd()))" | tr -d "\\r"; pwd | sed "s,.*/d,d,"', env=env), 0, "ü\nd r/ü\n", "", "the directory of a program")
    want(sh("-c", '"$P" -c "import time;time.sleep(0.3)" & p=$!; wait $p; echo $?; "$P" -c "import sys;sys.exit(9)" & wait $!; echo $?', env=env), 0, "0\n9\n", "", "background programs")
    if sys.platform.startswith("linux"):  # execve can do without any argument, a name included
        code = "import ctypes,sys;none=(ctypes.c_char_p*1)(None);ctypes.CDLL(None).execve(sys.argv[1].encode(),none,none)"
        want(sh("-c", code, CLI, data=b"echo $#; cd /; pwd", exe=sys.executable), 0, "0\n/\n", "", "no arguments at all")
    want(sh("-c", 'cat "$0" >/dev/null; "$P" "$0" one', os.path.join(WORK, "echo args.py"), env=env), 0, "6f6e65\n", "", "a script of another language")
    # names that are long and foreign
    name = "/".join(["n" * 60] * 6)
    want(sh("-c", 'mkdir -p "$0/x" && echo deep >"$0/x/файл" && cat "$0/x/файл" && find . -name "фа*" | wc -c && mv "$0/x/файл" "$0/x/文件" && ls "$0/x" && rm -r nnn* && ls -d nnn* 2>/dev/null', name), 2, "deep\n%d\n文件\n" % (len(name) + 5 + len("файл".encode()) + 1), "", "long and foreign names")
    # two gigabytes would take too long: a file larger than any buffer
    want(sh("-c", "yes 0123456789abcde | head -c 50000000 >big; wc -c <big; tail -c 5 big; head -c 20000000 big | sha256sum | cut -c1-16; grep -c 5 big; rm big"), 0, None, "", "a large file")
    if WIN:
        want(sh("-c", 'pwd | grep -c "^[A-Z]:/"; cd /; pwd; cd "$OLDPWD"; [ -d "$(cygpath -m . 2>/dev/null || pwd)" ]; echo $?; cmd //c "echo %OS%" | tr -d "\\r"; which cmd | grep -ci cmd', cwd=WORK), 0, None, "", "Windows paths")
        want(sh("-c", "cmd.exe /c 'exit 300'; echo $?"), 0, "44\n", "", "a large exit code")


# ------------------------------------------------------------------ signals


def signals():
    if WIN:
        return
    want(sh("-c", "trap 'echo caught' TERM; kill -TERM $$; echo after"), 0, "caught\nafter\n", "", "trap TERM")
    want(sh("-c", "trap 'echo bye' EXIT; kill -TERM $$; echo never"), -signal.SIGTERM, None, "", "TERM without a trap")
    want(sh("-c", "kill -INT $$; echo never"), -signal.SIGINT, "", "", "INT")
    want(sh("-c", "trap '' INT; kill -INT $$; echo still"), 0, "still\n", "", "INT ignored")
    want(sh("-c", "PS4='$(kill -TERM $$)%s '; set -x; :; echo never" % ("x" * 3000)), -signal.SIGTERM, "", None, "TERM while PS4 is expanded")
    want(sh("-c", "sleep 100 & kill $!; wait $!; echo $?"), 0, "143\n", None, "kill a job")
    want(sh("-c", "/bin/sleep 100 & kill -9 $!; wait $!; echo $?"), 0, "137\n", None, "kill -9 a program")
    want(sh("-c", "yes | head -n 1; echo ${PIPESTATUS[@]}"), 0, "y\n141 0\n", "", "SIGPIPE inside")
    want(sh("-c", "/usr/bin/yes | head -n 1; echo ${PIPESTATUS[@]}"), 0, "y\n141 0\n", "", "SIGPIPE of a program")
    for script, line in (("trap 'echo got it; exit 9' INT; echo go; sleep 100; echo never", "got it\n"), ("trap 'echo got it' INT; echo go; /bin/sleep 100; echo then; exit 9", "got it\nthen\n"), ("trap 'echo got it; exit 9' TERM INT; echo go; while :; do :; done", "got it\n")):
        p = subprocess.Popen([CLI, "-c", script], stdout=subprocess.PIPE, cwd=WORK, start_new_session=True)
        p.stdout.readline()
        time.sleep(0.2)
        os.killpg(p.pid, signal.SIGINT)
        out = p.stdout.read().decode()
        check(p.wait(20) == 9 and out == line, "^C: %s: %d %r" % (script, p.returncode, out))
    p = subprocess.Popen([CLI, "-c", "echo go; sleep 100 | cat | cat"], stdout=subprocess.PIPE, cwd=WORK)
    p.stdout.readline()
    t = time.time()
    p.terminate()
    check(p.wait(20) == -signal.SIGTERM and time.time() - t < 3, "TERM ends a pipeline: %r" % p.returncode)
    p = subprocess.Popen([CLI, "-c", "yes"], stdout=subprocess.PIPE, cwd=WORK)
    p.stdout.read(100)
    p.stdout.close()
    check(p.wait(20) in (141, -signal.SIGPIPE), "nobody reads: %r" % p.returncode)


# ------------------------------------------------------------------ the terminal


def terminal():
    if WIN:
        return
    import pty
    import select

    hist = os.path.join(WORK, "history")
    pid, fd = pty.fork()
    if not pid:
        os.chdir(WORK)
        os.execve(CLI, [CLI], {"PATH": os.environ["PATH"], "HOME": WORK, "TERM": "xterm", "HISTFILE": hist, "PS1": "@ "})
    text = b""

    def until(what, seconds=10):
        nonlocal text
        end = time.time() + seconds
        while what not in text and time.time() < end:
            if select.select([fd], [], [], 0.1)[0]:
                try:
                    text += os.read(fd, 4096)
                except OSError:
                    break
        ok = what in text
        got, text = text, text.split(what, 1)[1] if ok else b""
        check(ok, "the terminal: %r did not come, but %r" % (what, got[-300:]))

    def key(s):
        os.write(fd, s)

    until(b"@ ")
    key(b"echo one$((1+1))\r")
    until(b"\none2\r\n")
    until(b"@ ")
    key(b"ehco x\x1b[H\x1b[C\x1b[C\x1b[C\x7f\x7fch\x05y\r")  # the front, three to the right, two away, the end
    until(b"\nxy\r\n")
    until(b"@ ")
    key(b"\x1b[A\x1b[A\r")  # the line before the last
    until(b"\none2\r\n")
    until(b"@ ")
    key(b"for i in a b\r")
    until(b"> ")
    key(b"do echo =$i\rdone\r")
    until(b"\n=a\r\n=b\r\n")
    until(b"@ ")
    key(b"not this\x03")
    until(b"@ ")
    key("echo é中\x7f\x7fe\r".encode())
    until(b"\ne\r\n")
    until(b"@ ")
    key(b"sleep 100\r")
    time.sleep(0.4)
    key(b"\x03")
    until(b"@ ")
    key(b"echo $?\r")
    until(b"\n130\r\n")
    until(b"@ ")
    key(b"(exit 3)\r")
    until(b"@ ")
    key(b"\x04")
    st = os.waitpid(pid, 0)[1]
    check(os.WIFEXITED(st) and os.WEXITSTATUS(st) == 3, "the terminal: ^D ends with status %r" % st)
    os.close(fd)
    with open(hist, encoding="utf-8") as f:
        lines = f.read().split("\n")
    check(lines[0] == "echo one$((1+1))" and "(exit 3)" in lines and "not this" not in lines, "the history: %r" % lines)


# ------------------------------------------------------------------ twins


def twins():
    if not CLI2:
        return
    here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "cases")
    cases = [c for n in sorted(os.listdir(here)) for c in parity.load(os.path.join(here, n))]
    vary = re.compile(r"^time |\btime\b|\$\$|RANDOM|SECONDS|mktemp|date|\$!|/proc|uptime|times|ls -[a-zA-Z]*[tuc]|BASHPID")

    def one(job):
        i, c = job
        d = os.path.join(WORK, "twin%03d" % i)
        a, b = (parity.run([x], c, d, os.environ["PATH"]) for x in (CLI, CLI2))
        shutil.rmtree(d, ignore_errors=True)
        same = [re.sub(rb"acuens-sh-alt", b"acuens-sh", x) if isinstance(x, bytes) else x for x in b] == list(a)
        check(same or vary.search(c["text"]), "%s: the two programs disagree: %r %r" % (c["name"], a, b))

    with cf.ThreadPoolExecutor(6) as ex:
        list(ex.map(one, enumerate(cases)))


def main():
    global CLI, CLI2, WORK
    sys.stdout.reconfigure(encoding="utf-8", errors="backslashreplace")
    parts = {"options": options, "arguments": arguments, "programs": programs, "signals": signals, "terminal": terminal, "twins": twins}
    ap = argparse.ArgumentParser()
    ap.add_argument("--cli", required=True)
    ap.add_argument("--cli2")
    ap.add_argument("--work", default="build/cli")
    ap.add_argument("--only", choices=sorted(parts))
    a = ap.parse_args()
    CLI, CLI2, WORK = os.path.abspath(a.cli), a.cli2 and os.path.abspath(a.cli2), os.path.abspath(a.work)
    shutil.rmtree(WORK, ignore_errors=True)
    os.makedirs(WORK)
    write("echo args.py", ECHO)
    for name, part in parts.items():
        if a.only and name != a.only:
            continue
        t, bad = time.time(), len(FAILS)
        part()
        print("%s %s: %.1f s" % ("ok  " if len(FAILS) == bad else "FAIL", name, time.time() - t))
    print("cli_test: %d checks, %d failed" % (COUNT[0], len(FAILS)))
    if not FAILS:
        shutil.rmtree(WORK, ignore_errors=True)
    return bool(FAILS)


if __name__ == "__main__":
    sys.exit(main())
