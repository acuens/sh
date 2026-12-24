# Acuens / sh

[中文](README_CN.md)

A POSIX shell with the everyday Bash additions and nearly seventy tools built in: `find`, `grep`, `sed`, `awk`,
`sort`, `cp`, `rm`, `diff`, `xargs`, `tar`, `unzip`, `gzip`, `zstd`, `sha256sum` and the rest that build scripts use, and
`rg` and `jq` as well. Pure C99 from scratch, no third-party library, no libm. One file of about 400 KB (`acuens-sh`), and
the same thing as a static library (`libacuens_sh.a`) with one header. The scripts you have run on Linux, macOS and
Windows without MSYS2, Cygwin, BusyBox or WSL; and in a terminal it suggests, colors and completes what you type,
without a configuration.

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
  aliases, `globstar`, `PIPESTATUS`, `trap` on EXIT, ERR, INT, TERM. Not there: associative arrays, extglob,
  `mapfile`, coprocesses, `select`.
* **The tools** say what those of GNU say, byte for byte, error messages included: 392 scripts are compared
  with Bash, dash, coreutils, grep, sed, awk, tar, findutils and diffutils of Debian 13, with gawk, ripgrep and jq (of `awk`,
  `jq` and `rg` what they print; when they fail the wording may be shorter).
* **In a terminal**: suggestions from the history, colors that tell a command from a typing error, a menu for Tab, search
  with ^R, a prompt with the branch and the last status, `z` to go where you often go. See below.
* **For agents and programs**: `--exec-json` runs a command and says what came of it as one line of JSON, with limits on output and time.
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
`SHA256SUMS.txt`, and run it. Nothing to install: Windows needs KERNEL32, ADVAPI32 and the UCRT, Linux glibc 2.34 or
newer. On macOS (12 or newer, Apple silicon), where a release has no file for it, `./build.sh build` makes it.

## Use

```sh
acuens-sh build.sh --release          # a script and its arguments
acuens-sh -c 'grep -rn TODO src | sort | head'
acuens-sh < script.sh
acuens-sh                             # commands from the terminal
acuens-sh --exec-json --timeout=5000 -c 'make -s' # {"schema":"acuens-sh-exec/1","exit_code":0,...}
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

## In a terminal

Everything below is there from the first start, on Windows Terminal and the old console as elsewhere; `NO_COLOR=1` takes the
colors away, `TERM=dumb` all of it.

| Key | |
| --- | --- |
| Right, End, ^E | takes the suggestion in gray; Alt+F, Ctrl+Right only its next word |
| Up, Down | the history: lines that begin like what is typed; ^R searches in all of it |
| Tab | completes commands, files, variables; twice, or where there are several, a menu for Tab and the arrows |
| ^A ^E ^B ^F, Alt+B Alt+F | begin, end, a character, a word |
| ^U ^K ^W, Alt+D, ^Y | deletes to the begin, the end, a word back, a word on; brings it back |
| ^L, ^C, ^D | clears the screen; leaves the line; ends the shell on an empty one |

`..`, `src/` or any other directory alone goes there; `z part` goes to the one you use most whose name has that part. A
line that begins with a space is not kept. The history is in `$XDG_DATA_HOME/acuens/history` where that is set, else in `~/.ash_history`
(`HISTFILE`, `HISTSIZE`). `PS1`, `PS2`
and `RPROMPT` know `\u \h \w \W \$ \t \g` (the branch) `\e \[ \]` and whatever `$(...)` says.

**Start-up files**: with `-l`, and on Windows whenever it is started without arguments, `ROOT/etc/profile` and `~/.profile`; then,
in a terminal or with `-i`, `~/.ashrc`, `$XDG_CONFIG_HOME/acuens/shrc` and `$ENV`. A script, `-c` or a pipe reads none.

**A portable root**: the program in `ROOT/bin/` next to `ROOT/etc/profile` or `ROOT/opt/mingw64/bin` takes `ROOT` for its home: `HOME` is
`ROOT/home/$USER` (`ACUENS_HOME_MODE=host`: that of the system, which `HOST_HOME` always names), the folders of XDG and `TMPDIR` are
in it, and on Windows `PATH` begins anew without what MSYS2 left (`ACUENS_KEEP_ENV=1` keeps it).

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
file; `./build.sh` builds, tests, benchmarks and audits. The tests: the API, limits and hostile input, each of more than 9,000
allocations failing in turn, ASan, UBSan, LSan and TSan, thousands of arguments there and back through other programs,
GCC against Clang, the scripts named above, gzip, zstd and hashes against other implementations, coverage-guided
fuzzing (`./build.sh fuzz DRIVER.c`). The audit: size, imports, symbols, sources, the dependency, workflows, privacy,
ARM64. GCC or Clang on Linux, macOS or Windows (MinGW-w64). MIT License.
