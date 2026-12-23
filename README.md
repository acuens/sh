# Acuens / sh

[中文](README_CN.md)

A POSIX shell with the everyday Bash additions and nearly sixty tools built in: `find`, `grep`, `sed`,
`sort`, `cp`, `rm`, `diff`, `xargs`, `sha256sum`, `gzip`, `zstd` and the rest that build scripts use. Pure
C99 from scratch, no third-party library, no libm. One file of about 260 KB (`acuens-sh`), and the same thing as a
static library (`libacuens_sh.a`) with one header. The scripts you have run on Linux, macOS and Windows
without MSYS2, Cygwin, BusyBox or WSL.

It never calls `fork()`. A pipeline of built-in tools runs inside the process, each stage on a thread, with rings of
memory between them; a subshell or `$(...)` is a second context that shares everything until one side changes
it. On Windows, where starting a process takes milliseconds, that is the difference between a script that
crawls and one that does not:

| `find . -name '*.c' \| grep -v test \| sort \| wc -l`, 1,000 files, Windows 11 | median |
| --- | ---: |
| MSYS2 Bash 5.3 with GNU tools, one run, start included | about 100 ms |
| `acuens-sh`, one run, start included | about 10 ms |
| the same line again inside a running script | about 1.1 ms |

* **The language**: all of the POSIX shell, and `[[ ]]` with `=~`, `(( ))`, arrays, `local`, `${x//a/b}`,
  `${x:1:2}`, `${x^^}`, `$'...'`, `<<<`, `<( )`, `{a,b}`, `{1..9}`, `set -euo pipefail`, `shopt -s nullglob`,
  `PIPESTATUS`, `trap` on EXIT, ERR, INT, TERM. Not there: `awk`, associative arrays, aliases, extglob,
  `mapfile`, coprocesses, `select`.
* **The tools** say what those of GNU say, byte for byte, error messages included: 256 scripts are compared
  with Bash, dash, coreutils, grep, sed, findutils and diffutils of Debian 13.
* **Windows as it is**: UTF-8 names, paths of any length, `C:/x`, `C:\x` and `/c/x` alike; arguments with spaces,
  quotes, `\`, `%PATH%` and `&` arrive as they were written, batch files included; a script that is stopped takes
  the programs it started, and theirs, with it.
* **Regular expressions that cannot hang**: `(a+)+b` against fifty `a` takes microseconds. The time is at most the
  length of the pattern times that of the text.
* **For untrusted scripts**: `--restricted` (built-in tools that only read, programs only from a list),
  `--max-steps`, limits on depth, expansion, pipes and trees of directories; links that lead back to where they are
  end a walk; in the library also a sandbox without any file or
  program, and `ash_cancel` from another thread.
* **Hashes and compression** (gzip, Zstandard, BLAKE3, CRC-32) come from [acuens/pack](https://github.com/acuens/pack),
  the only dependency, pinned file by file in `deps.lock`; `-DASH_NO_PACK` leaves it out.

## Install

Take the file for your system from the [releases](https://github.com/acuens/sh/releases), check it against
`SHA256SUMS.txt`, and run it. Nothing to install: Windows needs KERNEL32 and the UCRT, Linux glibc 2.34 or
newer, macOS 12 or newer on Apple silicon.

## Use

```sh
acuens-sh build.sh --release          # a script and its arguments
acuens-sh -c 'grep -rn TODO src | sort | head'
acuens-sh < script.sh
acuens-sh                             # commands from the terminal, with history
acuens-sh --restricted --allow=git --max-steps=100000 -c 'git log --oneline | wc -l'
acuens-sh -c 'help grep'              # what is built in, and its options
acuens-sh --selftest
acuens-sh --bench
```

The exit status is the script's; 2 for a syntax error or a bad option, 126 and 127 as in every shell, 124 when
`--max-steps` was used up. A command that is not built in is looked for in `PATH`; for the
system's own version of one that is, give its path: `"$(type -P grep)"`. Where it differs from Bash and GNU, and how to use it from
a program or an agent: [`skills/acuens-sh/SKILL.md`](skills/acuens-sh/SKILL.md). The inside:
[`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md).

## In C

```c
#include "acuens_sh.h"

ash_shell *sh;
ash_io io;
ash_mem m = {0};
if (!ash_open(&sh, NULL)) {
    ash_io_memory(&io, &m); /* both outputs into memory; or your own functions */
    ash_set_io(sh, &io);
    ash_set_var(sh, "dir", "src", 0);
    if (ash_eval(sh, "find \"$dir\" -name '*.c' | sort | head -n 3", ASH_NTS) == 0) puts(m.out);
    ash_mem_free(&m);
    ash_close(sh);
}
```

Any number of shells side by side, no global state; the directory and the environment of the process are never
touched. `ash_register_builtin` adds commands of your own, which work in pipelines like the others. Link
`libacuens_sh.a`, then `libacuens_pack.a` (and `-pthread` on Linux).

## Build and check

`./build.sh deps` fetches acuens/pack by `deps.lock` (or takes the folder in `ACUENS_PACK_DIR`) and checks every
file; `./build.sh` builds, tests, benchmarks and audits. The tests: the API, limits and hostile input, each of 2,500
allocations failing in turn, ASan, UBSan, LSan and TSan, thousands of arguments there and back through other programs,
GCC against Clang, the scripts named above, gzip, zstd and hashes against other implementations, coverage-guided
fuzzing (`./build.sh fuzz DRIVER.c`). The audit: size, imports, symbols, sources, the dependency, workflows, privacy,
ARM64. GCC or Clang on Linux, macOS or Windows (MinGW-w64). MIT License.
