#!/usr/bin/env python3
"""Runs every script of test/cases with acuens-sh, each in a fresh directory of its own, and compares
standard output, standard error and exit status byte for byte: on Linux with what the shells and tools
of this machine do, everywhere with test/cases/expected.json, which is what they did on Debian 13
(bash 5.2, dash 0.5.12, coreutils 9.7, grep 3.11, sed 4.9, findutils 4.10, diffutils 3.10).

    parity.py --sh PROGRAM --work DIR [--only REGEX] [--jobs N] [--json FILE] [--record | --recorded] [FILE...]
    parity.py --sh PROGRAM --work DIR --record-for TOOL[,TOOL]... [--bash BASH]

--record (Linux) writes expected.json anew from the reference shells; --recorded compares with it alone.
--record-for does so for the cases that need=TOOL, on any system where bash and that tool are.

A case begins with a line `### name [flags]`; the script is what follows up to the next one. Flags:
  dash     also against dash (output and status; its messages are worded in its own way)
  noerr    standard error is not compared (the wording is acuens-sh's own)
  linux    only on Linux: permissions, devices, links as they are there
  live     what comes depends on the file system: not in expected.json
  posix    not on Windows, which has no such thing, or has it in another way
  links    where this user may make symbolic links (on Windows a privilege)
  sort     the lines of the output are compared as a set (a directory has no order)
  need=T   what the tool T prints, which Debian does not come with: against bash only where T is there,
           recorded with --record-for
  in=TEXT  standard input, with \\n \\t \\0 as escapes; without it: empty
The working directory holds what fixtures() makes.
"""
import argparse
import concurrent.futures as cf
import json
import os
import re
import shutil
import signal
import subprocess
import sys

WHEN = 1700000000  # every fixture's time


def fixtures(d):
    files = {
        "a.txt": b"apple\nbanana\ncherry\napple pie\nBanana split\n",
        "n.txt": b"10\n9\n2\n1\n-5\n3.5\n100\n2\n0x1f\n\n1e2\n",
        "u.txt": "h\u00e9llo w\u00f6rld\n\u4e2d\u6587 \u6d4b\u8bd5\n\u00c9toile\nplain\n".encode(),
        "noeol": b"one\ntwo\nthree",
        "empty": b"",
        "csv": b"id,name,qty\n1,ann,30\n2,bob,4\n3,cy,100\n4,ann,7\n",
        "tab": b"a\tb\tc\nd\te\tf\n\tx\t\nnotab\n",
        "bin": bytes(range(256)) * 3,
        "zero": b"a\0b\nc\0d\n",
        "crlf": b"x\r\ny\r\nz\r\n",
        "dup": b"a\na\nb\nB\nb\nc\nc\nc\n",
        "ini": b"[one]\nkey = 1\n# note\n[two]\nkey=2\nother = x y\n",
        "tree/main.c": b"int main(void) { return 0; }\n",
        "tree/util.c": b"int util(int a) { return a + 1; } // TODO\n",
        "tree/util.h": b"int util(int a);\n",
        "tree/test_util.c": b"// test TODO\n",
        "tree/.hidden": b"secret\n",
        "tree/sub/deep/x.c": b"x\n",
        "tree/sub/deep/y.txt": b"why\nTODO later\n",
        "tree/sub/z z.txt": b"space\n",
        "tree/void/keep": b"",
    }
    for name, data in files.items():
        p = os.path.join(d, name)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(data)
    os.mkdir(os.path.join(d, "tree/none"))
    for root, dirs, names in os.walk(d, topdown=False):
        for n in names + dirs:
            os.utime(os.path.join(root, n), (WHEN, WHEN))
            if os.name == "posix":
                os.chmod(os.path.join(root, n), 0o755 if n in dirs else 0o644)


def has_links(d):
    os.makedirs(d, exist_ok=True)
    p = os.path.join(d, "probe-link")
    try:
        os.symlink("nowhere", p)
        os.remove(p)
        return True
    except OSError:
        return False


def load(path):
    cases, cur = [], None
    with open(path, encoding="utf-8", newline="") as f:
        for line in f:
            if line.startswith("### "):
                m = re.match(r"### (.*?)(?: \[(.*)\])?\n$", line)
                flags = m.group(2) or ""
                cur = {"name": m.group(1), "in": b"", "flags": set(), "text": ""}
                if "in=" in flags:
                    flags, text = flags.split("in=", 1)
                    esc = {"\\n": "\n", "\\t": "\t", "\\0": "\0", "\\\\": "\\", "\\r": "\r"}
                    cur["in"] = re.sub(r"\\[nt0r\\]", lambda x: esc[x.group(0)], text).encode()
                cur["flags"] = set(flags.split())
                cases.append(cur)
            elif cur:
                cur["text"] += line
    return cases


def remove(d):
    for at, _, names in os.walk(d) if os.name == "nt" else ():
        for n in names:
            os.chmod(os.path.join(at, n), 0o600)  # Windows does not delete what is read-only
    shutil.rmtree(d, ignore_errors=True)


def run(argv, case, d, path):
    remove(d)
    os.makedirs(d)
    fixtures(d)
    with open(os.path.join(d, "t.sh"), "w", encoding="utf-8", newline="") as f:
        f.write(case["text"])
    env = {"PATH": path, "HOME": "/", "LC_ALL": "C.UTF-8", "TZ": "UTC", "TERM": "dumb"}
    for k in ("SYSTEMROOT", "TEMP", "TMP", "ASAN_OPTIONS", "UBSAN_OPTIONS", "LSAN_OPTIONS", "TSAN_OPTIONS"):
        if k in os.environ:
            env[k] = os.environ[k]
    try:
        p = subprocess.run(argv + ["t.sh", "one", "two three"], cwd=d, env=env, input=case["in"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
        here = [d.replace("\\", "/").encode(), os.path.realpath(d).replace("\\", "/").encode()]
        out, err = p.stdout, p.stderr
        for h in sorted(set(here), key=len, reverse=True):
            out, err = out.replace(h, b"<WORK>"), err.replace(h, b"<WORK>")
        return out, err, p.returncode
    except subprocess.TimeoutExpired as e:
        return e.stdout or b"", b"TIMEOUT", -999


def usual(err):
    return err.replace("\u2018".encode(), b"'").replace("\u2019".encode(), b"'")


def show(b):
    return "".join("    " + x + "\n" for x in b.decode("utf-8", "backslashreplace")[:3000].split("\n")[:60])


def text(b):
    return b.decode("utf-8", "surrogateescape").encode("utf-8", "backslashreplace").decode()


def compare(name, c, ref, mine):
    bad = []
    if (sorted(ref[0].split(b"\n")) != sorted(mine[0].split(b"\n"))) if "sort" in c["flags"] else ref[0] != mine[0]:
        bad.append("stdout\n  %s:\n%s  acuens-sh:\n%s" % (name, show(ref[0]), show(mine[0])))
    if name != "dash" and "noerr" not in c["flags"] and ref[1] != mine[1]:
        bad.append("stderr\n  %s:\n%s  acuens-sh:\n%s" % (name, show(ref[1]), show(mine[1])))
    if ref[2] != mine[2]:
        bad.append("status %s: %d, acuens-sh: %d" % (name, ref[2], mine[2]))
    return bad


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="backslashreplace")
    os.umask(0o022)  # as where expected.json was written: what the scripts make has modes
    for name in ("SIGINT", "SIGQUIT"):  # ignored in what `&` started, and `trap` would tell
        if hasattr(signal, name):
            signal.signal(getattr(signal, name), signal.SIG_DFL)
    ap = argparse.ArgumentParser()
    ap.add_argument("--sh", required=True)
    ap.add_argument("--bash", default="bash")
    ap.add_argument("--dash", default="dash")
    ap.add_argument("--work", required=True)
    ap.add_argument("--json")
    ap.add_argument("--only", default="")
    ap.add_argument("--record", action="store_true")
    ap.add_argument("--recorded", action="store_true")
    ap.add_argument("--record-for", default="")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    ap.add_argument("files", nargs="*")
    a = ap.parse_args()
    here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "cases")
    files = a.files or sorted(os.path.join(here, n) for n in os.listdir(here) if n.endswith(".txt"))
    sh, linux = os.path.abspath(a.sh), sys.platform.startswith("linux")
    tools = [t for t in a.record_for.split(",") if t]
    refs = [(n, shutil.which(x)) for n, x in (("bash", a.bash), ("dash", a.dash))] if (linux and not a.recorded) or tools else []
    refs = [(n, x) for n, x in refs if x]
    if a.record and len(refs) < 2 or tools and not (refs and all(map(shutil.which, tools))):
        sys.exit("parity: --record needs a Linux system with bash and dash, --record-for bash and these tools")
    with open(os.path.join(here, "expected.json"), encoding="utf-8") as f:
        old = json.load(f)["cases"]
    expected = {} if a.record else dict(old)
    path, cases, links = os.environ["PATH"], [], has_links(a.work)
    for f in files:
        for c in load(f):
            c["file"] = os.path.basename(f)
            c["key"] = c["file"][:-4] + ": " + c["name"]
            c["need"] = [x[5:] for x in c["flags"] if x.startswith("need=")]
            if tools and not set(c["need"]) & set(tools):
                continue
            if a.record and c["need"] and c["key"] in old:
                expected[c["key"]] = old[c["key"]]
            if a.only and not re.search(a.only, c["name"]) or "linux" in c["flags"] and not linux or "posix" in c["flags"] and os.name == "nt" or "links" in c["flags"] and not links:
                continue
            cases.append(c)

    def one(job):
        i, c = job
        d = os.path.join(os.path.abspath(a.work), "c%03d" % i)
        mine = run([sh], c, os.path.join(d, "w"), path)
        out = []
        for name, exe in refs:
            if name == "dash" and "dash" not in c["flags"] or not all(map(shutil.which, c["need"])):
                continue
            ref = run([exe], c, os.path.join(d, "w"), path)
            ref = ref[0], usual(ref[1]), ref[2]
            if name == "bash" and (tools or a.record and not c["need"]) and "live" not in c["flags"]:
                expected[c["key"]] = {"out": text(ref[0]), "err": text(ref[1]), "status": ref[2]}
            out.append((name, compare(name, c, ref, mine)))
        if not a.record and not tools and "live" not in c["flags"]:
            e = expected.get(c["key"])
            if e is None:
                out.append(("expected", ["is not in expected.json: run --record on Linux"]))
            else:  # both sides in the form of the file
                ref = e["out"].encode(), e["err"].encode(), e["status"]
                out.append(("expected", compare("expected", c, ref, (text(mine[0]).encode(), text(mine[1]).encode(), mine[2]))))
        remove(d)
        return c, out

    total, failed = {"bash": 0, "dash": 0, "expected": 0}, 0
    with cf.ThreadPoolExecutor(a.jobs) as ex:
        for c, out in ex.map(one, enumerate(cases)):
            for name, bad in out:
                total[name] += 1
                if bad:
                    failed += 1
                    print("FAIL %s: %s (against %s)\n%s" % (c["file"], c["name"], name, "".join("  " + b + "\n" for b in bad)))
    if a.record or tools:
        with open(os.path.join(here, "expected.json"), "w", encoding="utf-8", newline="\n") as f:
            json.dump({"schema": "acuens-parity/1", "reference": "Debian 13: bash 5.2.37, coreutils 9.7, grep 3.11, sed 4.9, findutils 4.10, diffutils 3.10, mawk 1.3.4, tar 1.35; where a case needs one: jq, ripgrep, gawk as MSYS2 has them", "cases": {k: expected[k] for k in sorted(expected)}}, f, ensure_ascii=False, indent=0)
            f.write("\n")
    print("parity: %d scripts; %d against bash, %d against dash, %d against expected.json; %d differences" % (len(cases), total["bash"], total["dash"], total["expected"], failed))
    if a.json:
        with open(a.json, "w", encoding="utf-8", newline="\n") as f:
            json.dump({"scripts": len(cases), "bash": total["bash"], "dash": total["dash"], "expected": total["expected"], "failed": failed}, f)
    return 1 if failed or not cases else 0


if __name__ == "__main__":
    sys.exit(main())
