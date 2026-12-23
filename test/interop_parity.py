#!/usr/bin/env python3
"""interop_parity.py - data that goes to other implementations and comes back from them.

    interop_parity.py --cli PROGRAM [--work DIR] [--json FILE]

    hashes   sha256sum against hashlib and the system's sha256sum -c, both ways; crc32 against zlib
    gzip     levels 1 to 9 read by Python's gzip and the system's; theirs read by us; damaged data refused
    zstd     levels 1 to 9 read by the system's zstd where there is one (else by ourselves), and back
    text     sort, uniq, wc, cut, tr, head, tail, grep against the same thing written in Python
    diff     what diff -u says, applied by a patch written here, gives the other file

Python standard library only, offline. A system tool that is not there is named in the last line.
"""
import argparse
import gzip
import hashlib
import json
import os
import random
import re
import shutil
import subprocess
import sys
import zlib

FAILS, COUNT, ABSENT = [], [0], set()
CLI, WORK = "", ""


def check(ok, msg):
    COUNT[0] += 1
    if not ok:
        FAILS.append(msg)
        print("FAIL " + msg)
    return ok


def ash(script, *args, data=b"", want=0):
    p = subprocess.run([CLI, "-c", script, "t"] + list(args), input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=WORK, timeout=120)
    if want is not None:
        check(p.returncode == want, "%s: status %d: %s" % (script, p.returncode, p.stderr[-200:]))
    return p.stdout


def system(tool, *args, data=b""):
    exe = shutil.which(tool)
    if not exe:
        ABSENT.add(tool)
        return None
    p = subprocess.run([exe] + list(args), input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=WORK, timeout=120, env=dict(os.environ, LC_ALL="C"))
    return p.stdout if p.returncode == 0 else b"status %d: " % p.returncode + p.stderr


def samples():
    rnd = random.Random(3)
    words = [bytes(rnd.choice(b"etaoinshrdlu") for _ in range(rnd.randrange(1, 9))) for _ in range(300)]
    text = b"\n".join(b" ".join(rnd.choice(words) for _ in range(rnd.randrange(12))) for _ in range(12000)) + b"\n"
    return {
        "empty": b"", "one": b"x", "text": text, "random": rnd.randbytes(300000) if hasattr(rnd, "randbytes") else os.urandom(300000), "zeros": bytes(1 << 20),
        "bytes": bytes(range(256)) * 700, "runs": b"".join(bytes([rnd.randrange(4)]) * rnd.randrange(400) for _ in range(3000)), "edge": bytes(65535), "edge2": text[:131072], "edge3": text[:131073],
    }


def hashes(files):
    names = sorted(files)
    out = ash('sha256sum "$@"', *names)
    want = "".join("%s  %s\n" % (hashlib.sha256(files[n]).hexdigest(), n) for n in names).encode()
    check(out == want, "sha256sum")
    with open(os.path.join(WORK, "sums"), "wb") as f:
        f.write(out)
    theirs = system("sha256sum", "-c", "sums")
    check(theirs is None or theirs == "".join("%s: OK\n" % n for n in names).encode(), "the system's sha256sum -c: %r" % (theirs or b"")[:200])
    theirs = system("sha256sum", *names)
    check(theirs is None or b": FAILED" not in ash("sha256sum -c -", data=theirs), "sha256sum -c of the system's list")
    check(ash("sha256sum -c sums; echo $?", data=b"") == "".join("%s: OK\n" % n for n in names).encode() + b"0\n", "sha256sum -c")
    bad = out.replace(out[:4], b"0000", 1) if out[:4] != b"0000" else out.replace(out[:4], b"1111", 1)
    check(ash("sha256sum -c 2>/dev/null", data=bad, want=1).count(b": FAILED\n") == 1, "sha256sum -c finds a wrong one")
    for n in names:
        check(ash('crc32 "$1"', n).split()[0] == b"%08x" % zlib.crc32(files[n]), "crc32 " + n)
    # the test vector of BLAKE3 for 0, 1, 2, ... (its first 251 bytes repeat), known answers for three lengths
    known = {0: "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262", 1: "2d3adedff11b61f14c886e35afa036736dcd87a74d27b5c1510225d0f592e213", 1024: "42214739f095a406f3fc83deb889744ac00df831c10daa55189b5d121c855af7"}
    for n, h in known.items():
        check(ash("blake3sum", data=bytes(i % 251 for i in range(n))) == h.encode() + b"  -\n", "blake3sum of %d bytes" % n)


def compression(files):
    for n, data in files.items():
        for level in (1, 2, 3, 4, 5, 6, 7, 8, 9) if n in ("text", "runs") else (1, 6, 9):
            z = ash("gzip -c -%d" % level, data=data)
            check(gzip.decompress(z) == data, "gzip -%d %s: Python reads something else" % (level, n))
            theirs = system("gzip", "-dc", data=z) if level in (1, 6, 9) else None
            check(theirs is None or theirs == data, "gzip -%d %s: gzip reads something else" % (level, n))
            check(ash("gunzip -c", data=gzip.compress(data, level)) == data, "gunzip of Python's level %d, %s" % (level, n))
        check(ash("gunzip", data=gzip.compress(data[: len(data) // 2]) + gzip.compress(data[len(data) // 2 :])) == data, "gunzip of two members, " + n)
        theirs = system("gzip", "-c", n)
        check(theirs is None or ash("gunzip", data=theirs) == data, "gunzip of gzip's, " + n)
        check(ash('gzip -k "$1" && gunzip -c "$1.gz" && rm "$1.gz"', n) == data, "gzip -k, " + n)
        for level in (1, 2, 3, 4, 5, 6, 7, 8, 9) if n in ("text", "runs") else (1, 3, 9):
            z = ash("zstd -c -%d" % level, data=data)
            check(ash("unzstd -c", data=z) == data, "zstd -%d %s" % (level, n))
            theirs = system("zstd", "-dc", data=z)
            check(theirs is None or theirs == data, "zstd -%d %s: zstd reads something else" % (level, n))
        for level in ("-1", "-3", "-19"):
            theirs = system("zstd", "-c", level, data=data)
            check(theirs is None or ash("unzstd -c", data=theirs) == data, "unzstd of zstd's %s, %s" % (level, n))
        if len(data) > 100:
            for tool, z in (("gunzip", gzip.compress(data)), ("unzstd", ash("zstd -c", data=data))):
                hurt = bytearray(z)
                hurt[len(hurt) // 2] ^= 0x10
                p = subprocess.run([CLI, "-c", tool + " -c"], input=bytes(hurt), stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=WORK)
                check(p.returncode != 0 or p.stdout == data, "%s takes damaged data, %s" % (tool, n))
                p = subprocess.run([CLI, "-c", tool + " -c"], input=z[:-5], stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=WORK)
                check(p.returncode != 0 and p.stderr, "%s takes data that ends early, %s" % (tool, n))


def text_tools(files):
    data = files["text"]
    lines = data.split(b"\n")[:-1]

    def join(v):
        return b"".join(x + b"\n" for x in v)

    check(ash("sort text") == join(sorted(lines)), "sort")
    check(ash("sort -ru text") == join(sorted(set(lines), reverse=True)), "sort -ru")
    check(ash("sort -t' ' -k2,2 -s text") == join(sorted(lines, key=lambda x: (x.split(b" ") + [b""])[1])), "sort -k2,2 -s")
    nums = [random.Random(5).randrange(-10**6, 10**6) for _ in range(20000)]
    check(ash("sort -n", data=b"".join(b"%d\n" % n for n in nums)) == b"".join(b"%d\n" % n for n in sorted(nums)), "sort -n")
    check(ash("wc text").split() == [b"%d" % len(lines), b"%d" % len(data.split()), b"%d" % len(data), b"text"], "wc")
    check(ash("cut -d' ' -f2-3,5 text") == join(b" ".join(f[i] for i in (1, 2, 4) if i < len(f)) if len(f) > 1 else f[0] for f in (x.split(b" ") for x in lines)), "cut")
    check(ash("tr a-m n-z < text") == data.translate(bytes.maketrans(b"abcdefghijklm", b"nopqrstuvwxyz")), "tr")
    check(ash("tr -s e < text") == re.sub(rb"e+", b"e", data), "tr -s")
    check(ash("head -n 100 text; tail -n 77 text; head -c 1000 text; tail -c 999 text; tail -n +11990 text") == join(lines[:100]) + join(lines[-77:]) + data[:1000] + data[-999:] + join(lines[11989:]), "head and tail")
    count = {}
    for w in data.split():
        count[w] = count.get(w, 0) + 1
    check(ash("tr ' ' '\\n' < text | grep . | sort | uniq -c | sort -k1,1nr -k2") == b"".join(b"%7d %s\n" % (n, w) for w, n in sorted(count.items(), key=lambda x: (-x[1], x[0]))), "a count of words")
    for p in (r"^(.)(.*)\1$", r"(th|he|in)+ ", r"\bt[^ ]*e\b", r"e{2,}|o{2,}", r"^[a-e]?[^ ]{7,8}( |$)"):
        want = join(x for x in lines if re.search(p.encode(), x))
        check(ash('grep -E -e "$1" text', p, want=None) == want, "grep -E " + p)
    check(ash("sed -E 's/([a-z]+) ([a-z]+)/\\2 \\1/2g' text | sha256sum") == hashlib.sha256(re.sub(rb"(?m)^(?:.*)$", lambda m: swapped(m.group(0)), data)).hexdigest().encode() + b"  -\n", "sed")


def swapped(line):
    seen = [0]

    def one(m):
        seen[0] += 1
        return m.group(0) if seen[0] < 2 else m.group(2) + b" " + m.group(1)

    return re.sub(rb"([a-z]+) ([a-z]+)", one, line)


def patched(old, diff):
    """the other file, from the first one and the lines of diff -u"""
    out, at = [], 0
    for line in diff.split(b"\n")[2:]:
        m = re.match(rb"@@ -(\d+)(?:,(\d+))? \+\d+(?:,\d+)? @@", line)
        if m:
            start = int(m.group(1)) - (m.group(2) != b"0")
            out += old[at:start]
            at = start
        elif line[:1] == b" ":
            assert old[at] == line[1:]
            out.append(old[at])
            at += 1
        elif line[:1] == b"-":
            assert old[at] == line[1:]
            at += 1
        elif line[:1] == b"+":
            out.append(line[1:])
    return out + old[at:]


def diffs():
    rnd = random.Random(11)
    for k in range(60):
        a = [b"%d" % rnd.randrange(12 if k % 2 else 500) for _ in range(rnd.randrange(1, 300))]
        b = list(a)
        for _ in range(rnd.randrange(12)):
            i = rnd.randrange(len(b) + 1)
            if rnd.random() < 0.5:
                del b[i : i + rnd.randrange(5)]
            else:
                b[i:i] = [b"new %d" % rnd.randrange(9) for _ in range(rnd.randrange(1, 5))]
        for name, v in (("a", a), ("b", b)):
            with open(os.path.join(WORK, "diff." + name), "wb") as f:
                f.write(b"".join(x + b"\n" for x in v))
        out = ash("diff -u diff.a diff.b", want=int(a != b))
        try:
            check((patched(a, out) if out else a) == b, "diff -u, case %d" % k)
        except AssertionError:
            check(False, "diff -u, case %d: does not apply" % k)


def main():
    global CLI, WORK
    ap = argparse.ArgumentParser()
    ap.add_argument("--cli", required=True)
    ap.add_argument("--work", default="build/interop")
    ap.add_argument("--json")
    a = ap.parse_args()
    CLI, WORK = os.path.abspath(a.cli), os.path.abspath(a.work)
    shutil.rmtree(WORK, ignore_errors=True)
    os.makedirs(WORK)
    files = samples()
    for n, data in files.items():
        with open(os.path.join(WORK, n), "wb") as f:
            f.write(data)
    hashes(files)
    compression(files)
    text_tools(files)
    diffs()
    print("interop_parity: %d checks, %d failed%s" % (COUNT[0], len(FAILS), "; not on this machine: " + ", ".join(sorted(ABSENT)) if ABSENT else ""))
    if a.json:
        with open(a.json, "w", encoding="utf-8", newline="\n") as f:
            json.dump({"checks": COUNT[0], "failed": len(FAILS), "absent": sorted(ABSENT)}, f)
    if not FAILS:
        shutil.rmtree(WORK, ignore_errors=True)
    return bool(FAILS)


if __name__ == "__main__":
    sys.exit(main())
