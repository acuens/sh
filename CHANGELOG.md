# Changelog

All notable user-facing changes to this project are documented here.

## v1.1.1

- Fixed: **`read -s` showed what was typed.** On a terminal, the console of Windows included, nothing of it is seen any more,
  whatever stands next to it (`-r -p -n -N -t -d -a -u`), and the terminal is as it was before however `read` ends: a line, the end
  of the input, a timeout, ^C, `ash_cancel`, an error; also when a trap runs. A terminal that cannot be made silent is an
  error, and nothing is read from it. What was typed when `read` is interrupted is gone; it does not turn up at the next prompt.
  Such a `read` in a job and the prompt take turns: the job waits while a line is typed (`-t` counts), the prompt until the job
  has its line, or ^C or a signal with a trap comes. A signal ends the script and gives the terminal back also when a job reads in a trap;
  programs in the background go on.
- Fixed: **a signal was not heard while a trap ran**, so that ^C and `kill` could not end a script that hung in what it does on `EXIT`.
  Now one that has no trap ends it there too, as in Bash, and one that has a trap runs it. The signal that ended the script does not
  cut its `EXIT` trap short; a second one does. In a shell at the terminal, too, `kill`, HUP and ^C end what it does on `EXIT` (after ^C
  the status is the one it was to end with), and HUP ends a command in front, and then the shell. ^C ends all of it, in the trap of another
  signal as well, and then no job is waited for.
- Fixed: a signal with a trap that came at the prompt was lost when Enter was typed on an empty line, or while text was pasted; and
  a paste whose end did not come took ^C and every key after it. Now ^C or such a signal gives up what was pasted.
- Fixed: **`awk` took a letter behind a `\` in a pattern for the letter itself**, so that `sub(/\r$/, "")` made `heade` of
  `header`. `\t \r \n \f \v \a \b`, `\015` and `\x0d` are characters now, in brackets and outside, in `/.../` and in a string
  (`"\\r$"`), wherever a pattern goes: `~ !~ sub gsub match split FS RS -F`. `\b` was the edge of a word there and `\1` an
  error; a `\` that ends a pattern stands for itself.
- Fixed: `read -n`, `-N` and `-d` on a terminal come back as soon as they have what they want, without Enter (on
  Windows only with `-s`). There `-n` and `-N` said `Invalid argument`, and `-t` did not end once part of a line was typed.
- Fixed, on the console of Windows: what is typed behind the `:` of `read -d :` is there for the next `read`, Enter included; a line of
  more than 512 characters for `read -s` needs Enter once, not twice; a character typed with Alt and digits, or an emoji, ends
  `read -s -n 1`; the line after a `read` that `timeout` ended is not lost. Nor does `-t` leave anything to the next `read` when Enter comes just
  as the time is over; jobs that read at the same time take turns, and `kill` ends the one it is for; half an emoji in front of another
  character is `U+FFFD`, not the end of the input; Ctrl+^ does not end a line; one key after another (`read -n 1`, then `read -s -n 1`)
  comes from a line that was typed at once; ^C or `kill` just before the console begins to wait is not left lying until Enter.
  A `read -s` in a job leaves the screen and what is typed alone until it is its turn, also when it is ended before; `-t`, ^C and `kill`
  end every wait, whatever was typed before (Ctrl+^ in the rest of a line made one that nothing ended), and Ctrl+^ is not lost when `-t` is
  over at that moment; half an emoji as the last that `read -n 1024` has room for is not the end of the input.
- Fixed: **the terminal became a pipe** when a program started while part of a line was left over (`read -d :` or `head -c 1`, then `git`).
  From then on `read -s` showed what was typed, `[ -t 0 ]` said no and programs had no terminal; when it came during a `read -s`, the terminal
  stayed silent, and on Windows that `read` did not end. What `read -d` and `-n` leave of a line is there for programs as well, but on the
  console of Windows, and after `head -c` everywhere, for the next command of the shell only.
- Fixed: `ash_cancel` in one thread while another closed the shell, once the cancelled script had ended, could use memory that was given back.
- Fixed: `ash_call_read` of 4 GiB or more at once from `/dev/urandom` on Windows said that all of it was there and had written less, or nothing.
  Whatever it reads from, it returns at most 1 GiB now.
- Fixed: ^C at a `read` on Windows let the script run its next command before it ended. A script that ^C or `kill` ends while it
  waits for a job of built-in commands does not wait for that job any more.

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
