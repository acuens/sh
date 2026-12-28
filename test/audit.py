#!/usr/bin/env python3
"""audit.py - the hard gates of acuens/sh, Python standard library only.

    audit.py --binaries build --os windows|linux|macos --cli-max N [--glibc-max 2.34]
    audit.py --macho LIB.a         every global symbol of a library for macOS is ours, constants ('S') included
    audit.py --source .            layout, includes, no fork / libm / socket / third-party code, invariants.json, LF
    audit.py --deps .              deps.lock pins acuens/pack 1.0.0 file by file, the cache matches it
    audit.py --workflows .github/workflows
    audit.py --privacy . [--any-author]
                                   --any-author (CI, release, other clones): any commit author, and remotes
                                   allowed when their URLs carry no token, password, user path or e-mail
"""
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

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
    p = subprocess.run(list(cmd), capture_output=True)
    return p.returncode, p.stdout.decode("utf-8", "replace"), p.stderr.decode("utf-8", "replace")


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


# ---------------------------------------------------------------- binaries

ALLOWED_DLL = re.compile(r"(?i)(?:kernel32|advapi32)\.dll|api-ms-win-crt-[a-z0-9-]+\.dll")
BANNED_DLL = re.compile(r"(?i)^(ws2_32|wsock32|winhttp|wininet|schannel|secur32|crypt32|bcrypt|ole32|shell32|user32|zlib|libzstd|libpcre|libgcc|libwinpthread|libssl|libcrypto|msys|cygwin)")


def macho_symbols(lib):
    """the global symbols that the 64-bit Mach-O objects of an archive define: GNU nm does not know them, and not
    every machine with clang has llvm-nm"""
    data, syms, at = read(lib), [], 8
    while data[:8] == b"!<arch>\n" and at + 60 <= len(data):
        name, size = data[at:at + 16], int(data[at + 48:at + 58])
        o = data[at + 60:at + 60 + size]
        at += 60 + size + (size & 1)
        if name.startswith(b"#1/"):  # BSD: the name comes before the object
            o = o[int(name[3:]):]
        if o[:4] != b"\xcf\xfa\xed\xfe":
            continue
        cmd = 32
        for _ in range(struct.unpack_from("<I", o, 16)[0]):
            kind, length = struct.unpack_from("<II", o, cmd)
            if kind == 2:  # LC_SYMTAB
                table, n, names = struct.unpack_from("<III", o, cmd + 8)
                for i in range(n):
                    strx, typ, _sect, _desc, value = struct.unpack_from("<IBBHQ", o, table + 16 * i)
                    if typ & 1 and not typ & 0xE0 and (typ & 0x0E or value):  # external, not for debuggers, defined or common
                        syms.append(o[names + strx:o.index(b"\0", names + strx)].decode())
            cmd += length
    return syms


def symbols(lib, what, least):
    syms = macho_symbols(lib)
    if not syms:
        rc, out, _ = run(tool("nm", "llvm-nm"), "-g", "--defined-only", lib)
        syms = re.findall(r"^[0-9a-fA-F]+ [TDRBCSVW] (\S+)$", out.replace(chr(13), ""), re.M)
    bad = [s for s in syms if not re.match(r"_?ash_[a-z0-9_]+$", s)]
    check(len(syms) >= least and not bad, "%s: library symbols outside ash_ (acuens/pack belongs in its own archive): %s of %d" % (what, bad[:10], len(syms)))
    check(not any(re.fullmatch(r"_?w?main", s) for s in syms), "%s: the library defines main" % what)
    return len(syms)


def macho_selftest():
    """macho_symbols() on an object made here byte by byte, so that no compiler is needed: a function, a loose constant
    in __TEXT,__const (class 'S'), a common one, and a local and an undefined one that do not count"""
    names, table = b"\0", b""
    for name, kind, sect, value in ((b"_ash_f", 0x0F, 1, 0), (b"_loose", 0x0F, 2, 8), (b"_ash_common", 0x01, 0, 16), (b"_local", 0x0E, 1, 4), (b"_memcpy", 0x01, 0, 0)):
        table += struct.pack("<IBBHQ", len(names), kind, sect, 0, value)
        names += name + b"\0"
    head = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 1, 1, 24, 0, 0)
    obj = head + struct.pack("<6I", 2, 24, 56, 5, 56 + len(table), len(names)) + table + names
    lib = b"!<arch>\n" + b"%-16s%-12d%-6d%-6d%-8s%-10d`\n" % (b"#1/8", 0, 0, 0, b"100644", len(obj) + 8) + b"ash_x.o\0" + obj + b"\n" * (len(obj) & 1)
    os.makedirs("build", exist_ok=True)
    fd, path = tempfile.mkstemp(suffix=".a", dir=os.path.abspath("build"))
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(lib)
        got = macho_symbols(path)
        return check(got == ["_ash_f", "_loose", "_ash_common"], "macho: the reader finds %s in an archive made for it" % got)
    finally:
        os.remove(path)


def macho_probe(clang, ar):
    """does macho_symbols() see a loose constant table (class 'S')? with a clang that makes one"""
    d = tempfile.mkdtemp(prefix="macho-probe-", dir=os.path.abspath("build"))
    try:
        src, obj, lib = (os.path.join(d, x) for x in ("probe.c", "probe.o", "libprobe.a"))
        with open(src, "w") as f:
            f.write("extern const int loose[2]; const int loose[2] = {7, 11}; int probe(int i) { return loose[i & 1]; }\n")
        ok = run(clang, "--target=arm64-apple-macos12.0", "-O2", "-c", "-o", obj, src)[0] == 0 and run(ar, "rcs", lib, obj)[0] == 0
        check(not ok or sorted(macho_symbols(lib)) == ["_loose", "_probe"], "macho: the probe's symbols are %s" % (macho_symbols(lib) if ok else ""))
        return ok
    finally:
        shutil.rmtree(d, ignore_errors=True)


def audit_macho(lib):
    macho_selftest()
    clang, ar = tool("clang"), tool("llvm-ar", "ar")
    seen = clang and ar and macho_probe(clang, ar)
    n = symbols(lib, "macho", 300)
    if not FAILS:
        print("audit macho: %s, compiled for arm64-apple-macos12.0: %d global symbols, all ash_, no main; a loose constant of class 'S' is seen by the same "
              "reader (an archive made byte by byte%s)" % (os.path.basename(lib), n, ", and one from clang" if seen else ""))


def audit_binaries(d, osname, cli_max, glibc_max):
    exe = os.path.join(d, "acuens-sh" + (".exe" if osname == "windows" else ""))
    lib = os.path.join(d, "libacuens_sh.a")
    if not check(os.path.isfile(exe), "binaries: %s missing" % exe):
        return
    size = os.path.getsize(exe)
    check(size <= cli_max, "binaries: %s is %d bytes, limit %d" % (exe, size, cli_max))
    note = ""
    if osname == "windows":
        od = tool("objdump", "llvm-objdump")
        rc, pe, _ = run(od, "-p", exe)
        dlls = re.findall(r"DLL Name: (\S+)", pe)
        bad = [x for x in dlls if not ALLOWED_DLL.fullmatch(x)]
        check(dlls and not bad, "binaries: imports %s (allowed: KERNEL32, ADVAPI32 and the UCRT)" % bad)
        check(not any(BANNED_DLL.search(x) for x in dlls), "binaries: a socket, HTTP, COM, shell, crypto, compression or runtime DLL in the import table")
        for flag in ("DYNAMIC_BASE", "HIGH_ENTROPY_VA", "NX_COMPAT"):
            check(flag in pe, "binaries: %s missing" % flag)
        ucrt = len([x for x in dlls if x.lower().startswith("api-ms-win-crt")])
        note = "imports %s and %d UCRT sets only, " \
               "DYNAMIC_BASE HIGH_ENTROPY_VA NX_COMPAT" % (" + ".join(sorted(x for x in dlls if not x.lower().startswith("api-ms"))), ucrt)
    elif osname == "linux":
        re_ = tool("readelf", "llvm-readelf")
        _, dyn, _ = run(re_, "-dW", exe)
        _, hdr, _ = run(re_, "-hW", exe)
        _, seg, _ = run(re_, "-lW", exe)
        _, syms, _ = run(re_, "--dyn-syms", "-W", exe)
        needed = re.findall(r"\(NEEDED\).*\[(.*)\]", dyn)
        check(needed == ["libc.so.6"], "binaries: NEEDED %s (allowed: libc.so.6)" % needed)
        check("DYN" in hdr and "PIE" in dyn, "binaries: not a PIE")
        check("GNU_RELRO" in seg and ("BIND_NOW" in dyn or "NOW" in dyn), "binaries: no full RELRO")
        stack = [ln for ln in seg.splitlines() if "GNU_STACK" in ln]
        check(stack and "RWE" not in stack[0], "binaries: executable stack")
        check(not re.search(r" (socket|connect|bind|listen|accept|getaddrinfo|gethostbyname|send|recv|dlopen)(@|\s|$)", syms),
              "binaries: socket or dlopen symbols imported")
        check(not re.search(r" (_?fork|vfork|clone|system|popen|execv\w*|execl\w*)(@|\s|$)", syms), "binaries: fork, exec, system or popen imported")
        vers = sorted({tuple(int(x) for x in v.split(".")) for v in re.findall(r"GLIBC_([0-9.]+)", syms)})
        newest = ".".join(str(x) for x in vers[-1]) if vers else "none"
        check(not vers or vers[-1] <= tuple(int(x) for x in glibc_max.split(".")), "binaries: needs GLIBC_%s" % newest)
        note = "NEEDED libc.so.6 only, PIE, full RELRO, NX stack, newest GLIBC_%s, no socket, dlopen, fork, exec or system import" % newest
    elif osname == "macos":
        rc, libs, _ = run("otool", "-L", exe)
        deps = [ln.strip().split()[0] for ln in libs.splitlines()[1:] if ln.strip()]
        check(deps and all(x == "/usr/lib/libSystem.B.dylib" for x in deps), "binaries: links %s (allowed: libSystem)" % deps)
        rc, cmds, _ = run("otool", "-l", exe)
        least = re.search(r"\bminos ([0-9.]+)|LC_VERSION_MIN_MACOSX(?:.*\n){1,3}?\s*version ([0-9.]+)", cmds)
        check(least and (least.group(1) or least.group(2)).split(".")[0] == "12", "binaries: the oldest macOS is not 12")
        check(run("codesign", "--verify", exe)[0] == 0, "binaries: no valid (ad-hoc) signature")
        note = "links %s only, macOS 12.0 or later, signed ad hoc" % ", ".join(deps)
    rc, out, _ = run(exe, "--selftest")
    m = re.search(r"selftest: (\d+) of (\d+) passed", out)
    check(rc == 0 and m and m.group(1) == m.group(2) and int(m.group(1)) >= 15, "binaries: --selftest failed:\n" + out)
    if os.path.isfile(lib):
        n = symbols(lib, "binaries", 300)
        rc, out, _ = run(tool("ar", "llvm-ar"), "t", lib)
        objs = [x.strip() for x in out.splitlines() if x.strip() and not x.startswith("__.SYMDEF")]  # Darwin's table of contents
        want = sorted("ash_%s.o" % x for x in UNITS)
        check(sorted(objs) == want, "binaries: objects %s in the library, want %s" % (objs, want))
        note += "; %s: %d objects, %d global symbols, all ash_, no main" % (os.path.basename(lib), len(objs), n)
    if not FAILS:
        print("audit binaries (%s): %s %d B (limit %d, %d to spare); %s; --selftest PASS" % (osname, os.path.basename(exe), size, cli_max,
                                                                                          cli_max - size, note))


# ---------------------------------------------------------------- source

UNITS = ("util", "vars", "parse", "arith", "glob", "expand", "eval", "pipe", "os", "api", "regex", "builtins_sh", "builtins_sys", "builtins_fs",
         "builtins_text", "builtins_pack", "find", "sed", "diff", "tool", "self", "rg", "jq", "awk", "tar", "edit", "start")
LAYOUT = ["LICENSE", "README.md", "README_CN.md", "CHANGELOG.md", "AGENTS.md", "build.sh", "deps.lock", ".github/workflows/ci.yml",
          ".github/workflows/release.yml", "docs/ARCHITECTURE.md", "skills/acuens-sh/SKILL.md", "include/acuens_sh.h",
          "src/ash_internal.h", "src/ash_dep.h", "src/ash_cli.c", "test/test_sh.c", "test/test_term.h", "test/embed_test.c", "test/fuzz_entry.c", "test/cli_test.py",
          "test/parity.py", "test/interop_parity.py", "test/audit.py", "test/invariants.json", "test/cases/shell.txt", "test/cases/tools.txt",
          "test/cases/expected.json"] + ["src/ash_%s.c" % x for x in UNITS]
POSIX = {"dirent.h", "errno.h", "fcntl.h", "grp.h", "limits.h", "poll.h", "pwd.h", "signal.h", "spawn.h", "sys/ioctl.h", "sys/stat.h", "sys/time.h", "sys/utsname.h",
         "sys/wait.h", "time.h", "unistd.h"}
ALLOWED = {
    "include/acuens_sh.h": {"stddef.h", "stdint.h"},
    "src/ash_internal.h": {"acuens_sh.h", "pthread.h", "setjmp.h", "stdarg.h", "string.h"},
    "src/ash_dep.h": {"stdlib.h"},
    "src/ash_util.c": {"ash_internal.h", "stdlib.h"},
    "src/ash_builtins_pack.c": {"ash_internal.h", "acuens_pack.h"},
    "src/ash_tar.c": {"ash_internal.h", "acuens_pack.h"},
    "src/ash_os.c": {"ash_internal.h", "stdio.h", "stdlib.h", "windows.h", "winioctl.h", "mach-o/dyld.h", "termios.h"} | POSIX,
    "src/ash_cli.c": {"ash_internal.h", "stdlib.h", "errno.h", "poll.h", "signal.h", "sys/ioctl.h", "termios.h", "unistd.h", "windows.h"},
    "test/test_sh.c": {"ash_internal.h", "../src/ash_cli.c", "test_term.h", "dirent.h", "fcntl.h", "stdio.h", "stdlib.h", "sys/stat.h", "unistd.h", "windows.h", "shellapi.h"},
    "test/embed_test.c": {"acuens_sh.h", "stdio.h", "string.h"},
    "test/fuzz_entry.c": {"ash_internal.h", "stdlib.h"},
}
LIBM = re.compile(r"#\s*include\s*<(?:math|tgmath|complex|fenv)\.h>")
CALLS = re.compile(r"(?<![\w.>])(?:sqrtf?|sinf?|cosf?|tanf?|expf?|exp2f?|logf?|log2f?|log10f?|powf?|floorf?|ceilf?|fabsf?|roundf?|lrintf?|fmodf?)\s*\(")
NETWORK = re.compile(r"#\s*include\s*[<\"](?:winsock2?\.h|ws2tcpip\.h|sys/socket\.h|netinet/|arpa/|netdb\.h|winhttp\.h|wininet\.h|objbase\.h|ole2\.h|"
                     r"regex\.h|pcre\w*\.h|glob\.h|fnmatch\.h|wordexp\.h|ftw\.h|curl/|zlib\.h|zstd\w*\.h|miniz|archive\w*\.h|blake3\w*\.h|xxhash\.h|lz4|openssl/|readline/|dlfcn\.h)", re.I)
# the shell starts other programs in one way per system, in ash_os.c: posix_spawn and CreateProcessW
NET_CALLS = re.compile(r"(?<![\w.>])(?:socket|connect|bind|listen|accept|getaddrinfo|gethostbyname|WSAStartup|InternetOpen\w*|WinHttpOpen|CoCreateInstance\w*|"
                       r"LoadLibrary\w*|dlopen|fork|vfork|_?w?system|_?w?popen|exec[lv]p?e?|_w?spawn\w*|WinExec|ShellExecute\w*|chdir|_w?chdir|setenv|putenv|SetCurrentDirectory\w*)\s*\(")
STARTS = re.compile(r"(?<![\w.>])(?:CreateProcess\w*|posix_spawnp?|GetProcAddress)\s*\(")
UTF8 = re.compile(r"test/cases/|test/cli_test\.py$|.*\.md$|\.git|LICENSE$")


# what acuens/pack does stays there: no second Deflate, Zstandard, CRC-32 or BLAKE3 here
OWN = re.compile(r"(?i)\b(?:static\b[^;{}()]*\b(?:inflate|deflate|huffman|blake3_\w*|fse_\w*)\w*\s*\()|0x0*edb88320|0x0*04c11db7|\b65521\b")


def invariants(root, h):
    """test/invariants.json says what the header and the sources say"""
    inv = json.loads(read(os.path.join(root, "test/invariants.json")).decode())
    src = read(os.path.join(root, "src/ash_parse.c")).decode() + read(os.path.join(root, "src/ash_util.c")).decode() + read(
        os.path.join(root, "src/ash_regex.c")).decode() + read(os.path.join(root, "src/ash_internal.h")).decode()

    def value(name):
        m = re.search(r"\b%s\s*=?\s*(\(?\(?(?:size_t|uint64_t|uint32_t)?\)?\s*[0-9][0-9a-fxu]*\)?(?:\s*<<\s*[0-9]+)?)" % name, h + src)
        if not m:
            return None
        v = re.sub(r"size_t|uint64_t|uint32_t|[()\s]", "", m.group(1)).split("<<")
        return int(v[0].rstrip("u"), 0) << int(v[1] if len(v) > 1 else 0)

    want = {"max_call_depth": "ASH_MAX_CALL_DEPTH", "max_parse_depth": "ASH_MAX_PARSE_DEPTH", "max_tree_depth": "ASH_MAX_TREE_DEPTH",
            "max_expand_bytes": "ASH_MAX_EXPAND_BYTES", "max_pipe_bytes": "ASH_MAX_PIPE_BYTES", "max_regex_backtrack_steps": "ash_i_re_max_steps",
            "max_exec_output_bytes": "ASH_EXEC_OUTPUT_MOST"}
    check(inv.get("schema") == "acuens-invariants/1" and inv.get("library") == "acuens-sh" and inv.get("version") == "1.1.1", "source: invariants.json: head")
    for k, name in want.items():
        check(inv.get(k) == value(name), "source: invariants.json: %s is %r, the sources say %r" % (k, inv.get(k), value(name)))
    check(read(os.path.join(root, "test/invariants.json")).count(b"\n") <= 80, "source: invariants.json has more than 80 lines")
    return len(want) + 2


def audit_source(root):
    files = tracked(root)
    n = 0
    for f in LAYOUT:
        n += 1
        check(f in files or os.path.isfile(os.path.join(root, f)), "source: %s missing" % f)
    for f in files:
        b = read(os.path.join(root, f))
        n += 1
        if not re.search(r"\.(c|h|py|sh|md|yml|txt|json|lock)$|^LICENSE$|^\.git", f):
            continue
        check(b"\r\n" not in b, "source: %s has CRLF line endings" % f)
        if not UTF8.match(f):
            check(all(c < 128 for c in b), "source: %s has non-ASCII bytes" % f)
        else:
            try:
                b.decode("utf-8")
            except UnicodeDecodeError:
                check(False, "source: %s is not UTF-8" % f)
    for f in [x for x in files if x.endswith((".c", ".h"))]:
        text = read(os.path.join(root, f)).decode("utf-8")
        code = code_only(text)
        inc = re.findall(r"^\s*#\s*include\s*[<\"]([^>\"]+)[>\"]", text, re.M)
        allow = ALLOWED.get(f, {"ash_internal.h"})
        n += 7
        check(not [i for i in inc if i not in allow], "source: %s includes %s" % (f, [i for i in inc if i not in allow]))
        check(not LIBM.search(text) and not CALLS.search(code), "source: %s uses libm" % f)
        check(not NETWORK.search(text) and not (f != "test/test_sh.c" and NET_CALLS.search(code)), "source: %s uses the network, another library, fork, system(), or changes the state of the process" % f)
        check(f in ("src/ash_os.c", "test/test_sh.c") or not STARTS.search(code), "source: %s starts programs (only ash_os.c may)" % f)
        check(not (f.startswith("src/") and OWN.search(code)), "source: %s does what acuens/pack is there for" % f)
        check("_GNU_SOURCE" not in code and "__int128" not in code, "source: %s defines _GNU_SOURCE or uses __int128" % f)
        check(not (f.startswith("src/") and f not in ("src/ash_os.c", "src/ash_cli.c", "src/ash_util.c") and re.search(r"(?<![\w.>])(?:f?printf|fopen|malloc|calloc|realloc|free|time|getenv|qsort)\s*\(", code)),
              "source: %s calls the C library directly (only ash_os.c, ash_util.c and the CLI may)" % f)
    h = read(os.path.join(root, "include/acuens_sh.h")).decode()
    check('#define ASH_VERSION "1.1.1"' in h and '#define ASH_SCHEMA "acuens-sh/1"' in h and 'extern "C"' in h, "source: version, schema, extern C")
    for fn in ("ash_version", "ash_strerror", "ash_opts_init", "ash_open", "ash_close", "ash_eval", "ash_eval_file", "ash_set_args", "ash_set_var", "ash_get_var",
               "ash_last_status", "ash_exited", "ash_finish", "ash_cancel", "ash_set_io", "ash_io_memory", "ash_mem_free", "ash_register_builtin",
               "ash_call_read", "ash_call_write", "ash_call_error", "ash_call_shell", "ash_selftest"):
        n += 1
        check(re.search(r"\b%s\(" % fn, h), "source: acuens_sh.h lacks %s" % fn)
    n += invariants(root, h)
    sh = read(os.path.join(root, "build.sh")).decode()
    for pat, what in ((r"declare -A", "associative arrays"), (r"\$\{\w+,,\}|\$\{\w+\^\^\}", "case conversion"), (r"\bmapfile\b|\breadarray\b", "mapfile"),
                      (r"\|&|&>>", "|& or &>>"), (r"(?<![\w-])-lm\b", "-lm"), (r"/home/|(?<![A-Za-z])[A-Za-z]:[\\/]", "a machine path"), (r"\bcoproc\b", "coproc")):
        n += 1
        check(not re.search(pat, sh), "source: build.sh uses %s (Bash 3.2 / hygiene)" % what)
    check(sh.startswith("#!/usr/bin/env bash") and "set -euo pipefail" in sh, "source: build.sh header")
    check("-std=c99 -O2 -Wall -Wextra -Wpedantic -Wc++-compat -Werror -ffp-contract=off" in sh and "-march=native" not in sh, "source: build.sh warning flags")
    check("-fsanitize=undefined -fsanitize-trap=all" in sh and "-fsanitize=address,undefined" in sh and "detect_leaks=1:abort_on_error=1" in sh and
          "-fsanitize=thread" in sh and "aarch64-w64-mingw32" in sh and "arm64-apple-macos" in sh and "#include <windows.h>" in sh and "-DASH_NO_PACK" in sh,
          "source: build.sh sanitizers, the build without acuens/pack and ARM64 checks")
    used = "".join(code_only(read(os.path.join(root, f)).decode("utf-8")) for f in files if re.fullmatch(r"src/ash_\w+\.[ch]", f))
    lent = sorted(set(re.findall(r"\bapack_\w+(?=\()", used)))
    check({"apack_crc32", "apack_blake3_init"} <= set(lent), "source: acuens/pack is hardly used: %s" % lent)
    check(not re.search(r"\bapk_\w+\(", re.sub(r"\bapk_alloc_\w+", "", used)), "source: a private function of acuens/pack is called")
    codes = dict(re.findall(r"\b(ASH_[A-Z_]+) = (-?[0-9]+)", h))
    for name, v in (("OK", 0), ("ERR", -1), ("ERR_ARG", -2), ("ERR_NOMEM", -3), ("ERR_LIMIT", -4), ("ERR_CANCELLED", -5), ("ERR_IO", -6)):
        n += 1
        check(codes.get("ASH_" + name) == str(v), "source: ASH_%s is not %d" % (name, v))
    check(not os.path.exists(os.path.join(root, "third_party")), "source: third_party/ exists")
    names = [f[:-4] + ": " + re.sub(r" \[[^\]]*\]$", "", ln[4:]) for f in sorted(os.listdir(os.path.join(root, "test/cases"))) if f.endswith(".txt")
             for ln in read(os.path.join(root, "test/cases", f)).decode().splitlines() if ln.startswith("### ") and not re.search(r"\[.*\blive\b.*\]$", ln)]
    known = json.loads(read(os.path.join(root, "test/cases/expected.json")).decode())["cases"]
    check(len(names) >= 150 and sorted(names) == sorted(known), "source: test/cases and expected.json differ: %s" % sorted(set(names) ^ set(known))[:5])
    rc, out, _ = run("git", "-C", root, "ls-files", "-s", "--", "build.sh", "*.py")
    if rc == 0 and out.strip():
        for line in out.splitlines():
            mode, path = line.split()[0], line.split("\t", 1)[1]
            n += 1
            first = read(os.path.join(root, path))[:2]
            check(mode == "100755" or first != b"#!", "source: %s starts with #! but is mode %s in git (git update-index --chmod=+x)" % (path, mode))
    skill = read(os.path.join(root, "skills/acuens-sh/SKILL.md")).decode()
    check(80 <= skill.count("\n") <= 130, "source: SKILL.md has %d lines (80 to 130)" % skill.count("\n"))
    log = read(os.path.join(root, "CHANGELOG.md")).decode()
    check(re.search(r"^## v1\.1\.1\b", log, re.M), "source: CHANGELOG.md lacks ## v1.1.1")
    if not FAILS:
        print("audit source: layout of %d files; headers on the allow-list (the public header: stddef.h and stdint.h); no math.h, libm call or -lm; no fork, "
              "exec, system(), network, dlopen or change of the process's directory or environment; programs started by ash_os.c only; no third_party/; "
              "Deflate, Zstandard, CRC-32 and BLAKE3 only by the public functions of acuens/pack; the public API, its error codes and limits complete and "
              "as test/invariants.json says; %d scripts with their expected output; Bash 3.2-safe build.sh, scripts executable in git; LF everywhere (%d checks)" % (
                  len(LAYOUT), len(names), n))


# ---------------------------------------------------------------- deps.lock

LOCK = {"repo": "acuens/pack", "version": "1.0.0", "tag": "v1.0.0", "commit": "286da3530c886a8f06838ea5dcfea63d289cc6a0",
        "url": "https://github.com/acuens/pack/releases/download/v1.0.0/acuens-pack-v1.0.0-source.tar.gz",
        "tarball_sha256": "f3772c4f066b89d1e1ef0f9e6a3ffbd2dbce04d54d67ea3573d857bdbedab6e7"}
FILES = ["LICENSE", "include/acuens_pack.h", "src/apk_internal.h", "src/apk_util.c", "src/apk_hash.c", "src/apk_deflate.c", "src/apk_zstd.c"]


def audit_deps(root):
    kv, files = {}, {}
    for line in read(os.path.join(root, "deps.lock")).decode().splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        parts = line.split()
        if parts[0] == "file":
            if check(len(parts) == 3 and re.fullmatch(r"[0-9a-f]{64}", parts[1]) and parts[2] not in files, "deps: a bad file line: %s" % line):
                files[parts[2]] = parts[1]
        else:
            check(parts[0] not in kv, "deps: %s twice" % parts[0])
            kv[parts[0]] = " ".join(parts[1:])
    for k, v in LOCK.items():
        check(kv.get(k) == v, "deps: %s is %r, want %r" % (k, kv.get(k), v))
    check(sorted(files) == sorted(FILES), "deps: the locked files: %s" % sorted(set(files) ^ set(FILES)))
    cache = os.path.join(root, "build", "_deps", "acuens-pack-v1.0.0")
    ok = 0
    if os.path.isdir(cache):
        for f, sha in files.items():
            p = os.path.join(cache, f)
            if check(os.path.isfile(p), "deps: %s missing from the cache" % f):
                ok += check(hashlib.sha256(read(p)).hexdigest() == sha, "deps: %s in the cache does not match deps.lock" % f)
    if not FAILS:
        print("audit deps: deps.lock pins acuens/pack %s (%s, commit %s, tarball SHA-256 %s) and its %d files; the cache %s" % (
            kv["version"], kv["tag"], kv["commit"], kv["tarball_sha256"], len(files),
            "matches every one" if ok == len(files) else "is not there (./build.sh deps)"))


# ---------------------------------------------------------------- workflows

PINS = {"actions/checkout": "3d3c42e5aac5ba805825da76410c181273ba90b1", "actions/upload-artifact": "cf430e030ddbb5b0abf93d22962f4752f3646cd9",
        "actions/download-artifact": "9000827ccba6bdab643e8b6fd33ac0654aef8333",
        "actions/attest-build-provenance": "4d101475d8b20a2381f78447822ac1eab6504dd8"}


def yaml_lines_ok(text, name):
    ok = True
    stack_block = None
    for i, line in enumerate(text.split("\n"), 1):
        if "\t" in line:
            ok = check(False, "workflows: %s:%d has a tab" % (name, i))
        s = line.strip()
        ind = len(line) - len(line.lstrip(" "))
        if stack_block is not None:
            if s and ind <= stack_block:
                stack_block = None
            else:
                continue
        if not s or s.startswith("#"):
            continue
        if ind % 2:
            ok = check(False, "workflows: %s:%d odd indentation" % (name, i))
        m = re.match(r"^(?:- )?([A-Za-z0-9_.-]+|'[^']*'|\"[^\"]*\"):(?:\s+(.*))?$", s)
        if m and m.group(2):
            v = re.sub(r"\s+#.*$", "", m.group(2))
            if v in ("|", ">", "|-", ">-"):
                stack_block = ind
            elif not (v[0] in "'\"[{" or re.match(r"^\$\{\{.*\}\}$", v)) and ": " in v:
                ok = check(False, "workflows: %s:%d an unquoted value with ': '" % (name, i))
    return ok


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
        check("ubuntu-24.04" in t and "windows-latest" in t, "workflows: %s runners" % name)
        mac = re.search(r"^  macos:\n((?:    .*\n|\n)+)", t, re.M)
        check(mac and all("\n    %s\n" % x in "\n" + mac.group(1) for x in ("if: ${{ inputs.macos }}", "runs-on: macos-26", "continue-on-error: true"))
              and len(re.findall(r"^[^#\n]*(?:os|runs-on): .*macos-", t, re.M)) == 1, "workflows: %s: macOS is a job of its own that runs when asked for and stops nothing" % name)
        check(re.search(r"^      macos:\n        description: .*\n        type: boolean\n        default: false\n", t, re.M), "workflows: %s: macos is not off by default" % name)
        check("retention-days: 1" in t and "persist-credentials: false" in t, "workflows: %s artifact retention / credentials" % name)
        check(not re.search(r"(?i)pwsh|powershell|\.ps1\b|shell: cmd", t), "workflows: %s uses PowerShell or cmd" % name)
        check(re.search(r"^defaults:\n  run:\n    shell: bash$", t, re.M) or len(re.findall(r"^\s+(?:- )?run:", t, re.M)) == len(re.findall(r"^\s+shell: bash$", t, re.M)),
              "workflows: %s has a step without shell: bash" % name)
        check(re.search(r"^permissions:(?: \{\}|\n  contents: read)$", t, re.M), "workflows: %s must start with read-only permissions or none" % name)
    check("./build.sh deps" in ci, "workflows: ci.yml does not resolve deps.lock first")
    check("all_platforms" in ci and "CC: clang" in ci, "workflows: ci (Clang, all_platforms)")
    guard = "if: ${{ !inputs.dry_run && !github.event.repository.private }}"
    check(re.search(re.escape(guard) + r"\n\s+uses: actions/attest-build-provenance@", rel), "workflows: the attestation step lacks its guard: " + guard)
    check("\n    needs: [tag, build, macos]\n" in rel and "\n    if: ${{ !cancelled() && needs.tag.result == 'success' && needs.build.result == 'success' }}\n" in rel,
          "workflows: publish waits for tag, build and macos, and needs the first two")
    for needle in ("Extract release highlights", "### What's changed", "### Highlights", "**Full Changelog**", "release-changelog",
                   "SHA256SUMS.txt", "acuens-release.json", "attest-build-provenance", "dry_run", "ASH_VERSION", "./build.sh deps",
                   "git archive", "gh release create"):
        check(needle in rel, "workflows: release.yml lacks %r" % needle)
    try:
        import yaml  # noqa: F401  (only where installed)
        for name, t in (("ci.yml", ci), ("release.yml", rel)):
            yaml.safe_load(t)
        parsed = "PyYAML parses both"
    except ImportError:
        parsed = "PyYAML not installed: line checks only"
    if not FAILS:
        print("audit workflows: ci.yml and release.yml start by hand only, actions pinned to the agreed commits, ubuntu-24.04 / "
              "windows-latest, macos-26 only when asked for and never blocking, every step in bash, read-only by default, artifacts kept 1 day; release notes standard (CHANGELOG section, git log fallback, Full "
              "Changelog), SHA256SUMS.txt, acuens-release.json, SLSA attestation for public repositories; %s" % parsed)


# ---------------------------------------------------------------- privacy

PRIV = [("a Windows user directory", re.compile(rb"(?i)\b[a-z]:[/\\]+(?:users|home)[/\\]+[a-z0-9._-]+")),
        ("an MSYS drive path to a user directory", re.compile(rb"(?i)/[a-z]/(?:users|home)/[a-z0-9._-]+")),
        ("a Unix home directory", re.compile(rb"/(?:home|Users)/[a-z][a-z0-9._-]+/")),
        ("a GitHub token", re.compile(rb"github_pat_[A-Za-z0-9_]{20,}|\bgh[pousr]_[A-Za-z0-9]{30,}")),
        ("a private key", re.compile(rb"-----BEGIN [A-Z ]*PRIV" + rb"ATE KEY-----")),
        ("an API key", re.compile(rb"\bsk-[A-Za-z0-9]{32,}|\bAKIA[0-9A-Z]{16}\b"))]
EMAIL = re.compile(rb"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}")
EMAIL_OK = re.compile(rb"[0-9]+\+[a-z0-9-]+@users\.noreply\.github\.com|noreply@github\.com")
IDENTITY = "Acuens <367625276+acuens@users.noreply.github.com>"


def leaks(data):
    out = [what for what, rx in PRIV if rx.search(data)]
    out += ["an e-mail address %s" % m.group(0).decode("utf-8", "replace") for m in EMAIL.finditer(data) if not EMAIL_OK.fullmatch(m.group(0))]
    return out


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
        if not any_author:
            for w in set(who.split("\n")) - {""}:
                check(w == IDENTITY, "privacy: commit identity %s (want %s)" % (w, IDENTITY))
        rc, rem, _ = run("git", "-C", root, "remote", "-v")
        for name, url in sorted({tuple(ln.split()[:2]) for ln in rem.splitlines() if len(ln.split()) >= 2}):
            why = remote_problem(url, any_author)
            remotes.append(name if why else "%s %s" % (name, url))
            check(why is None, "privacy: remote %s: %s" % (name, why))  # the URL itself is never printed
    if not FAILS:
        print("audit privacy: %d tracked files and %d git objects without personal paths, tokens, keys, or e-mail addresses other "
              "than GitHub noreply; %s; remotes: %s" % (nfiles, nobj, "any author accepted" if any_author else
                                                                                   "every commit by " + IDENTITY, ", ".join(remotes) or "none"))


OFFICIAL = re.compile(r"https://github\.com/acuens/sh(?:\.git)?/?")
CLEAN_URL = re.compile(r"(https://|ssh://git@|git@)[A-Za-z0-9.-]+(?::[0-9]+)?[:/][A-Za-z0-9._~/-]*")


def remote_problem(url, any_author):
    """None for a remote that may stay, else what is wrong with it"""
    if OFFICIAL.fullmatch(url):
        return None
    if not any_author:
        return "only https://github.com/acuens/sh before the first push (AUDIT_IDENTITY=0 for other clones)"
    m = CLEAN_URL.fullmatch(url)
    if not m:
        return "not a plain https:// or git@ URL (credentials, a query, a local path?)"
    found = leaks(url[len(m.group(1)):].encode("utf-8"))
    return found[0] if found else None


def remote_selftest():
    """the privacy audit on a throwaway repository with clean and with leaking remotes: exit codes as expected"""
    if not tool("git"):
        print("audit privacy remotes: self-test skipped (no git)")
        return
    token, at, gh, users, home = "ghp_" + "Z" * 36, "@", "github.com/acuens/sh", "/Us" + "ers/someone/", "/ho" + "me/someone/"
    cases = [(None, False, 0), ("https://%s.git" % gh, False, 0), ("https://%s.git" % gh, True, 0), ("https://" + gh, True, 0),
             ("https://github.com/someone/fork.git", True, 0), ("git" + at + "github.com:acuens/sh.git", True, 0),
             ("https://github.com/someone/fork.git", False, 1), ("https://x-access-token:" + token + at + gh, True, 1),
             ("https://" + token + at + gh, True, 1), ("https://user:secret" + at + gh, True, 1),
             ("https://%s.git?access_token=%s" % (gh, token), True, 1), ("C:" + users + "sh", True, 1),
             (home + "sh.git", True, 1), ("file:///srv/git/sh.git", True, 1), ("../sh", True, 1),
             ("https://github.com/someone" + at + "example.com/sh", True, 1)]
    base = os.path.abspath("build")
    os.makedirs(base, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="remote-audit-", dir=base)
    name, mail = IDENTITY[:-1].split(" <")
    env = dict(os.environ, GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1", GIT_AUTHOR_NAME=name, GIT_AUTHOR_EMAIL=mail,
               GIT_COMMITTER_NAME=name, GIT_COMMITTER_EMAIL=mail)
    bad = 0
    try:
        with open(os.path.join(tmp, "README"), "w") as f:
            f.write("remote audit fixture" + chr(10))
        for cmd in (["init", "-q"], ["add", "README"], ["commit", "-q", "-m", "fixture"]):
            subprocess.run(["git", "-C", tmp] + cmd, env=env, check=True, capture_output=True)
        for url, aa, want in cases:
            subprocess.run(["git", "-C", tmp, "remote", "remove", "origin"], env=env, capture_output=True)
            if url:
                subprocess.run(["git", "-C", tmp, "remote", "add", "origin", url], env=env, check=True, capture_output=True)
            p = subprocess.run([sys.executable, "-I", os.path.abspath(__file__), "--privacy", tmp, "--no-selftest"] +
                               (["--any-author"] if aa else []), env=env, capture_output=True)
            got = 0 if p.returncode == 0 else 1
            leaked = token.encode() in p.stdout + p.stderr
            if got != want or leaked:
                bad += 1
                check(False, "privacy self-test: remote case %d (%s) exit %d, want %d%s" % (
                    cases.index((url, aa, want)) + 1, "--any-author" if aa else "default", got, want, ", token printed" if leaked else ""))
    finally:
        def unlock(fn, path, _):
            os.chmod(path, 0o700)
            fn(path)
        shutil.rmtree(tmp, onerror=unlock)
    if not bad:
        print("audit privacy remotes: %d cases on a scratch repository: no remote and https://github.com/acuens/sh(.git) pass, "
              "with --any-author clean https:// and git@ remotes pass; tokens, passwords, queries, local paths and e-mail "
              "addresses fail (exit 1, the URL never printed)" % len(cases))


def main(argv):
    a = argv[1:]
    if not a:
        print(__doc__)
        return 2
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="backslashreplace")
    i = 0
    any_author = "--any-author" in a
    while i < len(a):
        if a[i] == "--binaries":
            osname = a[a.index("--os") + 1]
            cli_max = int(a[a.index("--cli-max") + 1])
            gmax = a[a.index("--glibc-max") + 1] if "--glibc-max" in a else "2.34"
            audit_binaries(a[i + 1], osname, cli_max, gmax)
            i += 2
        elif a[i] == "--macho":
            audit_macho(a[i + 1])
            i += 2
        elif a[i] == "--source":
            audit_source(a[i + 1])
            i += 2
        elif a[i] == "--deps":
            audit_deps(a[i + 1])
            i += 2
        elif a[i] == "--workflows":
            audit_workflows(a[i + 1])
            i += 2
        elif a[i] == "--privacy":
            audit_privacy(a[i + 1], any_author)
            if "--no-selftest" not in a:
                remote_selftest()
            i += 2
        else:
            i += 1
    if FAILS:
        print("audit: %d failures" % len(FAILS))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
