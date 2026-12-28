---
name: acuens-sh
description: Run POSIX / Bash scripts and pipelines of ls, find, grep, rg, sed, awk, jq, sort, xargs, diff, tar, unzip, sha256sum, gzip, zstd and similar tools on Windows, Linux and macOS with the single-file shell acuens-sh, without MSYS2, WSL or fork; also results as JSON for agents (--exec-json), restricted (read-only) and step-limited execution of untrusted commands, and embedding the shell as a C library. Use to run shell scripts on Windows, to search and process files with one-line commands, to check what a script does safely, or to give a program a shell of its own.
---

# acuens-sh

One program, nothing to install, no configuration. Scripts written for `sh` and most of those written for
Bash run as they are; the usual tools are built in and behave as those of GNU.

## Commands

```sh
acuens-sh -c 'COMMANDS' [NAME [ARG]...]
acuens-sh [OPTIONS] script.sh [ARG]...
acuens-sh [OPTIONS] < script.sh
acuens-sh --exec-json [--max-output=BYTES] [--timeout=MS] [OPTIONS] -c 'COMMANDS'
acuens-sh --selftest | --bench [--json] | --version | --help
acuens-sh -c help                     # every built-in command; `help grep` for one
# OPTIONS: -e -u -x -f -C -n -o pipefail  --restricted  --allow=NAME[,NAME]...  --max-steps=N
#          -l (profile first) -i (~/.ashrc first) --noprofile --norc; without them no start-up file is read
```

Built in: `awk basename blake3sum cat chmod clear cmp cp crc32 cut date diff dirname du echo env expr find grep gunzip gzip head jq ln
ls mkdir mktemp mv nproc printf pwd readlink realpath rg rm rmdir sed seq sha256sum sleep sort stat tail tar tee
test timeout touch tr uname uniq unzip unzstd wc which xargs yes zcat zstd zstdcat` and the shell's own (`set trap read
export local declare alias shopt getopts jobs kill wait z history ...`).

## Rules that save a second try

- **Exit codes**: the script's own; 2 a syntax error or bad option; 126 not allowed or not executable; 127 not
  found; 124 `--max-steps` used up (or `timeout`); 128 + N ended by signal N. `grep` and `diff`: 1 is an answer, 2 an error.
- **No `perl`, `curl`, `git`, `make` inside**: they are looked for in `PATH` like any program.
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
| Language | aliases are expanded in scripts too, as POSIX and dash do (Bash: after `shopt -s expand_aliases`), `$(...)` is read as a whole before an alias in it is; no associative arrays, extglob, `mapfile`, `coproc`, `select`, `ulimit`; messages say `line N:` as Bash does; `PS4` has no prompt escapes (`\w`), it is expanded (`$LINENO`) |
| `read` | in the console of Windows `-n`, `-N` and `-d` wait for Enter unless `-s` is there as well; with `-s` a job may read from the terminal between two prompts, the next prompt waits for it (Bash: such a job is stopped) |
| `sed` | no `e` command; error positions always say `-e expression #1` |
| `find` | no `-printf`, `-xtype`, `-atime`, `-ctime`; `-exec`, `-delete`, `-prune`, `-perm`, `-mtime`, `-newer` are there |
| `sort` | no `-g`, `-M`, `-d`, `-i`; order is by bytes, as with `LC_ALL=C` |
| `grep` | no `-P`; `-E` has `\b \w \s \<`, back-references |
| `diff` | normal and `-u`; no `-w`, `-b`, `-B`; an empty name is an error with `-rN` as well; `-r` ends at a link that leads back on one side, GNU where both do |
| `du -L`, `**` | a link that leads back is an error for `du`, not silence; `**` goes 256 deep, then ends without a word |
| `unset` | `unset 'a[]'` and `unset '1[0]'` are errors, not silence |
| `date -d` | `now`, `@SECONDS`, `YYYY-MM-DD [HH:MM[:SS]] [Z\|+HH:MM]`; no "yesterday" |
| `tr` | bytes; `cut -c`, `wc -m`, patterns and `${#x}` count UTF-8 characters |
| `rg` | line numbers only in a terminal or with more than one file (`-n` always); one thread, names in order; no `-P -U -r -z -M -b --stats --vimgrep --iglob --passthru`; no `\p{..}`, set operations, `(?i)` only in front; no global gitignore, UTF-16 is not converted |
| `jq` | the language with `def`, `reduce`, `foreach`, `\|=`, `path`, `del`, `@csv` and its like, `test`; no `match capture scan sub gsub splits`, `walk`, `until`, `while`, `nth`, `setpath`, `indices`, `trim`, `explode`, `@base64d`, dates, mathematics beyond `floor ceil round`, `label`, `import`, patterns behind `as` (only `$x`), `--args --slurpfile --rawfile --stream --indent -a`; NaN, `01` and half a surrogate pair in the input are errors (5); 64 levels |
| `awk` | POSIX with UTF-8, `**`, `nextfile`, `fflush`, `delete a`, `RS` as a pattern, `length(a)`; patterns have `\t \r \015 \x0d`, `\w \s \< \>`, no `\y`, no back-references; no `gensub`, `strftime`, `systime`, third argument of `match`, `PROCINFO`; too few arguments for `printf` and a division by zero end it (2); functions 64 calls deep; `for (k in a)` in no order; `exp log sin cos atan2 ^` are written here, off in the last digits of 17 |
| `tar` | ustar, PAX where it is needed; members in order of name; reads GNU long names, gzip and zstd by themselves; no `-r -u -j -J --sort --owner --format`, sparse files or volumes; devices are not made |
| `unzip` | `-o -n -q -d -l -p -j`; Store, Deflate, Zstandard, ZIP64; no passwords, `-x`, `-t` |
| `tar`, `unzip` | names with `..`, `\` or `C:` and links that lead outside are refused (status 2), as is a way through a link; a leading `/` is taken off |
| `gzip`, `zstd` | no file is made of data whose check fails; `-c` and pipes are a stream, so look at the status before you use what came; `zstd` levels above 9 act as 9 |
| Limits | functions and blocks 64 deep; directories 256 deep for `find`, `rm -r`, `cp -r`, `grep -r` and patterns (`File name too long`); array indices below 2^63 - 1; one command's words 32 MiB; a line, or what `sort` holds, 1 GiB |

## Results as JSON

`acuens-sh --exec-json -c '...'` prints one line and nothing else; stdin still goes to the commands, unless it is a terminal: then they find it empty:

```json
{"schema":"acuens-sh-exec/1","exit_code":0,"timed_out":false,"step_limited":false,"cancelled":false,"duration_ms":3,"cwd":"/work","stdout":"a\n","stderr":"","stdout_bytes":2,"stderr_bytes":0,"stdout_truncated":false,"stderr_truncated":false}
```

- Its own exit status is `exit_code`; `--timeout` ends everything that was started and gives 124, as `--max-steps` does; 2 also when
  the JSON itself cannot be written. `--max-output` (1 MiB, at most 16 MiB) is for each of the two; the rest is counted, not kept.
- It is always valid JSON in UTF-8: a byte that is not becomes U+FFFD, and no character is cut in half.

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
