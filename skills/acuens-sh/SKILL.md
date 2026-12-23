---
name: acuens-sh
description: Run POSIX / Bash scripts and pipelines of ls, find, grep, sed, sort, xargs, diff, sha256sum, gzip, zstd and similar tools on Windows, Linux and macOS with the single-file shell acuens-sh, without MSYS2, WSL or fork; also restricted (read-only) and step-limited execution of untrusted commands, and embedding the shell as a C library. Use to run shell scripts on Windows, to search and process files with one-line commands, to check what a script does safely, or to give a program a shell of its own.
---

# acuens-sh

One program, nothing to install, no configuration. Scripts written for `sh` and most of those written for
Bash run as they are; the usual tools are built in and behave as those of GNU.

## Commands

```sh
acuens-sh -c 'COMMANDS' [NAME [ARG]...]
acuens-sh [OPTIONS] script.sh [ARG]...
acuens-sh [OPTIONS] < script.sh
acuens-sh --selftest | --bench [--json] | --version | --help
acuens-sh -c help                     # every built-in command; `help grep` for one
# OPTIONS: -e -u -x -f -C -n -o pipefail  --restricted  --allow=NAME[,NAME]...  --max-steps=N
```

Built in: `basename blake3sum cat chmod cmp cp crc32 cut date diff dirname du echo env expr find grep gunzip gzip head ln
ls mkdir mktemp mv nproc printf pwd readlink realpath rm rmdir sed seq sha256sum sleep sort stat tail tee test
timeout touch tr uname uniq unzstd wc which xargs yes zcat zstd zstdcat` and the shell's own (`set trap read
export local declare shopt getopts jobs kill wait ...`).

## Rules that save a second try

- **Exit codes**: the script's own; 2 a syntax error or bad option; 126 not allowed or not executable; 127 not
  found; 124 `--max-steps` used up (or `timeout`); 128 + N ended by signal N. `grep` and `diff`: 1 is an answer, 2 an error.
- **No `awk`, `perl`, `tar`, `curl`, `git` inside**: they are looked for in `PATH` like any program. For columns use
  `cut`, `read -r a b c`, `sed -E`, or `xargs`.
- **On Windows quote for the shell that calls**: from cmd or a program pass one argument after `-c`, or write a
  script file. Paths may be `C:/x`, `/c/x` or, in quotes, `C:\x`. Output has LF.
- **`find`, `ls -R`, `grep -r` go through names in order**, so output is the same every time.
- **`sed -i` needs no suffix** (`-i.bak` keeps the old file), on macOS too. `date -d`, `stat -c`, `readlink -f` as well.
- **The system's own version** of a tool that is built in: `"$(type -P grep)" ...`.
- **Pipelines set `PIPESTATUS`**; use `set -o pipefail` when a failure on the left matters.
- **`~`, `$TMPDIR`, `/tmp`** work on Windows; `mktemp -d` is the way to scratch space.

## What is different

| Topic | Not there, or different |
| --- | --- |
| Language | associative arrays, aliases, extglob, `mapfile`, `coproc`, `select`, `ulimit`; messages say `line N:` as Bash does; `PS1` and `PS4` have no prompt escapes (`\w`), `PS4` is expanded (`$LINENO`) |
| `sed` | no `e` command; error positions always say `-e expression #1` |
| `find` | no `-printf`, `-xtype`, `-atime`, `-ctime`; `-exec`, `-delete`, `-prune`, `-perm`, `-mtime`, `-newer` are there |
| `sort` | no `-g`, `-M`, `-d`, `-i`; order is by bytes, as with `LC_ALL=C` |
| `grep` | no `-P`; `-E` has `\b \w \s \<`, back-references |
| `diff` | normal and `-u`; no `-w`, `-b`, `-B`; an empty name is an error with `-rN` as well; `-r` ends at a link that leads back on one side, GNU where both do |
| `du -L` | a link that leads back is an error, not silence |
| `unset` | `unset 'a[]'` and `unset '1[0]'` are errors, not silence |
| `date -d` | `now`, `@SECONDS`, `YYYY-MM-DD [HH:MM[:SS]] [Z\|+HH:MM]`; no "yesterday" |
| `tr` | bytes; `cut -c`, `wc -m`, patterns and `${#x}` count UTF-8 characters |
| `gzip`, `zstd` | no file is made of data whose check fails; `-c` and pipes are a stream, so look at the status before you use what came; `zstd` levels above 9 act as 9 |
| Limits | functions and blocks 64 deep; directories 256 deep for `find`, `rm -r`, `cp -r`, `grep -r` and patterns (`File name too long`); array indices below 2^63 - 1; one command's words 32 MiB; a line, or what `sort` holds, 1 GiB |

## Untrusted commands

```sh
acuens-sh --restricted --max-steps=100000 -c "$COMMANDS"
acuens-sh --restricted --allow=git,node --max-steps=100000 -c "$COMMANDS"
```

- `--restricted`: no file is written, made, removed or renamed, only built-in commands run (126 for all else), redirecting
  output works to `/dev/null` alone. It still reads every file the user can read.
- Programs on the `--allow` list are not restricted themselves: a script may give them any argument. Name only
  programs that cannot do harm with any.
- `--max-steps` counts commands, loop rounds and KiB of data; 100,000 is about a tenth of a second. Time spent in
  other programs is not counted: use `timeout 10 acuens-sh ...`, or `ash_cancel`.

## Recipes

```sh
# files that contain a word, most matches first
acuens-sh -c 'grep -rc --include="*.c" TODO src | grep -v ":0$" | sort -t: -k2,2nr | head'
# rename in many files, only where needed
acuens-sh -c 'grep -rlZ old_name src | xargs -0 sed -i "s/\bold_name\b/new_name/g"'
# a manifest, and its check
acuens-sh -c 'find dist -type f -print0 | xargs -0 sha256sum > SHA256SUMS; sha256sum -c SHA256SUMS'
# four at a time
acuens-sh -c 'find . -name "*.log" -print0 | xargs -0 -n 1 -P 4 gzip -9'
# is a script correct? parse only, then trace
acuens-sh -n script.sh && acuens-sh -x script.sh
```

## C library

`#include "acuens_sh.h"`, link `libacuens_sh.a libacuens_pack.a` (Linux: `-pthread`). The header documents everything.

- `ash_open(&sh, &opts)`, `ash_eval(sh, text, ASH_NTS)`, `ash_close(sh)`. `ash_eval` gives 0 to 255, or a negative
  error: `ASH_ERR_LIMIT`, `ASH_ERR_CANCELLED`, `ASH_ERR_NOMEM`. Variables and functions stay for the next call.
- Output into memory: zero an `ash_mem`, `ash_io_memory(&io, &m)`, `ash_set_io(sh, &io)`; free with `ash_mem_free`.
- For untrusted text: `flags = ASH_SANDBOX` (no file, no program, no waiting) and `max_steps`.
- Values from outside go in with `ash_set_var` or `ash_set_args` and are used as `"$name"`, `"$1"`: never paste them
  into the text.
- One shell, one thread at a time; `ash_cancel` from any. Built-ins you register are called from other threads
  when they stand in a pipeline.
