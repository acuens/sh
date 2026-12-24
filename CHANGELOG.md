# Changelog

All notable user-facing changes to this project are documented here.

## v1.1.0

- **Six more tools**: `rg` (ripgrep), `jq`, `awk`, `tar`, `unzip` and `clear`, written here like the others; `ls`, `grep` and `diff`
  know `--color`. `tar` and `unzip` make nothing outside the directory they unpack to, whatever the archive says, and a
  file that is there stays as it was until the new one is complete and its checksum right.
- **The terminal**: a line editor with suggestions from the history, colors, completion with a menu, search with ^R,
  lines of several rows, pasted text that is not run, history in a file, `z`, a prompt with the branch.
- **A portable root**: `ROOT/bin/acuens-sh` sets up `HOME`, `PATH` and the like inside `ROOT`; start-up files (`-l`, `-i`,
  `--noprofile`, `--norc`). Scripts, `-c` and pipes see nothing of either.
- **`--exec-json`**: what a command wrote, its status and its time as one line of JSON; `--max-output`, `--timeout`.
- **The language**: `alias` and `unalias`; `**` as in Bash 5; a directory alone as a command (`shopt -s autocd`).
- **Windows**: `mv`, `cp` and `chmod` find `tool.exe` where a script says `tool`, as the installers of Bun and others expect;
  `mv file new/` and `>new/` are errors that leave nothing behind.
- Fixed: a directory that could not be read to its end for want of memory on Windows was taken for a shorter one; memory
  that ran out while a script was read from a terminal or pipe was not given back; `printf '%.0f' 2.5` on Windows says 2, as elsewhere.
- Fixed: `x=${v#p}`, and `##`, `%`, `%%`, `/p/`, `//p/` likewise, that took away all of `v` gave a few bytes of the program's own
  memory instead of nothing, and `[[ -z ${v#p} ]]` was false.
- Fixed: `realpath`, `readlink -f` and `cd -P` left the name of a link in the path when it points to `.`, the directory it is in.
- Fixed: when `max_steps` or `ash_cancel` ended a script that was collecting `$(...)`, a background job that was just writing
  to it could use memory that was given back. Such a job could also go on, and end the next `ash_eval` with `ASH_ERR_LIMIT`:
  now all jobs have ended when `ash_eval` returns either error.
- Fixed: a regular expression with tens of thousands of `|` could take the stack; very many `*` or `[` in a row in a pattern
  took minutes, and neither `max_steps` nor `timeout` ended that.
- Fixed: `diff` takes two `--label`s and says so when there are more, uses them in all it says, and `diff -r -xx a b` shows its own
  arguments; the line numbers in warnings about here-documents that the end of a script ends.
- **When you upgrade**: a script that says `awk`, `jq`, `rg`, `tar`, `unzip` or `clear` now gets the one built in, not the
  program in `PATH`, and each knows less than the original (`skills/acuens-sh/SKILL.md` says what). For the program, give its
  path: `"$(type -P awk)"`.
- The public header declares what it did before; the scripts the tests of v1.0.0 compare give the same output, byte for
  byte. The size: about 400 KB.

## v1.0.0

- **Initial release**: a POSIX shell with its tools built in, in pure C99; acuens/pack 1.0.0 is the only
  dependency. One program of about 260 KB, one static library, one header.
- **No `fork()`**: pipelines, subshells, `$(...)` and background jobs of built-in commands run inside the process, on
  Windows about ten times as fast as MSYS2 Bash from start to end.
- **The language**: POSIX, and of Bash `[[ ]]`, `(( ))`, arrays, `local`, substitutions in `${...}`, `$'...'`,
  here-strings, `<( )`, brace expansion, `pipefail`, `nullglob`, `globstar`, `PIPESTATUS`, `trap ... ERR`.
- **Nearly sixty tools**: files (`ls find cp mv rm mkdir ln chmod stat du mktemp realpath ...`), text (`cat grep sed
  sort uniq cut tr head tail wc tee diff cmp ...`), the system (`env xargs timeout date uname seq sleep ...`), hashes and
  compression (`sha256sum blake3sum crc32 gzip zstd`).
- **The same output as Bash and the GNU tools of Debian 13**, byte for byte, in 259 scripts.
- **Regular expressions** in time linear in pattern times text.
- **Windows**: UTF-8, long paths, arguments that arrive as they were written, no process left behind by a script that is stopped.
- **Restricted and sandboxed shells**, a limit of steps, cancelling from another thread. Walks through directories know links
  that lead back, and go 256 deep.
- **Embedding**: input and output of the host's own, commands of the host's own, no global state.
