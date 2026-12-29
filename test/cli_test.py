#!/usr/bin/env python3
"""cli_test.py - the program from outside: options, exit codes, scripts from everywhere, arguments of
other programs, signals, the terminal.

    cli_test.py --cli PROGRAM [--cli2 PROGRAM] [--work DIR] [--only PART]

    options    --version, --help, --selftest, --restricted, --allow, --max-steps, -c, files, standard input
    arguments  random and nasty arguments through another program and back: every byte the same
    programs   environment, exit codes, pipes between built-ins and programs, long and foreign file names
    signals    traps, cancelled children, closed pipes (POSIX)
    terminal   the interactive shell on a pseudo terminal: editing, history, ^C, ^D, what programs find
    hidden     read -s on a pseudo terminal: nothing of it is seen, and however it ends the terminal is as before
    shared     the terminal when a job's read -s has it, or wants it, and the end of the shell does too
    editor     the same with the prompt; signals there, in what is pasted, in a command in front and in the trap on EXIT
    root       a portable root: its environment, the start-up files, and that scripts see nothing of it
    exec_json  --exec-json: the JSON, what it keeps, --timeout and everything that was started
    installers what scripts for MSYS2 say of tool.exe; the installers of uv and Bun, offline
    twins      with --cli2 (another compiler): every script of test/cases gives the same bytes from both

Python standard library only, offline.
"""
import argparse
import concurrent.futures as cf
import hashlib
import io
import json
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import tarfile
import threading
import time
import zipfile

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
    want(sh("--version"), 0, "acuens-sh 1.1.1\n", "", "--version")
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
    p, t = subprocess.Popen([CLI, "-c", "sleep 30 & wait; echo never"], stdout=subprocess.PIPE, cwd=WORK), time.time()
    time.sleep(0.2)
    p.send_signal(signal.SIGTERM)
    check(p.communicate(timeout=20)[0] == b"" and p.returncode == -signal.SIGTERM and time.time() - t < 3, "TERM ends one that waits for a job: %r" % p.returncode)
    # what the shell does at its end hears a signal that comes then, and is not cut short by one that came before
    for script, sig, st, out in (("trap 'echo go; sleep 99; echo never' EXIT", signal.SIGINT, -signal.SIGINT, ""),
                                 ("trap 'echo go; sleep 99; echo never' EXIT", signal.SIGTERM, -signal.SIGTERM, ""),
                                 ("trap 'echo go; sleep 99 & wait; echo never' EXIT", signal.SIGTERM, -signal.SIGTERM, ""),
                                 ("trap 'echo go; while :; do :; done' EXIT", signal.SIGHUP, -signal.SIGHUP, ""),
                                 ("trap 'echo go; x=$(sleep 99 | cat); echo never' EXIT", signal.SIGTERM, -signal.SIGTERM, ""),
                                 ("trap 'echo go; sleep 99; exit 5' EXIT; trap 'echo T; exit 6' TERM", signal.SIGTERM, 6, "T\n"),
                                 ("trap 'sleep 0.2; echo $(echo clean; sleep 0.2; echo up)' EXIT; echo go; sleep 99; echo never", signal.SIGTERM, -signal.SIGTERM, "clean up\n"),
                                 ("trap 'trap - TERM; kill 0' EXIT; sleep 99 & /bin/sleep 99 & echo go; sleep 99", signal.SIGTERM, -signal.SIGTERM, ""),
                                 ("trap 'exit 4' TERM; trap 'kill 0; echo never' EXIT; sleep 99 & echo go; sleep 99", signal.SIGTERM, 4, "")):
        p, t = subprocess.Popen([CLI, "-c", script], stdout=subprocess.PIPE, cwd=WORK, start_new_session=True), time.time()
        p.stdout.readline()
        time.sleep(0.1)
        p.send_signal(sig)
        try:
            out1 = p.communicate(timeout=10)[0].decode()
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, signal.SIGKILL)
            out1 = p.communicate()[0].decode() + "(it hangs)"
        check(p.returncode == st and out1 == out and time.time() - t < 5, "%s, signal %d: %d %r" % (script, sig, p.returncode, out1))
    p = subprocess.Popen([CLI, "-c", "yes"], stdout=subprocess.PIPE, cwd=WORK)
    p.stdout.read(100)
    p.stdout.close()
    check(p.wait(20) in (141, -signal.SIGPIPE), "nobody reads: %r" % p.returncode)


# ------------------------------------------------------------------ the terminal


class Pty:
    """A program on a pseudo terminal: what it shows with the escape sequences taken out."""

    def __init__(self, args, env, cwd, cols=100, rows=30):
        self.text, self.all, self.cv, self.ended = b"", b"", threading.Condition(), False
        (self.start_win if WIN else self.start_posix)(args, env, cwd, cols, rows)
        self.thread = threading.Thread(target=self.reader, daemon=True)
        self.thread.start()

    def start_posix(self, args, env, cwd, cols, rows):
        import fcntl
        import pty
        import struct
        import termios

        self.pid, self.fd = pty.fork()
        if not self.pid:
            time.sleep(0.1)
            signal.signal(signal.SIGINT, signal.SIG_DFL)  # not ignored, as it is for what a script starts with &
            os.chdir(cwd)
            os.execve(args[0], args, env)
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
        self.read = lambda: os.read(self.fd, 65536)
        self.write = lambda s: os.write(self.fd, s)

    def start_win(self, args, env, cwd, cols, rows):
        import ctypes
        import msvcrt
        from ctypes import wintypes as w

        k = self.k = ctypes.WinDLL("kernel32", use_last_error=True)

        class SI(ctypes.Structure):
            _fields_ = [("cb", w.DWORD), ("a", w.LPWSTR * 3), ("n", w.DWORD * 8), ("b", w.WORD * 2), ("c", ctypes.c_void_p), ("h", w.HANDLE * 3), ("attr", ctypes.c_void_p)]

        class PI(ctypes.Structure):
            _fields_ = [("p", w.HANDLE), ("t", w.HANDLE), ("pid", w.DWORD), ("tid", w.DWORD)]

        class COORD(ctypes.Structure):
            _fields_ = [("X", w.SHORT), ("Y", w.SHORT)]

        k.CreatePseudoConsole.argtypes = [COORD, w.HANDLE, w.HANDLE, w.DWORD, ctypes.POINTER(w.HANDLE)]
        k.ResizePseudoConsole.argtypes = [w.HANDLE, COORD]
        k.ClosePseudoConsole.argtypes = [w.HANDLE]
        k.UpdateProcThreadAttribute.argtypes = [ctypes.c_void_p, w.DWORD, ctypes.c_size_t, w.HANDLE, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_void_p]
        k.InitializeProcThreadAttributeList.argtypes = [ctypes.c_void_p, w.DWORD, w.DWORD, ctypes.POINTER(ctypes.c_size_t)]
        k.GetExitCodeProcess.argtypes = [w.HANDLE, ctypes.POINTER(w.DWORD)]
        k.WaitForSingleObject.argtypes = [w.HANDLE, w.DWORD]
        r0, w0 = os.pipe()
        r1, w1 = os.pipe()
        self.pc, self.coord = w.HANDLE(), COORD
        hr = k.CreatePseudoConsole(COORD(cols, rows), msvcrt.get_osfhandle(r0), msvcrt.get_osfhandle(w1), 0, ctypes.byref(self.pc))
        size = ctypes.c_size_t()
        k.InitializeProcThreadAttributeList(None, 1, 0, ctypes.byref(size))
        self.attr = ctypes.create_string_buffer(size.value)
        si, pi = SI(), PI()
        si.cb, si.attr = ctypes.sizeof(SI), ctypes.cast(self.attr, ctypes.c_void_p)
        si.n[7] = 0x100  # STARTF_USESTDHANDLES, with none: not those of this process
        k.InitializeProcThreadAttributeList(self.attr, 1, 0, ctypes.byref(size))
        k.UpdateProcThreadAttribute(self.attr, 0, 0x20016, self.pc, ctypes.sizeof(w.HANDLE), None, None)
        block = ctypes.create_unicode_buffer("".join("%s=%s\0" % i for i in sorted(env.items())) + "\0")
        ok = not hr and k.CreateProcessW(args[0], ctypes.create_unicode_buffer(subprocess.list2cmdline(args)), None, None, False, 0x80400, block, cwd, ctypes.byref(si), ctypes.byref(pi))
        if not ok:
            raise OSError("no pseudo console: %x %d" % (hr & 0xFFFFFFFF, ctypes.get_last_error()))
        os.close(r0)
        os.close(w1)
        self.p, self.dword = pi.p, w.DWORD
        self.read = lambda: os.read(r1, 65536)
        self.write = lambda s: os.write(w0, s)

    def reader(self):
        raw = b""
        while True:
            try:
                got = self.read()
            except OSError:
                got = b""
            with self.cv:
                if not got:
                    self.ended = True
                    self.cv.notify_all()
                    return
                raw += got
                cut = raw.rfind(b"\x1b")
                whole = re.compile(rb"\x1b(\[[0-?]*[ -/]*[@-~]|\][^\x07\x1b]*(\x07|\x1b\\)|[^\[\]])")
                done = len(raw) if cut < 0 or whole.match(raw, cut) else cut
                now, raw = raw[:done], raw[done:]
                if b"\x1b[6n" in now:
                    self.write(b"\x1b[1;1R")
                self.text += whole.sub(b" ", now)
                self.all += now
                self.cv.notify_all()

    def until(self, what, seconds=10):
        """waits for the regular expression, takes the text up to its end"""
        what = re.compile(what)
        end = time.time() + seconds
        with self.cv:
            while True:
                m = what.search(self.text)
                if m or self.ended or time.time() > end:
                    break
                self.cv.wait(0.2)
            got, self.text = self.text, self.text[m.end():] if m else b""
        check(m, "the terminal: %r did not come, but %r" % (what.pattern, got[-400:]))
        return got[: m.end()] if m else got

    def type(self, s, then=None):
        self.write(s if isinstance(s, bytes) else s.encode())
        return self.until(then) if then else None

    def resize(self, cols, rows):
        if WIN:
            self.k.ResizePseudoConsole(self.pc, self.coord(cols, rows))
        else:
            import fcntl
            import struct
            import termios

            fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

    def end(self):
        if not WIN:
            end = time.time() + 20
            while True:
                pid, st = os.waitpid(self.pid, os.WNOHANG)
                if pid:
                    break
                if time.time() > end:
                    os.kill(self.pid, signal.SIGKILL)
                time.sleep(0.005)
            self.thread.join(20)  # or it would read from whatever gets this number next
            os.close(self.fd)
            return os.waitstatus_to_exitcode(st) if hasattr(os, "waitstatus_to_exitcode") else os.WEXITSTATUS(st)
        import ctypes

        st = self.dword(999)
        self.k.WaitForSingleObject(self.p, 20000)
        self.k.GetExitCodeProcess(self.p, ctypes.byref(st))
        self.k.ClosePseudoConsole(self.pc)
        return st.value


def terminal():
    hist = os.path.join(WORK, "history")
    env = dict(os.environ) if WIN else {"PATH": os.environ["PATH"]}
    env.update(HOME=WORK, TERM="xterm", HISTFILE=hist, PS1="@ ", XDG_DATA_HOME=os.path.join(WORK, "data"), NO_COLOR="1")
    t = Pty([CLI, "--norc", "--noprofile"], env, WORK)
    p = rb"@ \s*$"  # Windows sends the rest of an empty screen as well
    t.until(p)
    t.type("echo one$((1+1))\r", rb"\sone2\s")
    t.until(p)
    t.type("ehco x\x1b[H\x1b[C\x1b[C\x1b[C\x7f\x7fch\x05y\r", rb"\sxy\s")  # the front, three to the right, two away, the end
    t.until(p)
    t.type("\x1b[A\x1b[A\r", rb"\sone2\s")  # the line before the last
    t.until(p)
    t.type("for i in a b\r", rb"> \s*$")
    t.type("do echo =$i\rdone\r", rb"\s=a\s+=b\s")
    t.until(p)
    t.type("not this\x03", rb"\^C")
    t.until(p)
    t.type("echo é中\x7f\x7fe\r", rb"\se\s")
    t.until(p)
    t.type("echo go$((1)); sleep 100\r", rb"\sgo1\s")
    t.type("\x03")
    t.until(p)
    t.type("echo $?\r", rb"\s130\s")
    t.until(p)
    # a program between two lines finds the terminal as it was, and may leave it another way
    t.type("echo go$((2)); read x; echo =$x=\r", rb"\sgo2\s")
    t.type("as before\r", rb"=as before=")
    t.until(p)
    if WIN:
        t.type('cmd /d /c "set /p x=ask: & call echo +%^x%+"\r', rb"ask: ")
        t.type("typed\r", rb"\+typed\+")
    else:
        t.type("stty -a | grep -c ' icanon'; /bin/sh -c 'stty raw -echo; kill -9 $$'\r", rb"\s1\s")
    t.until(p)
    t.type("echo still $((2+2))\r", rb"\sstill 4\s")
    t.until(p)
    t.type("echo typed ahead; sleep 0.3\recho second\r", rb"\styped ahead\s")
    t.until(rb"\ssecond\s")
    t.until(p)
    t.type("read -r -s -p k$((3))' ' x; echo =${#x}=\r", rb"\sk3 ")
    t.type("TopSecret123\r", rb"=12=\s")
    t.until(p)
    t.resize(40, 20)
    t.type("echo %s\r" % ("0123456789" * 6), rb"0123456789\s")
    t.until(p)
    t.type("(exit 3)\r")
    t.until(p)
    t.type("\x04", rb"exit")
    check(t.end() == 3, "the terminal: ^D ends with another status")
    with open(hist, encoding="utf-8") as f:
        lines = f.read().split("\n")
    check(b"Secret" not in t.all and "Secret" not in "\n".join(lines), "read -s: on the terminal or in the history")
    check(lines[0] == "echo one$((1+1))" and "(exit 3)" in lines and "not this" not in lines and "for i in a b\\" in lines, "the history: %r" % lines)


# ------------------------------------------------------------------ a portable root


# what the terminal does with a key: ECHO, a line at a time, ^C is a signal
MODE = b"""import sys
if sys.platform == "win32":
    import ctypes
    k, m = ctypes.windll.kernel32, ctypes.c_uint()
    k.CreateFileW.restype = ctypes.c_void_p
    ok = k.GetConsoleMode(ctypes.c_void_p(k.CreateFileW("CONIN$", 0xC0000000, 3, None, 3, 0, None)), ctypes.byref(m))
    print("mode %d%d%d" % (m.value >> 2 & 1, m.value >> 1 & 1, m.value & 1) if ok else "no console")
else:
    import os, termios
    a = termios.tcgetattr(os.open("/dev/tty", os.O_RDWR | os.O_NOCTTY))[3]
    print("mode %d%d%d" % (bool(a & termios.ECHO), bool(a & termios.ICANON), bool(a & termios.ISIG)))
"""


KEY = "TopSecret123"
PARTS = [KEY[i : i + 3].encode() for i in range(len(KEY) - 2)]


def on(script, *steps, **env):
    """a script on a terminal: types when it is asked to; the secret is seen nowhere"""
    if WIN:
        import ctypes

        ctypes.windll.kernel32.SetConsoleCtrlHandler(None, False)  # what starts from here is to get ^C, whoever started this
    mode = "mode() { '%s' '%s'; }; " % (sys.executable.replace("\\", "/"), write("mode.py", MODE).replace("\\", "/"))
    t = Pty([CLI, "-c", mode + script], dict(os.environ, TERM="xterm", SELF=CLI, **env), WORK)
    for what, keys in steps:
        t.until(what)
        if isinstance(keys, float):
            time.sleep(keys)
        else:
            t.type(keys)
    t.until(rb"\send\s", 20)
    what = env.get("S", script)
    check(not any(x in t.all for x in PARTS), "read -s: %s shows %r" % (what, t.all[-300:]))
    check(t.end() == 0, "read -s: %s: another status" % what)
    return re.sub(rb"\s+", b" ", re.sub(rb"\x1b\[[0-?]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(\x07|\x1b\\\\)", b" ", t.all))


def hidden():
    key, parts, env = KEY, PARTS, dict(os.environ, TERM="xterm")
    every = "read -r -s -p 'k1 ' a; echo; read -s -n 12 -p 'k2 ' b; echo; read -s -t 9 -N 12 -p 'k3 ' c; echo; IFS= read -rs -d q -p 'k4 ' d; echo; read -s -p 'k5 ' e </dev/tty; echo; x=$(read -s -p 'k6 ' f; echo $f); echo; "
    got = on(every + "[ $a$b$c$d$e$x = %s ] && echo same; mode; read -p 'k7 ' g; echo \"<$g>\"; read -s -t 0.5 -p 'k8 ' h; echo \"st $? <$h>\"; mode; echo end" % (key * 6),
             (rb"k1 ", key + "\r"), (rb"k2 ", key), (rb"k3 ", key), (rb"k4 ", key + "q"), (rb"k5 ", key + "\r"), (rb"k6 ", key + "\r"), (rb"k7 ", "seen\r"), (rb"k8 ", key))
    check(re.search(rb" same mode 111 k7 seen <seen> k8 st 142 <> mode 111 end ", got), "read -s: %r" % got[-300:])
    # ^C: the terminal is as before when the trap runs, when the script goes on, when it has ended
    for how in ("-s", "-s -n 99", "-s -t 99", "-s -d q -t 99"):
        got = on("trap 'echo trapped; mode' INT; read %s -p 'k1 ' x; echo \"st $?\"; mode; trap - INT; echo end" % how, (rb"k1 ", key[:9]), (rb"", "\x03"))
        check(re.search(rb"trapped mode 111 .*mode 111 end ", got) and b" st 130 " in got, "read %s, ^C: %r" % (how, got[-300:]))
    for script in ("read -s -p 'k1 ' x", "read -s -n 99 -p 'k1 ' x", "x=$(read -s -p 'k1 ' y)", "{ read -s -p 'k1 ' x; } </dev/tty & wait", "read -s -p 'k1 ' x | cat", "timeout 99 read -s -p 'k1 ' x", "(read -s -t 99 -p 'k1 ' x)"):
        got = on("trap : INT; \"$SELF\" -c \"$1\"; echo \"st $?\"; mode; echo end".replace("$1", script.replace("$", "\\$")), (rb"k1 ", key[:9]), (rb"", "\x03"))
        check(re.search(rb"st 130 mode 111 end ", got), "%s, ^C: %r" % (script, got[-300:]))
    t = time.time()  # nor does it wait for a job that has not been asked
    got = on("trap : INT; \"$SELF\" -c \"printf 'k1 '; sleep 30 & wait; echo never\"; echo \"st $?\"; echo end", (rb"k1 ", "\x03"))
    check(b"st 130" in got and b" never " not in got and time.time() - t < 15, "sleep & wait, ^C: %r" % got[-300:])
    # in what the shell does at its end, too
    for script, keys, st in (("trap \"read -s -p 'k1 ' x; echo never\" EXIT", "\x03", 130),
                             ("trap \"x=\\$(read -s -t 99 -p 'k1 ' y </dev/tty); echo never\" EXIT", "\x03", 130),
                             ("trap \"read -s -n 99 -p 'k1 ' x; echo never\" EXIT; (sleep 1; kill -TERM $$) &", 0.1, 143),
                             ("trap \"read -s -p 'k1 ' x; echo never\" EXIT; (sleep 1; kill -HUP $$) & exit 3", 0.1, 129)):
        got = on("trap : INT; \"$SELF\" -c \"$S\"; echo \"st $?\"; mode; echo end", (rb"k1 ", KEY[:9]), (rb"", keys), S=script)
        check(re.search(rb"k1 st %d mode 111 end " % st, got), "%s: %r" % (script, got[-300:]))
    # a time that is over in the middle of a line, however long that is, and the line after it
    for n, how in ((66, "-r -s -t 0.5"), (1, "-r -t 0.5"), (700, "-s -t 0.5"), (300, "-t 0.5"), (66, "-s -t 0.5 -d q"), (3, "-s -t 0.5 -n 9")):
        got = on("read %s -p 'k1 ' x; s=$?; echo; echo \"st $s\"; mode; echo k2; read y; z=$x$y; echo \"<${#z}>\"; echo end" % how, (rb"k1 ", "K" * n), (rb"\sk2\s", "next\r"))
        check(re.search(rb"st 142 mode 111 k2 .*<%d> end " % (n + 4), got), "read %s, %d keys: %r" % (how, n, got[-300:]))
    # what is behind the end of one is the next one's
    for n, how, line, more in ((1, "-s -d :", "a:defg\r", "a|defg"), (1, "-d :", "a:defg\r", "a|defg"), (1, "-s -d : -t 9", "a:\r", "a|"), (1, "-s -n 2", "abcd\r", "ab|cd"), (1, "-n 2 -t 9", "abcd\r", "ab|cd"),
                               (0, "-s -d :", "\u00e9\U0001f600b:\u4e2d\r", "\u00e9\U0001f600b|\u4e2d")):
        got = on("read %s -p 'k1 ' a; read -s b; echo; echo \"<$a|$b>\"; mode; echo end" % how, (rb"k1 ", line))
        check(b"<%s> mode 111 end " % more.encode() in got, "read %s, then another: %r" % (how, got[-300:]))
    for n, how in ((511, "-s"), (512, "-s"), (700, "-s"), (2000, "-s -t 9"), (700, "")):  # one Enter is enough, whatever it takes to read it
        got = on("read %s -p 'k1 ' x; read -s -p 'k2 ' y; echo \"<${#x}|$y>\"; echo end" % how, (rb"k1 ", "L" * n + "\r"), (rb"k2 ", "next\r"))
        check(b"<%d|next> end " % n in got, "read %s, %d keys: %r" % (how, n, got[-300:]))
    got = on("read -t 9 -p 'k1 ' x; echo \"<$x>\"; echo end", (rb"k1 ", "seen"), (rb"seen", "\r"))
    check(b"k1 seen <seen> end " in got, "read -t shows what is typed: %r" % got[-300:])
    got = on("trap : INT; read -p 'k1 ' x; read -p 'k2 ' y; echo \"<$y>\"; echo end", (rb"k1 ", "\x03"), (rb"k2 ", "next\r"))
    check(b"<next> end " in got, "the line after ^C: %r" % got[-300:])
    # a signal ends the wait for a line at once, not Enter, and leaves nothing behind
    got = on("trap 'echo T$((1))' TERM; (sleep 0.5; kill -TERM $$) & read -p 'k1 ' x; echo \"st $?\"; mode; read -p 'k2 ' y; echo \"<$y>\"; echo end", (rb"k2 ", "next\r"))
    check(re.search(rb"k1 T1 st 130 mode 111 k2 next <next> end ", got), "read, then TERM: %r" % got[-300:])
    # one key after another from a line that is there; ^^ is no end of anything
    got = on("read -n 1 -p 'k1 ' a; read -s -n 1 b; read -s -n 1 c; read -s d; echo \"<$a|$b|$c|$d>\"; echo end", (rb"k1 ", "abcde\r"))
    check(b"<a|b|c|de> end " in got, "read -n 1, then read -s -n 1 twice: %r" % got[-300:])
    got = on("read -n 1 -p 'k1 ' a; read -s -t 0.5 -n 1 b; echo; echo \"st $? <$a${#b}>\"; read -s -t 0.3 b; echo \"st $?\"; mode; echo end", (rb"k1 ", "a\x1e\x1e"))
    check(b"st 0 <a1> st 142 mode 111 end " in got, "read -n 1, then ^^ twice: %r" % got[-300:])
    got = on("read -p 'k1 ' x; echo \"st $? <${x: -4}>\"; echo end", (rb"k1 ", "\x1enext\r"))
    check(b"st 0 <next> end " in got, "read, ^^: %r" % got[-300:])
    # a program starts (mode is one) while something is given back to the terminal: that stays one, before a `read -s` and during it
    for how, more in (("read -r -d : a", "al|rest"), ("a=$(head -c 2)", "al|:rest")):
        got = on("printf 'k1 '; %s; mode; [ -t 0 ]; echo \"t $?\"; read -r b; read -r -s -p 'k2 ' x; echo; echo \"<$a|$b> ${#x}\"; mode; echo end" % how, (rb"k1 ", "al:rest\r"), (rb"k2 ", key + "\r"))
        check(re.search(rb"mode 111 t 0 k2 <%s> 12 mode 111 end " % re.escape(more.encode()), got), "%s, a program, read -s: %r" % (how, got[-300:]))
    got = on("exec 3<&0; p=$(head -c 131072 /dev/zero | tr '\\0' p); printf 'k1 '; head -c 1 >/dev/null; read -r -s -t 9 -p \"$p\" x 2> >(sleep 0.2; mode <&3 >/dev/null; cat >/dev/null); echo \"st $? ${#x}\"; [ -t 3 ]; echo \"t $?\"; mode; echo end", (rb"k1 ", "a" * 600 + "\r"))
    check(b"st 0 599 t 0 mode 111 end " in got, "a program during read -s: %r" % got[-300:])
    # two jobs wait for a line: kill ends the one it is for, the line is for the other
    for a, b in ((2, 1), (1, 2)):
        got = on("exec 3<&0; { read -r -u 3 x && [ $x = next ]; } & sleep 0.2; { read -r -u 3 x && [ $x = next ]; } & sleep 0.2; kill %%%d; wait %%%d; echo \"st $?\"; echo k2; wait %%%d; echo \"st $?\"; mode; echo end" % (a, a, b), (rb"\sk2\s", "next\r"))
        check(re.search(rb"st 143 k2 .*st 0 mode 111 end ", got), "two jobs read, kill %%%d: %r" % (a, got[-300:]))
    if WIN:
        return
    import termios

    for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):  # and when it is told to end, whoever reads
        for script in ("read -s -p 'k1 ' x", "trap \"read -s -p 'k1 ' x; echo never\" EXIT", BY_TRAP + "sleep 99", BY_TRAP + "sleep 0.5; read -s y"):
            t = Pty([CLI, "-c", script], env, WORK)
            t.until(rb"k1 ")
            was = termios.tcgetattr(t.fd)[3]
            t.type(key[:9])
            if "0.5" in script:
                time.sleep(0.8)
            os.kill(t.pid, sig)
            end = time.time() + 10
            while time.time() < end and not termios.tcgetattr(t.fd)[3] & termios.ECHO:
                time.sleep(0.01)
                if BY_TRAP in script:
                    os.kill(t.pid, signal.SIGUSR1)  # it hears the last one only
            ok = check(not was & termios.ECHO and termios.tcgetattr(t.fd)[3] & termios.ECHO, "%s, signal %d: the terminal stays silent" % (script, sig))
            if not ok:
                os.kill(t.pid, signal.SIGKILL)
            check(t.end() == -sig and not any(x in t.all for x in parts), "%s, signal %d" % (script, sig))


# a job that reads in a trap, where no signal ends it
BY_TRAP = "exec 3<&0; (trap \"read -s -p 'k1 ' -u 3 x\" EXIT; :) & "


def shared():
    run = "trap : INT; \"$SELF\" -c \"$S\"; echo \"st $?\"; mode; echo end"
    t = time.time()
    for how in ("-s", "-s -n 99"):  # the shell ends while a job has the terminal
        got = on(run, (rb"k1 ", KEY[:9]), (rb"", "\x03"), S=BY_TRAP.replace("-s", how) + "sleep 99; echo never")
        check(re.search(rb"st 130 mode 111 end ", got) and b" never " not in got, "a job's trap, read %s, ^C: %r" % (how, got[-300:]))
    got = on(run, (rb"k1 ", 0.8), (rb"", "\x03"), S=BY_TRAP + "sleep 0.5; read -s -u 3 y; echo never")
    check(re.search(rb"st 130 mode 111 end ", got) and b" never " not in got, "one waits for the terminal, ^C: %r" % got[-300:])
    got = on(run, (rb"k0 ", "\x03"), S="(trap \"read -s x </dev/tty\" EXIT; sleep 99) & printf 'k0 '; wait; echo never")
    check(re.search(rb"st 130 mode 111 end ", got) and b" never " not in got, "^C, then a job's trap: %r" % got[-300:])
    # the programs it has started go on
    alive = write("alive.py", "import sys, time\ntime.sleep(1.5)\nopen(sys.argv[1], 'w').write('alive')\n").replace("\\", "/")
    got = on("\"$SELF\" -c \"$S\"; echo \"st $?\"; mode; i=0; while [ ! -s is ] && [ $((i++)) -lt 100 ]; do sleep 0.1; done; cat is; echo; echo end",
             S=BY_TRAP + "'%s' '%s' is & sleep 1; kill -TERM $$; echo never" % (sys.executable.replace("\\", "/"), alive))
    check(re.search(rb"k1 st 143 mode 111 alive end ", got), "a program in the background: %r" % got[-300:])
    check(time.time() - t < 40, "the end waits for a job that reads")


def editor():
    # S: what is typed first; then `exit`, or a signal
    run = "trap : INT; \"$SELF\" --norc --noprofile; echo \"st $?\"; mode; echo end"
    env = dict(PS1="@ ", NO_COLOR="1", HISTFILE=os.path.join(WORK, "history2"), XDG_DATA_HOME=os.path.join(WORK, "data"))
    p, bye = rb"@ \s*$", (rb"@ \s*$", "exit\r")
    late = "rm -f late; (sleep 0.3; read -s -t %s x </dev/tty; echo \"late $?\" >late) & "
    for s, steps, st in ((late % "0.6", [(p, 0.6), (rb"", "exit\r")], 0),  # it wants the terminal while the editor has it, and gets it in the end
                         (late % "0.3", [(p, 1.0), (rb"", "until [ -s late ]; do sleep 0.1; done; cat late\r"), (rb"\slate 142\s", ""), bye], 0),  # or does not
                         (late % "9" + "(sleep 0.8; kill -HUP $$) & ", [], None),
                         ("read -s -p k$((1))' ' x & sleep 0.3", [(rb"k1 ", KEY + "\r"), bye], 0),  # it has the terminal when the next line is due
                         ("read -s -n 99 -p k$((1))' ' x & sleep 0.3", [(rb"k1 ", KEY + "\r"), bye], 0),
                         ("read -s -p k$((1))' ' x & sleep 9", [(rb"k1 ", KEY[:9]), (rb"", "\x03"), (rb"", 0.5), (rb"", "\x03"), (rb"", 0.5), bye], 130),  # the first ends `sleep`
                         ("read -s -p k$((1))' ' x & sleep 0.3; kill %1; wait %1; echo \"w$?\"", [(rb"\sw143\s", ""), bye], 0),
                         ("(trap \"read -s -p 'k$((1)) ' x </dev/tty\" EXIT; :) & (sleep 1.5; kill -HUP $$) & sleep 0.3", [(rb"k1 ", KEY[:9])], None),
                         # a job that reads where no signal ends it: ^C, or one that has a trap, takes the terminal back
                         ("(trap \"read -s -p 'k$((1)) ' x </dev/tty\" EXIT; :) & sleep 0.3", [(rb"k1 ", 0.6), (rb"", KEY[:9]), (rb"", "\x03"), (rb"", 0.5), (rb"@ \s*$", "echo we$((1))ll\r"), (rb"\swe1ll\s", ""), bye], 0),
                         ("trap 'exit 143' TERM; (trap \"read -s -n 99 -p 'k$((1)) ' x </dev/tty\" EXIT; :) & (sleep 1.5; kill -TERM $$) & sleep 0.3", [(rb"k1 ", KEY[:9])], 143),
                         ("trap 'echo T$((1))' TERM; (trap \"read -s -p 'k$((1)) ' x </dev/tty\" EXIT; :) & (sleep 1.5; kill -TERM $$) & sleep 0.3", [(rb"k1 ", KEY[:9]), (rb"\sT1\s", ""), (p, "echo we$((1))ll\r"), (rb"\swe1ll\s", ""), bye], 0),
                         # nobody reads but the prompt: a trap on INT or TERM runs at once, any other when the line is complete, and HUP is the end
                         ("trap 'echo I$((1))' INT; (sleep 0.8; kill -INT $$) &", [(p, "echo ab"), (rb"\sI1\s", ""), bye], 130),
                         ("trap 'echo T$((1))' TERM; (sleep 0.8; kill -TERM $$) &", [(p, "echo ab"), (rb"\sT1\s", ""), bye], 130),
                         ("trap 'echo U$((1))' USR1; (sleep 0.8; kill -USR1 $$) &", [(p, "echo ab"), (rb"", 1.2), (rb"", "cd$?\r"), (rb"\sU1\s", ""), (rb"\sabcd0\s", ""), bye], 0),
                         ("trap 'echo U$((1))' USR1; (sleep 0.8; kill -USR1 $$) &", [(p, 1.2), (rb"", "\r"), (rb"\sU1\s", ""), bye], 0),  # an empty one, too
                         ("trap 'echo H$((1))' HUP; (sleep 0.8; kill -HUP $$) &", [(p, "echo ab")], None),
                         # what is pasted is text; when its end does not come, ^C or a signal gives it up, and what comes late of it is not typed at the next prompt
                         ("true", [(p, "\x1b[200~echo pa$((1))\recho st$((2))\x1b[201~"), (rb"st\$\(\(2\)\)", "\r"), (rb"\spa1\s+st2\s", ""), bye], 0),
                         ("true", [(p, "\x1b[200~echo no$((1))\recho n"), (rb"", 0.3), (rb"", "\x03"), (rb"\^C", ""), (p, "echo we$((1))ll\r"), (rb"\swe1ll\s", ""), bye], 0),
                         ("true", [(p, "\x1b[200~echo no$((1))\r"), (rb"", 0.3), (rb"", "\x03"), (rb"", 0.05), (rb"", "echo no$((1))\r\x1b[201~"), (rb"\^C", ""), (p, "echo we$((1))ll\r"), (rb"\swe1ll\s", ""), bye], 0),
                         ("trap 'echo T$((1))' TERM; (sleep 1; kill -TERM $$) &", [(p, "\x1b[200~echo no$((1))\r"), (rb"\sT1\s", ""), (p, "echo we$((1))ll\r"), (rb"\swe1ll\s", ""), bye], 0),
                         ("trap 'exit 7' TERM; (sleep 1; kill -TERM $$) &", [(p, "\x1b[200~echo no$((1))")], 7),
                         # what it does at its end is ended by a signal, all of it; by ^C as well, and then it ends as it was to
                         ("trap 'read -s -p k$((1))\" \" a; echo no$((1)); read -s b' EXIT; (sleep 1; kill -TERM $$) & exit 3", [(rb"k1 ", KEY[:9])], 143),
                         ("trap 'read -s -p k$((1))\" \" a; echo no$((1)); read -s b' EXIT; (sleep 1; kill -HUP $$) & exit 3", [(rb"k1 ", KEY[:9])], 129),
                         ("trap 'while :; do sleep 0.1; done' EXIT; (sleep 0.5; kill -TERM $$) & exit 3", [], 143),
                         ("trap $'read -s -p k$((1))\" \" a\\necho no$((1))\\nread -s b' EXIT; exit 3", [(rb"k1 ", KEY[:9]), (rb"", "\x03")], 3),
                         # wherever in it the ^C comes: in the trap of another signal, or when a job is running that nobody waits for then
                         ("trap 'echo U$((1)); sleep 9' USR1; trap $'kill -USR1 $$; read -s -p no$((1)) a\necho no$((1))' EXIT; exit 3", [(rb"\sU1\s", 0.1), (rb"", "\x03")], 3),
                         ("trap 'while :; do sleep 0.2; done & echo J$((1)); sleep 9; echo no$((1))' EXIT; exit 3", [(rb"\sJ1\s", 0.1), (rb"", "\x03")], 3),
                         ("trap $'echo A$((1))\\n: ${none?bad}\\necho B$((1))' EXIT; exit 3", [(rb"A1\s[^@]*B1\s", "")], 3),  # what goes wrong ends its line only
                         ("trap 'echo T$((1))' TERM; trap 'read -s -p k$((1))\" \" a; echo A$((1))' EXIT; (sleep 1; kill -TERM $$) & exit 3", [(rb"k1 ", KEY[:9]), (rb"T1\s+A1\s", "")], 3),
                         # nobody is there any more: the command in front ends, and so does the shell
                         ("trap 'echo X$((1))' EXIT; (sleep 0.8; kill -HUP $$) & while :; do sleep 0.1; done", [(rb"\sX1\s", "")], 129),
                         ("trap 'echo H$((1))' HUP; (sleep 0.8; kill -HUP $$) & sleep 1.2; echo we$((1))ll", [(rb"\sH1\s+we1ll\s", ""), bye], 0),
                         # so does the second `read`, when the first was too late for half a line
                         ("trap 'echo T$((1))' TERM; (trap \"{ read -t 0.6 -p 'k$((0)) ' x; read -s -p 'k$((1)) ' y; } </dev/tty\" EXIT; :) & (sleep 2; kill -TERM $$) & sleep 1.2",
                          [(rb"k0 ", "ab"), (rb"k1 ", KEY[:9]), (rb"\sT1\s", ""), (p, "echo we$((1))ll\r"), (rb"\swe1ll\s", ""), bye], 0)):
        got = on(run, (p, s + "\r"), *steps, S=s, **env)
        check(re.search(rb"st %s mode 111 end " % (rb"\d+" if st is None else b"%d" % st), got) and b"no1" not in got, "the editor and %s, %r: %r" % (s, steps[:1], got[-400:]))
    with open(env["HISTFILE"], encoding="utf-8") as f:
        text = f.read()
    check("read -s" in text and not any(x.decode() in text for x in PARTS), "read -s: in the history")


def root():
    """what an interactive or a login shell sets up, and that no other one does"""
    top = os.path.join(WORK, "root é")
    exe = os.path.join(top, "bin", os.path.basename(CLI) if WIN else "acuens-sh")
    for d in ("bin", "etc", "opt/mingw64/bin", "opt/git/cmd", "work"):
        os.makedirs(os.path.join(top, d))
    shutil.copy(CLI, exe)
    fwd = top.replace("\\", "/")
    home, host = fwd + "/home/me", fwd + "/work"
    os.makedirs(home)

    def put(name, text):
        with open(os.path.join(top, name), "w", newline="\n", encoding="utf-8") as f:
            f.write(text)

    put("etc/profile", "echo profile\nexport FROM=etc\n")
    put("home/me/.profile", "echo home $FROM\nexport PATH=\"/d/extra:$PATH\"\n")
    put("home/me/.ashrc", "echo rc\nfalse\nif then\necho not here\n")
    os.makedirs(home + "/.config/acuens")
    put("home/me/.config/acuens/shrc", "echo shrc\nalias hi='echo hi there'\nset -e\nfalse\nnosuchcommand 2>/dev/null\nset +e\necho on\n")
    put("work/env", "echo env\n")
    base = {k: v for k, v in os.environ.items() if k.upper() in ("SYSTEMROOT", "PATH", "TEMP", "TMP")}
    base.update({"USER": "me", "HOME": host, "MSYSTEM": "UCRT64", "MINGW_PREFIX": "/ucrt64", "ENV": home + "/.ashrc"})
    if WIN:
        base["USERPROFILE"] = host.replace("/", "\\")
    names = "ACUENS_ROOT HOME HOST_HOME USER SHELL XDG_CONFIG_HOME XDG_DATA_HOME XDG_CACHE_HOME TMPDIR MSYSTEM MINGW_PREFIX PATH"
    show = "for n in %s; do eval \"echo \\\"$n=\\${$n-none}\\\"\"; done" % names

    def ask(*args, script=show, **more):
        env = {**base, **more}
        rc, out, err = sh(*args, "-c", script, exe=exe, env={k: v for k, v in env.items() if v is not None})
        return rc, out, err, dict(x.split("=", 1) for x in out.split("\n") if "=" in x)

    rc, out, err, v = ask()
    check(v["HOME"] == host and v["ACUENS_ROOT"] == "none" and v["MSYSTEM"] == "UCRT64" and "rc" not in out and not err and v["HOST_HOME"] == "none", "a script changes nothing: %r %r" % (out, err))
    rc, out, err, v = ask("-l")
    check(out.startswith("profile\nhome etc\nACUENS") and not err, "a login shell reads its files: %r %r" % (out, err))
    check(v["ACUENS_ROOT"] == fwd and v["HOME"] == home and v["HOST_HOME"] == host and v["USER"] == "me" and v["SHELL"] == fwd + "/bin/acuens-sh" + (".exe" if WIN else ""), "the root: %r" % v)
    check(v["XDG_CONFIG_HOME"] == home + "/.config" and v["XDG_DATA_HOME"] == home + "/.local/share" and v["XDG_CACHE_HOME"] == home + "/.cache" and v["TMPDIR"] == fwd + "/var/tmp" and os.path.isdir(v["TMPDIR"]), "the folders: %r" % v)
    if WIN:
        u = "/" + fwd[0].lower() + fwd[2:]
        check(v["PATH"].lower() == ("/d/extra:%s/bin:%s/opt/mingw64/bin:%s/opt/git/cmd:/c/windows/system32:/c/windows" % (u, u, u)).lower() and v["MSYSTEM"] == v["MINGW_PREFIX"] == "none", "PATH of a root: %r" % v)
        v = ask("--login", ACUENS_KEEP_ENV="1")[3]
        check(v["MSYSTEM"] == "UCRT64" and v["PATH"] != base["PATH"] and "opt/mingw64" not in v["PATH"], "ACUENS_KEEP_ENV: %r" % v)
        rc, out, err, v = ask("-l", script="'%s' -c 'import os; print(ascii(os.environ[\"USERPROFILE\"]), ascii(os.environ[\"TMP\"]))'" % sys.executable.replace("\\", "/"))
        check(out.rstrip().endswith("%a %a" % (host.replace("/", "\\"), fwd.replace("/", "\\") + "\\var\\tmp")), "what programs get: %r" % out)
    else:
        check(v["PATH"] == "/d/extra:" + base["PATH"] and v["MSYSTEM"] == "UCRT64", "PATH: %r" % v)
    rc, out, err, v = ask("-l", "--noprofile")
    check(v["HOME"] == host and "profile" not in out, "--noprofile: %r" % out)
    rc, out, err, v = ask("-i", script="hi; echo $HOME")
    check(out == "rc\nshrc\non\nhi there\n%s\n" % home and "syntax error" in err, "an interactive shell reads its files and lives on: %r %r" % (out, err))
    rc, out, err, v = ask("-i", script=":", ENV="$HOST_HOME/env")
    check(out == "rc\nshrc\non\nenv\n", "$ENV: %r" % out)
    rc, out, err, v = ask("-i", "--norc")
    check(v["HOME"] == host and "rc" not in out.replace("shrc", ""), "--norc: %r" % out)
    v = ask("-l", ACUENS_HOME_MODE="host")[3]
    check(v["HOME"] == host and v["ACUENS_ROOT"] == fwd and v["XDG_CONFIG_HOME"] == "none", "ACUENS_HOME_MODE=host: %r" % v)
    v = ask("-l", ACUENS_USER="../x")[3]
    check(v["HOME"] == fwd + "/home/.._x" and v["USER"] == "../x", "a user of a strange name: %r" % v)
    v = ask("-l", HOME=home, HOST_HOME="/other", USERPROFILE=None)[3]
    check(v["HOST_HOME"] == "/other" and v["HOME"] == home, "a shell in a shell: %r" % v)
    v = ask("-l", ACUENS_ROOT=fwd + "/work", XDG_DATA_HOME="/data")[3]
    check(v["ACUENS_ROOT"] == host and v["HOME"] == host + "/home/me" and v["XDG_DATA_HOME"] == "/data", "ACUENS_ROOT that was set: %r" % v)
    shutil.rmtree(os.path.join(top, "home"))
    put("home", "a file: no folder can be made below it\n")
    rc, out, err, v = ask("-l")
    check(v["HOME"] == host and not err, "no home can be made: %r %r" % (v, err))
    os.remove(os.path.join(top, "home"))
    os.makedirs(home)
    put("home/me/.profile", "echo out; exit 5\n")
    rc, out, err, v = ask("-l", script="echo never")
    check(rc == 5 and out == "profile\nout\n", "exit in a file: %r %r" % (rc, out))
    # the same on a terminal, where it needs no option
    put("home/me/.profile", "echo home file\n")
    put("home/me/.ashrc", "PS1='% '\necho rc file\n")
    t = Pty([exe], {**base, "TERM": "xterm", "NO_COLOR": "1"}, os.path.join(top, "work"))
    got = t.until(rb"% \s*$")
    check((b"home file" in got) == WIN and b"rc file" in got, "the files of a terminal: %r" % got)
    t.type("echo $HOME; ../bin\r", rb"home/me\s")
    t.until(rb"% \s*$")
    t.type("pwd\r", rb"/bin\s")
    t.until(rb"% \s*$")
    t.type("exit 6\r")
    check(t.end() == 6, "exit on a terminal")
    with open(home + "/.local/share/acuens/history", encoding="utf-8") as f:
        check(f.read().split("\n")[:2] == ["echo $HOME; ../bin", "pwd"], "the history is below HOME")
    check(os.path.isfile(home + "/.local/share/acuens/z.tsv"), "where z keeps its list")


# ------------------------------------------------------------------ --exec-json


def exec_json():
    keys = ["schema", "exit_code", "timed_out", "step_limited", "cancelled", "duration_ms", "cwd", "stdout", "stderr", "stdout_bytes", "stderr_bytes", "stdout_truncated", "stderr_truncated"]

    def ask(*args, data=b"", **more):
        p = subprocess.run([CLI, "--exec-json"] + list(args), input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=WORK, timeout=60, **more)
        line = p.stdout.decode("utf-8")  # it is UTF-8, whatever the script wrote
        check(line.count("\n") == 1 and line.endswith("}\n") and not p.stderr, "one line of JSON: %r %r" % (line[-200:], p.stderr))
        v = json.loads(line)
        check(list(v) == keys and v["schema"] == "acuens-sh-exec/1" and v["exit_code"] == p.returncode, "the names, the status: %r %r" % (list(v), p.returncode))
        check(v["duration_ms"] >= 0 and os.path.samefile(v["cwd"], WORK) or "cd " in " ".join(args), "cwd: %r" % v["cwd"])
        return v

    def ok(v, code, out="", err="", **more):
        want_ = dict(exit_code=code, stdout=out, stderr=err, timed_out=False, step_limited=False, cancelled=False, stdout_truncated=False, stderr_truncated=False)
        want_.update(more)
        bad = {k: v[k] for k in want_ if v[k] != want_[k]}
        check(not bad, "--exec-json: %r in place of %r" % (bad, {k: want_[k] for k in bad}))

    ok(ask("-c", "echo out; echo err >&2; exit 3"), 3, "out\n", "err\n", stdout_bytes=4, stderr_bytes=4)
    ok(ask(write("j.sh", "echo \"$1|$0\"; cat"), "a b", data="stdin é".encode()), 0, "a b|%s\nstdin é" % os.path.join(WORK, "j.sh"))
    ok(ask(data=b"echo from stdin\nfalse\n"), 1, "from stdin\n")
    ok(ask("-c", "printf '\\001\\037\\\"\\\\\\b\\f\\177\\t\\r\\n'"), 0, "\x01\x1f\"\\\b\f\x7f\t\r\n")
    ok(ask("-c", "printf '\\377a\\303\\0b\\355\\240\\200\\364\\220\\200\\200'"), 0, "\ufffda\ufffd\0b" + "\ufffd" * 7, stdout_bytes=12)
    for n, out in ((0, ""), (1, "a"), (2, "a"), (3, "a"), (4, "a中"), (5, "a中"), (7, "a中"), (8, "a中\U0001f600"), (9, "a中\U0001f600z")):
        ok(ask("--max-output=%d" % n, "-c", "printf 'a中\U0001f600z'; echo e >&2"), 0, out, "e\n"[:n], stdout_bytes=9, stdout_truncated=n < 9, stderr_truncated=n < 2)
    v = ask("--max-output=1k", "-c", "yes 0123456789abcde | head -c 3000000; yes é | head -c 5000 >&2")
    ok(v, 0, "0123456789abcde\n" * 64, "é\n" * 341, stdout_bytes=3000000, stderr_bytes=5000, stdout_truncated=True, stderr_truncated=True)
    v = ask("-c", "head -c 1100000 /dev/zero")
    check(len(v["stdout"]) == 1 << 20 and v["stdout_truncated"] and v["stdout_bytes"] == 1100000, "1 MiB is what is kept by itself")
    v = ask("--max-output=1G", "-c", "head -c 17000000 /dev/zero | tr '\\0' a")
    check(len(v["stdout"]) == 16 << 20 and v["stdout_truncated"], "16 MiB is the most that is kept")
    ok(ask("--max-steps=1000", "-c", "echo a; while :; do :; done"), 124, "a\n", step_limited=True)
    ok(ask("--restricted", "-c", "echo a; echo x >f || echo no"), 0, "a\nno\n", ask("--restricted", "-c", "echo x >f")["stderr"])
    ok(ask("--restricted", "--allow=nosuch", "-c", "ls >/dev/null; nosuch 2>/dev/null"), 127)
    ok(ask("-c", "kill -TERM $$; echo never"), 143, cancelled=True)
    ok(ask("-c", "trap 'echo bye' EXIT; echo a; exit 2"), 2, "a\nbye\n")
    ok(ask("-l", "-c", "echo x"), 0, "x\n") if not os.path.exists(os.path.expanduser("~/.profile")) else None
    # the time is over: nothing that was started is left, not even what does not want to end
    py = sys.executable.replace("\\", "/")
    child = write("child.py", """import os, signal, subprocess, sys, time
if sys.argv[1] == "stay":
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    if hasattr(signal, "SIGHUP"):
        signal.signal(signal.SIGHUP, signal.SIG_IGN)
    end = time.time() + 20
    while time.time() < end and not os.path.exists(sys.argv[2] + ".stop"):
        open(sys.argv[2], "w").write(str(time.time()))
        time.sleep(0.05)
else:
    p = subprocess.Popen([sys.executable, __file__, "stay", sys.argv[2]], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if sys.argv[1] == "wait":
        p.wait()
""")

    def alive(path, seconds=5):
        end = time.time() + seconds  # a system under load may be late with it
        while time.time() < end:
            a = os.path.getmtime(path)
            time.sleep(0.4)
            if os.path.getmtime(path) == a:
                return False
        return True

    env = dict(os.environ) if WIN else {"PATH": os.environ["PATH"]}
    for where, how, then in (("", "wait", ""), ("", "leave", "sleep 20; "), (" at a terminal", "wait", ""), (" at a terminal", "leave", "sleep 20; "), (" that reads the terminal", "wait", "")):
        mark = os.path.join(WORK, "alive " + how + where)
        if WIN and "reads" in where:
            continue
        for ms in (1500, 6000, 24000):  # under load it takes a while until all of them are there
            t0 = time.time()
            script = "'%s' '%s' %s '%s'%s; %secho never" % (py, child, how, mark, " </dev/tty" if "reads" in where else "", then)
            if where:  # nobody is at the terminal it was started from: what reads it finds the end
                t = Pty([CLI, "--exec-json", "--timeout=%d" % ms, "-c", "cat; read x; echo \"a$?\"; " + script], env, WORK, cols=2000)
                t.until(rb'"exit_code":124,"timed_out":true,.*"stdout":"a1\\n",', ms / 1000 + 20)
                check(t.end() == 124, "--timeout%s: another status" % where)
            else:
                v = ask("--timeout=%d" % ms, "-c", "echo a; " + script)
                ok(v, 124, "a\n", v["stderr"], timed_out=True)
                check(ms - 100 <= v["duration_ms"], "--timeout: %r ms" % v["duration_ms"])
            check(time.time() - t0 < ms / 1000 + 13.5, "--timeout%s: late" % where)
            if os.path.exists(mark):
                break
        check(not alive(mark), "%s%s: a child of a child lives on after --timeout" % (how, where))
    mark = os.path.join(WORK, "alive on")
    v = ask("--timeout=15000", "-c", "'%s' '%s' leave '%s'; while ! [ -e '%s' ]; do sleep 0.05; done" % (py, child, mark, mark))
    ok(v, 0, "")
    check(alive(mark, 0.1), "what a program leaves behind ends although there was time")
    write("alive on.stop", "")
    ok(ask("--timeout=300", "-c", "sleep 60 | cat; echo never"), 124, timed_out=True)
    ok(ask("--timeout=300", "-c", "while :; do :; done"), 124, timed_out=True)
    ok(ask("--timeout=20000", "-c", "echo quick"), 0, "quick\n")
    want(sh("--exec-json", "--timeout=x", "-c", ":"), 2, "", "--timeout: not a number")
    want(sh("--exec-json", "--max-output=x", "-c", ":"), 2, "", "--max-output: not a number")


# ------------------------------------------------------------------ installers


# what the installers of uv and of Bun do, in the order they do it, in our words; curl is a function that copies
UV = r"""#!/bin/sh
# shellcheck shell=dash
set -u
say() { [ "0" = "${QUIET:-0}" ] && echo "$1"; }
err() { say "ERROR: $1" >&2; exit 1; }
need_cmd() { if ! check_cmd "$1"; then err "need '$1' (command not found)"; fi; }
check_cmd() { command -v "$1" > /dev/null 2>&1; return $?; }
assert_nz() { if [ -z "$1" ]; then err "assert_nz $2"; fi; }
ensure() { if ! "$@"; then err "command failed: $*"; fi; }
ignore() { "$@"; }
get_architecture() {
    local _ostype _cputype
    _ostype="$(uname -s)"
    _cputype="$(uname -m)"
    if [ "$_ostype" = Darwin ] && [ "$_cputype" = i386 ]; then _cputype=x86_64; fi
    case "$_ostype" in
        Linux) _ostype=unknown-linux-gnu; _ext=.tar.gz ;;
        Darwin) _ostype=apple-darwin; _ext=.tar.gz ;;
        MINGW* | MSYS* | CYGWIN* | Windows_NT) _ostype=pc-windows-msvc; _ext=.zip ;;
        *) err "unrecognized OS type: $_ostype" ;;
    esac
    case "$_cputype" in
        aarch64 | arm64) _cputype=aarch64 ;;
        x86_64 | x86-64 | x64 | amd64) _cputype=x86_64 ;;
        *) err "unknown CPU type: $_cputype" ;;
    esac
    RETVAL="${_cputype}-${_ostype}"
}
verify_checksum() {
    local _file="$1" _style="$2" _want="$3" _is
    case "$_style" in
        sha256) need_cmd sha256sum; _is="$(sha256sum -b "$_file" | awk '{printf $1}')" ;;
        *) err "unknown checksum style" ;;
    esac
    [ "$(sha256sum "$_file" | awk '{print $1}')" = "$_is" ] || err "awk differs"
    if [ "$_is" != "$_want" ]; then err "checksum mismatch: want $_want, got $_is"; fi
}
add_install_dir_to_path() {
    local _line=". \"\$HOME/.local/bin/env\"" _rc="$HOME/.profile"
    cat <<EOF_ENV > "$1/env"
#!/bin/sh
# add binaries to PATH if they aren't added yet
case ":\${PATH}:" in
    *:"\$HOME/.local/bin":*)
        ;;
    *)
        export PATH="\$HOME/.local/bin:\$PATH"
        ;;
esac
EOF_ENV
    if ! grep -F "$_line" "$_rc" > /dev/null 2> /dev/null; then
        # a line that is not ended would swallow ours
        ensure echo "$_line" >> "$_rc"
        return 1
    fi
}
main() {
    local _arch _dir _file _url _bins _bin
    for _bin in uname mktemp chmod mkdir rm tar grep cat sha256sum awk; do need_cmd $_bin; done
    get_architecture || return 1
    _arch="$RETVAL"
    assert_nz "$_arch" "arch"
    case "$_ext" in
        .zip) need_cmd unzip; _bins="uv.exe uvx.exe" ;;
        *) _bins="uv uvx" ;;
    esac
    _dir="$(ensure mktemp -d)" || return 1
    _file="$_dir/input$_ext"
    _url="$BASE/uv-$_arch$_ext"
    say "downloading uv 9.9.9 $_arch" 1>&2
    ensure mkdir -p "$_dir"
    if ! curl -sSfL "$_url" -o "$_file"; then say "failed to download $_url"; exit 1; fi
    verify_checksum "$_file" sha256 "$(cat "$BASE/sum")"
    case "$_ext" in
        ".zip") ensure unzip -q "$_file" -d "$_dir" ;;
        ".tar."*) ensure tar xf "$_file" --strip-components 1 -C "$_dir" ;;
    esac
    ensure mkdir -p "$HOME/.local/bin"
    say "installing to $HOME/.local/bin"
    for _bin in $_bins; do
        ensure cp "$_dir/$_bin" "$HOME/.local/bin"
        ensure chmod +x "$HOME/.local/bin/$_bin"
        say "  $_bin"
    done
    say "everything's installed!"
    if ! add_install_dir_to_path "$HOME/.local/bin"; then
        say ""
        say "To add \$HOME/.local/bin to your PATH, either restart your shell or run:"
        say "    source \$HOME/.local/bin/env (sh, bash, zsh)"
    fi
    ignore rm -rf "$_dir"
}
main "$@" || exit 1
"""
BUN = r"""#!/usr/bin/env bash
set -euo pipefail
platform=$(uname -ms)
if [[ ${OS:-} = Windows_NT ]]; then
  if [[ $platform != MINGW64* ]]; then
    echo "this would start PowerShell" >&2
    exit 1
  fi
fi
Color_Off='' Red='' Green='' Dim='' Bold_White='' Bold_Green=''
if [[ -t 1 ]]; then
    Color_Off='\033[0m' Red='\033[0;31m' Green='\033[0;32m' Dim='\033[0;2m' Bold_Green='\033[1;32m' Bold_White='\033[1m'
fi
error() { echo -e "${Red}error${Color_Off}:" "$@" >&2; exit 1; }
info() { echo -e "${Dim}$@ ${Color_Off}"; }
info_bold() { echo -e "${Bold_White}$@ ${Color_Off}"; }
success() { echo -e "${Green}$@ ${Color_Off}"; }
command -v unzip >/dev/null || error 'unzip is required to install bun'
if [[ $# -gt 2 ]]; then error 'Too many arguments, only 2 are allowed.'; fi
case $platform in
'Darwin x86_64') target=darwin-x64 ;;
'Darwin arm64') target=darwin-aarch64 ;;
'Linux aarch64' | 'Linux arm64') target=linux-aarch64 ;;
'MINGW64'*) target=windows-x64 ;;
'Linux x86_64' | *) target=linux-x64 ;;
esac
case "$target" in
'linux'*) if [ -f /etc/alpine-release ]; then target="$target-musl"; fi ;;
esac
if [[ $target = darwin-x64 ]]; then
    if [[ $(sysctl -n sysctl.proc_translated 2>/dev/null) = 1 ]]; then target=darwin-aarch64; fi
fi
exe_name=bun
install_env=BUN_INSTALL
bin_env=\$$install_env/bin
install_dir=${!install_env:-$HOME/.bun}
bin_dir=$install_dir/bin
exe=$bin_dir/bun
if [[ ! -d $bin_dir ]]; then mkdir -p "$bin_dir" || error "Failed to create install directory \"$bin_dir\""; fi
curl --fail --location --progress-bar --output "$exe.zip" "$BASE/bun-$target.zip" || error "Failed to download bun"
unzip -oqd "$bin_dir" "$exe.zip" || error 'Failed to extract bun'
mv "$bin_dir/bun-$target/$exe_name" "$exe" || error 'Failed to move extracted bun to destination'
chmod +x "$exe" || error 'Failed to set permissions on bun executable'
rm -r "$bin_dir/bun-$target" "$exe.zip"
tildify() {
    if [[ $1 = $HOME/* ]]; then
        local replacement=\~/
        echo "${1/$HOME\//$replacement}"
    else
        echo "$1"
    fi
}
success "bun was installed successfully to $Bold_Green$(tildify "$exe")"
refresh_command=''
tilde_bin_dir=$(tildify "$bin_dir")
quoted_install_dir=\"${install_dir//\"/\\\"}\"
if [[ $quoted_install_dir = \"$HOME/* ]]; then quoted_install_dir=${quoted_install_dir/$HOME\//\$HOME/}; fi
echo
case $(basename "$SHELL") in
bash | acuens-sh | acuens-sh.exe | sh)
    commands=("export $install_env=$quoted_install_dir" "export PATH=\"$bin_env:\$PATH\"")
    bash_configs=("$HOME/.bash_profile" "$HOME/.bashrc")
    if [[ ${XDG_CONFIG_HOME:-} ]]; then bash_configs+=("$XDG_CONFIG_HOME/bash_profile" "$XDG_CONFIG_HOME/bashrc"); fi
    set_manually=true
    for bash_config in "${bash_configs[@]}"; do
        if [[ -w $bash_config ]]; then
            { echo -e '\n# bun'; for command in "${commands[@]}"; do echo "$command"; done } >>"$bash_config"
            info "Added \"$tilde_bin_dir\" to \$PATH in \"$(tildify "$bash_config")\""
            refresh_command="source $bash_config"
            set_manually=false
            break
        fi
    done
    if [[ $set_manually = true ]]; then
        echo "Manually add the directory to $(tildify "$HOME/.bashrc") (or similar):"
        for command in "${commands[@]}"; do info_bold "  $command"; done
    fi
    ;;
*) error "what shell is this: $SHELL" ;;
esac
echo
info "To get started, run:"
echo
if [[ $refresh_command ]]; then info_bold "  $refresh_command"; fi
info_bold "  bun --help"
"""
FETCH = r"""curl() {
    local to= from=
    while [ $# -gt 0 ]; do
        case $1 in
            -o | --output) to=$2; shift ;;
            -*) ;;
            *) from=$1 ;;
        esac
        shift
    done
    cp "$from" "$to"
}
"""


def installers():
    """mv, cp and chmod find tool.exe where a script says tool (Windows only); the installers of uv and Bun run through"""
    d = os.path.join(WORK, "exe")
    os.makedirs(d)

    def do(script, code, out="", err=""):
        want(sh("-c", script, cwd=d), code, out, err, script)

    E = "No such file or directory"
    do("mkdir a b; echo 1 >a/bun.exe; mv a/bun b/bun" + ("; ls a b" if WIN else ""), 0 if WIN else 1, "a:\n\nb:\nbun.exe\n" if WIN else "", "" if WIN else "^mv: cannot stat 'a/bun': %s\n$" % E)
    if WIN:
        do("cp b/bun a/tool; cp b/bun a; cp b/bun a/x.exe; cp b/bun a/y.EXE; cp -v b/bun a/z; cd a; ls", 0, "'b/bun.exe' -> 'a/z.exe'\nbun.exe\ntool.exe\nx.exe\ny.EXE\nz.exe\n", "")
        do("rm a/*; cp -T b/bun a/one; cp -t a b/bun; mv a/one a/two; chmod +x a/two; chmod 755 a/two; echo $?; ls a", 0, "0\nbun.exe\ntwo.exe\n", "")
        do("echo old >a/two; cp a/two a/three; cat a/three; mv a/two a/four; ls a; cat a/two.exe", 0, "old\nbun.exe\nfour\nthree\ntwo.exe\n1\n", "")
        do("mv a/none b; echo $?; mv a/two. b; echo $?; mv a/two/ b; echo $?; ln a/two a/five; echo $?; rm a/two; echo $?", 0, "1\n1\n1\n1\n1\n", E)
        do("mkdir c.exe; mv c d; echo $?; chmod +x c; echo $?; cp -r c d; echo $?; ls -d c.exe", 0, "1\n1\n1\nc.exe\n", E)
        do("mv b/bun . && mv bun b/ && mv b/bun new/ ; echo $?; ls b", 0, "1\nbun.exe\n", "new/")
        do("cp a/two.exe a/bun b; ls b; cp a/two a/bun c.exe; ls c.exe", 0, "bun.exe\ntwo.exe\nbun.exe\ntwo.exe\n", "")
    else:
        do("cp a/bun b; echo $?; chmod +x a/bun; echo $?; ls a b", 0, "1\n1\na:\nbun.exe\n\nb:\n", E)

    base, home = os.path.join(WORK, "served").replace("\\", "/"), os.path.join(WORK, "home of me").replace("\\", "/")
    os.makedirs(base)
    os.makedirs(home)
    x = ".exe" if WIN else ""
    uname = sh("-c", "uname -ms")[1].split()
    check(not WIN or uname[0].startswith("MINGW64"), "uname: %r" % uname)
    cpu = "aarch64" if uname[1] in ("arm64", "aarch64") else "x86_64"
    system = "windows" if WIN else uname[0].lower()
    tool = b"MZ or ELF\0" * 5000
    with zipfile.ZipFile(base + "/bun-%s-%s.zip" % (system, {"x86_64": "x64"}.get(cpu, cpu)), "w", zipfile.ZIP_DEFLATED) as z:
        top = "bun-%s-%s/" % (system, {"x86_64": "x64"}.get(cpu, cpu))
        z.writestr(top, b"")
        z.writestr(top + "bun" + x, tool)
    name = base + "/uv-%s-%s" % (cpu, {"windows": "pc-windows-msvc.zip", "linux": "unknown-linux-gnu.tar.gz", "darwin": "apple-darwin.tar.gz"}[system])
    if WIN:
        with zipfile.ZipFile(name, "w", zipfile.ZIP_DEFLATED) as z:
            for n in ("uv.exe", "uvx.exe"):
                z.writestr(n, tool + n.encode())
    else:
        with tarfile.open(name, "w:gz") as z:
            for n in ("uv", "uvx"):
                i = tarfile.TarInfo("uv-dir/" + n)
                i.size, i.mode = len(tool) + len(n), 0o755
                z.addfile(i, io.BytesIO(tool + n.encode()))
    with open(name, "rb") as f:
        write("served/sum", hashlib.sha256(f.read()).hexdigest() + "\n")
    write("uv.sh", FETCH + UV)
    write("bun.sh", FETCH + BUN)
    write("home of me/.profile", "# mine\n")
    env = {k: v for k, v in os.environ.items() if k.upper() in ("SYSTEMROOT", "PATH", "TEMP", "TMP", "OS")}
    env.update({"HOME": home, "BASE": base, "SHELL": "/bin/acuens-sh", "TMPDIR": WORK.replace("\\", "/")})

    def text(n):
        with open(home + "/" + n, "rb") as f:
            return f.read()

    told = "installing to %s/.local/bin\n  uv%s\n  uvx%s\neverything's installed!\n" % (home, x, x)
    more = "\nTo add $HOME/.local/bin to your PATH, either restart your shell or run:\n    source $HOME/.local/bin/env (sh, bash, zsh)\n"
    want(sh("uv.sh", env=env), 0, told + more, "^downloading uv 9.9.9 %s-[a-z-]*\r?\n$" % cpu, "uv, for the first time")
    want(sh("uv.sh", env=env), 0, told, "^downloading [^\n]*\n$", "uv, once more")
    check(text(".profile") == b"# mine\n. \"$HOME/.local/bin/env\"\n", "uv: .profile: %r" % text(".profile"))
    check(text(".local/bin/uvx" + x) == tool + b"uvx" + x.encode(), "uv: uvx is not what was in the archive")
    check(not [n for n in os.listdir(WORK) if n.startswith("tmp.")], "uv: something is left in TMPDIR")
    want(sh("-c", ". ~/.profile; . ~/.profile; case $PATH in \"$HOME/.local/bin:$HOME\"*) echo twice;; \"$HOME/.local/bin:\"*) echo once;; esac; command -v uv", env=env), 0, "once\n%s/.local/bin/uv%s\n" % (home, x), "", "uv: the new PATH")
    write("served/sum", "0" * 64 + "\n")
    want(sh("uv.sh", env=env), 1, "", "ERROR: checksum mismatch: want 0{64}, got [0-9a-f]{64}\n$", "uv: a wrong checksum")

    out = "bun was installed successfully to ~/.bun/bin/bun \n\n%s\nTo get started, run: \n\n%s  bun --help \n"
    by_hand = "Manually add the directory to ~/.bashrc (or similar):\n  export BUN_INSTALL=\"$HOME/.bun\" \n  export PATH=\"$BUN_INSTALL/bin:$PATH\" \n"
    want(sh("bun.sh", env=env), 0, out % (by_hand, ""), "", "bun, for the first time")
    write("home of me/.bashrc", "# mine\n")
    want(sh("bun.sh", env=env), 0, out % ("Added \"~/.bun/bin\" to $PATH in \"~/.bashrc\" \n", "  source %s/.bashrc \n" % home), "", "bun, once more")
    check(os.listdir(home + "/.bun/bin") == ["bun" + x] and text(".bun/bin/bun" + x) == tool, "bun: %r" % os.listdir(home + "/.bun/bin"))
    check(text(".bashrc") == b"# mine\n\n# bun\nexport BUN_INSTALL=\"$HOME/.bun\"\nexport PATH=\"$BUN_INSTALL/bin:$PATH\"\n", "bun: .bashrc: %r" % text(".bashrc"))
    want(sh("bun.sh", "1", "2", "3", env=env), 1, "", "^error: Too many arguments", "bun: three arguments")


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
        parity.remove(d)
        same = [re.sub(rb"acuens-sh-alt", b"acuens-sh", x) if isinstance(x, bytes) else x for x in b] == list(a)
        check(same or vary.search(c["text"]), "%s: the two programs disagree: %r %r" % (c["name"], a, b))

    with cf.ThreadPoolExecutor(6) as ex:
        list(ex.map(one, enumerate(cases)))


def main():
    global CLI, CLI2, WORK
    sys.stdout.reconfigure(encoding="utf-8", errors="backslashreplace")
    parts = {"options": options, "arguments": arguments, "programs": programs, "signals": signals, "terminal": terminal, "hidden": hidden, "shared": shared, "editor": editor, "root": root, "exec_json": exec_json, "installers": installers, "twins": twins}
    ap = argparse.ArgumentParser()
    ap.add_argument("--cli", required=True)
    ap.add_argument("--cli2")
    ap.add_argument("--work", default="build/cli")
    ap.add_argument("--only", choices=sorted(parts))
    a = ap.parse_args()
    CLI, CLI2, WORK = os.path.abspath(a.cli), a.cli2 and os.path.abspath(a.cli2), os.path.abspath(a.work)
    parity.remove(WORK)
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
        parity.remove(WORK)
    return bool(FAILS)


if __name__ == "__main__":
    sys.exit(main())
