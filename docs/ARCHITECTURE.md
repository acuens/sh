# Architecture

About 25,000 lines of C99 in 28 files, one public header, one dependency: acuens/pack.

| File | What it holds |
| --- | --- |
| `src/ash_internal.h` | shared declarations |
| `src/ash_api.c` | the public functions; input and output in memory |
| `src/ash_parse.c` | text to a tree, one complete command at a time |
| `src/ash_expand.c`, `src/ash_glob.c`, `src/ash_arith.c` | words; patterns and file names; `$((...))` |
| `src/ash_eval.c` | runs the tree: control flow, functions, pipelines, jobs, traps |
| `src/ash_vars.c` | variables, arrays, functions, positional parameters |
| `src/ash_pipe.c` | what commands read from and write to; rings; who may be stopped |
| `src/ash_regex.c` | regular expressions |
| `src/ash_tool.c` | what the built-in commands share: options, input, output, messages, cleaning up |
| `src/ash_builtins_sh.c`, `src/ash_builtins_sys.c` | the shell's own commands; `env`, `xargs`, `date`, `timeout`, ... |
| `src/ash_builtins_fs.c`, `src/ash_find.c` | files and names; `find` and `du` |
| `src/ash_builtins_text.c`, `src/ash_sed.c`, `src/ash_diff.c` | text |
| `src/ash_rg.c`, `src/ash_jq.c`, `src/ash_awk.c` | the larger languages: each a parser, a tree or a program, a machine |
| `src/ash_tar.c` | `tar` and `unzip` |
| `src/ash_edit.c` | the line editor, history, completion, the prompt; it knows a terminal as four functions |
| `src/ash_start.c` | the portable root, the start-up files, `--exec-json`: what a program does and a library must not |
| `src/ash_builtins_pack.c`, `src/ash_dep.h` | SHA-256, and what acuens/pack does |
| `src/ash_os.c` | files, programs, threads, clocks: the only one with system calls |
| `src/ash_util.c` | memory, buffers, sorting, UTF-8, SHA-256, formats |
| `src/ash_self.c` | the self-test, part of the library |
| `src/ash_cli.c` | the program: options, signals, the terminal, the benchmark |

## No fork

What other shells ask of `fork()` is a copy of the shell that can change without the original noticing. `ash_i_fork`
makes one directly: a second `ash_shell` whose table of variables points to the same entries. Whoever changes an
entry first makes a copy of it. Files are counted references, the directory is a string, options are copied. It costs
a few microseconds, on Windows as well as on Linux.

* `( ... )` and `$(...)` run in such a context on the same thread; the output of `$(...)` goes to memory.
* Each stage of a pipeline but the last gets a context and a thread; so does a background job.
* Only programs that are not built in are started (`posix_spawn`, `CreateProcessW`), with real pipes where they
  meet a built-in tool. Two programs next to each other share one pipe of the system.

So nothing the shell does touches the process: not its directory, not its environment, not descriptors 0, 1, 2. That is
what lets a program hold several shells at once.

## Rings

Between two stages that stay in the process there is a ring of memory: 64 KiB at first, doubled up to 1 MiB while
its reader is slower, all rings of a shell together at most `max_pipe_bytes`. A writer that finds it full waits. When
the reader goes away writes fail as on a closed pipe and the writer ends with status 141, as after SIGPIPE; `yes |
head` ends at once. A tool that waits for input first writes out what it knows.

## Stopping

`ash_cancel`, `timeout`, `kill %1`, a signal and the end of a script stop what runs through tokens: each job and
each `timeout` has one, whose parent is the token around it. Everything that loops asks `ash_i_tick`, everything that
waits is woken. The programs a token has started are ended with it: on Windows each is in a job object, with all it
started itself; elsewhere in a process group.

A thread may also wait in the system: for a pipe to have room or data, for the other end of a FIFO. On Windows it is on
a list meanwhile, and `ash_i_unblock` cancels its call; elsewhere it asks `poll` first and looks at its token every 100
ms, and an `open` of a FIFO is ended by opening the other end. When a program is to read from memory or a ring,
`ash_i_osify` puts a pipe and a thread that fills it in its place. That thread belongs to the first shell, not to the
`timeout` around the program: what comes after goes on reading where the program stopped. A terminal is never exchanged:
`read -s` needs it, and so do programs. What a reader gave back to it is for the next command of the shell alone;
therefore `read -d` and `-n` take one byte at a time there, as in Bash, and leave the rest to whoever comes (the console
of Windows gives whole lines). `ash_close` first stops the tokens, then drops the shell's own files, so that whoever
writes to them is told that nobody reads, and only then waits for the threads.

What is stopped is not waited for by whoever waits inside the script, so a job may be past its last look at the token and just
before its write. Therefore `$(...)` takes its text with the lock of the file and leaves it closed (`ash_i_alone`), and
`ash_eval` returns only when the threads of what was stopped are gone, but for one that is in a function of the host's.
What threads share is changed with a lock; the few fields that are looked at without it (`kind` and `tty` of a file, the
steps, the umask of the process) are read and written with `A_GET` and `A_SET`.

A signal waits while a trap runs only if it has a trap itself, and while `PS4` is expanded: `ash_i_deaf` is the one place that says so,
for whoever loops, waits or reads. The signals are counted (`sigs`), so that the trap on `EXIT` is deaf to the one that ended the
script and to no other: it notes the count when it begins (`seen`), in its subshells as well, and the next signal ends it.
At the terminal ^C gives up a line and TERM is nothing; but once the shell is `finished`, what runs is the trap on `EXIT`, and all three end it.
^C does so with `finished` 2: every line and every trap in it is given up then (`J_DISCARD` stays when a trap ends that ran inside), and `seen` 1
says that somebody has had enough, so that no job is waited for. When the trap is over both are as before it: the host may go on with the shell.

A command in the background is waited for until it is known whether it is a program, whose number `$!` is; not when it
is built in, not while it opens a FIFO, and never for more than two seconds.

The same function counts steps: a command or loop round is 1, a context 16 (and 1 for 64 variables), a thread 48, a KiB
1, be it data or the text of words, values and expressions (`ash_i_spend`). With `max_steps` a script that never ends does
end, after about the same amount of work on every machine, also one of few commands that each take long.

## Tools that cannot leak

A tool is written as if nothing could fail. `ash_i_xopen`, `ash_i_xnew`, `ash_i_die` and the like jump (`longjmp`) back
to the call when something does; whatever must be released has been registered with `ash_i_later` before. Memory of a call
is an arena that goes as a whole. No tool has a path for errors of its own to forget something on.

A walk through directories (`ash_i_each`) keeps those it is in on a list, `ash_above`, on its stack: how many there are, for the
limit of 256, and which they are where links are followed. One that comes again is a loop; it is reported and left out.

`test/test_sh.c` runs some thirty scripts that use every part and lets the first, second, third ... allocation fail, more
than 9,000 in turn: each time the script must end with an error or a message, the shell must work afterwards, nothing may be
left in memory or on disk. The same scripts run with 1, 2, 3 ... steps until there are enough, so that each tool is
interrupted at every point where it can be.

## A terminal is four functions

`ash_edit.c` asks for a key, shows bytes, asks for the size and switches to raw keys: `ash_term`. The program gives it the real one
(console events and VT input on Windows, `poll` and `SIGWINCH` elsewhere), `test/test_term.h` one that is a grid in memory, which
is compared with what a screen should look like after every few keys; the fuzzer one that sends anything. So the
library holds the editor and still touches no terminal, except for a `read` in a script.

Each key changes the line, then the whole block of rows is laid out anew in memory (columns of East Asian characters and emoji
counted) and sent in one write. No control character from outside, the name of a file, an old line, a branch, gets to
the terminal; what a prompt shows of them is not expanded. Between two lines the terminal is as it was before, since a program that is
started expects that, and only the bytes of the one line are taken from it.

`read` on a terminal is another matter: the editor has no part in it, nor has the history. With `-s`, or when it does not want a whole
line, `ash_i_quiet` sets the terminal and gives it back before anything else happens: `read` has one way out, and errors, traps
and the end of the script come behind it. A terminal is changed by one at a time, and `tty_taken` says that it is: a `read`, the editor
while it reads a line, the program when it ends. So nobody takes for its usual state what another has made of it for a moment. Whoever finds it
taken waits: a `read` as long as `-t`, a signal and its token allow, the prompt until that `read` has its line, or until there is a signal
that the prompt is to hear: then `tty_please` asks for the terminal, and the `read` gives it back and fails. A terminal outlives
the program, which has it back before the process goes: it stops the token of the first shell, since a job in a trap hears no
signal, but not with `ash_i_token_stop`, for the programs in the background go on. The editor's idea of the usual state is what it finds
before a line, or found before a program that was killed; at the end the terminal gets that in any case.

The console of Windows is read in one call that ends with Enter, and to cancel it loses that line and the next. So a thread looks at the
clock and at the token, and when it is time puts one key into the queue, `^^`, that ends the call with what is there. What a line has
beyond the call stays in the console, where no `Peek` sees it: `rest` says that there is some. Whether a line is complete is seen by the
Enter in the queue, all of it; with `-d` and the like one character is taken at a time, for what is behind the end is the next one's.
The key is for one call: only one thread is in it at a time (`reading`), and when that ended by itself, `unwake` takes the key out of the queue
again. A `^^` with a virtual key code is somebody's own; the call does not say which it was, but as long as the one of
`wake` is in the queue it was not that. The same thread looks for signals, since ^C ends the call only when it is under way;
there is one for every call, even when a key is there: it may be one that ends nothing. Who changes the console has `reading` as well, before
`tty_taken` and until it is as it was (`quiet`): so nobody's screen goes silent, and nobody's keys are thrown away, but one's own.

Aliases are put into the text while it is read, as POSIX describes it: the lexer goes on in the text of the alias, remembers which are open, and
the line numbers stay those of the file: all that an alias stands for is on the line of its name, however many it has itself.

## awk, jq, rg

`awk` is translated in one pass into instructions for a machine with a stack of values; a jump knows how far it goes,
a loop its `break`s through a list in the instructions themselves. Texts are counted; everything is on one list and
given back at the end, whichever way it ends. A record is split when a field is asked for. In a pattern `escaped` makes
characters of `\r`, `\015` and the like before the engine sees it, which reads a `\` as `grep` does: for that, `sed` and `[[ =~ ]]` it is another language. `exp`, `log`, `sin` and the
like are series written here, so there is no libm and every system prints the same digits.

`jq` has results that come one by one from anywhere in an expression. What is still to be done with one is a chain of
cells that never change, so going back for the next is taking up an older chain: neither the program nor the data make
C recurse beyond 64 levels. Values never change either, except where nobody else can see it (appending, `|=`). When
twice as much is there as was in use, a collector copies what can still be reached. The part of `jq` that is written in
`jq` calls a few functions in C that believe what they are given; their names begin with `_`, and to a program they are
not known. Reading a program counts as steps, like running it, and a chain of any operator is read in a loop.

`rg` first looks for texts one of which every match must have, and runs the regular expression only on lines with one;
an ignore file is a list of patterns, the last one that matches decides.

## Archives nobody checked

`tar` and `unzip` look at each directory on the way to a member and refuse one that is a link. What has the last name already
stays: the new file, or link, is made beside it under a name for now, and takes its place in one step once all of it is there and
the checksum of the member is right. A tar archive that is compressed has its checksum at the very end; so before the first thing is replaced
all of the archive is read once more to see that it is sound. That needs a file: from a pipe it is read once, and what was
replaced before the damage shows stays replaced. A symbolic link may go up only at its front and not above the top, nor may one
that it leads through, and it is 4095 bytes at most. So nothing is written, linked or removed outside, whatever order the
members come in. Members of a ZIP that share data (a bomb) are refused.

## Words

Next to the text that comes out of an expansion runs a second one of the same length: was this byte quoted, did it
come out of a variable? Those are the two questions that splitting at `IFS` and patterns ask. Patterns are matched
without recursion; `${x#...}` and `${x//...}` find all lengths at which a prefix matches in one pass.

## Regular expressions

A pattern becomes a small program. One machine tries one way after another and notes at which fork of the program it has
been at which place of the text; no way is gone twice, so the time is at most length of the text times length of the
pattern. `(a+)+b` against fifty `a` is a few hundred steps. With `\1` it matters how one got to a place; those patterns
have a budget of steps instead. Submatches are those of the GNU C library, UTF-8 throughout.

## Windows

Paths are UTF-8 inside and UTF-16 with `\\?\` at the system, so their length does not matter. `/c/x`, `C:/x` and `C:\x` name
the same file, `/tmp` the folder for temporary files, `/dev/null` and its like what one expects. `pwd` says `C:/x`.
Files opened by a script can be renamed and deleted meanwhile, as on other systems. A `#!` line is read by the
shell; `#!/bin/sh`, `bash` and `env bash` scripts run in this process.

A command line on Windows is one string that each program takes apart itself. `ash_os.c` quotes by the rules of
`CommandLineToArgvW`; for `.bat` and `.cmd` by those of cmd.exe, and refuses what cannot be passed safely (a line break).
`test/cli_test.py` sends hundreds of hostile arguments both ways.

## acuens/pack: used, not copied

gzip, Zstandard, BLAKE3 and CRC-32 are public functions of acuens/pack 1.0.0. `deps.lock` holds its version, commit, URL
and the SHA-256 of the seven files used. `./build.sh deps` takes them from `ACUENS_PACK_DIR`, from the cache in
`build/_deps/`, or from the release (at most 2 MB/s, the tarball's hash first), and checks every file each time.
The four sources are compiled as they are into an archive of their own, `libacuens_pack.a`; `libacuens_sh.a` holds
`ash_*.o` only, so a program that links acuens/pack itself has it once. `ash_dep.h`, included in front of them, gives
their allocator a home and small tables. With `-DASH_NO_PACK` those commands are not there and nothing of it is needed.

## Size

The program is compiled with `-Oz`, as one unit, and with the optimizations turned off that copy code or move values out
of loops: each was measured. Speed comes from algorithms and from not starting processes. `./build.sh bench` has the gate.

## Tests

| Part | What it does |
| --- | --- |
| `test/cases/*.txt` | 402 scripts; on Linux run by Bash (56 of them by dash as well), ripgrep, jq and gawk where they are there, and compared, elsewhere compared with `expected.json`, which holds what the references did on Debian 13 |
| `test/test_sh.c` | the API, limits, hostile input, cancelling at any moment, closing while threads wait or cannot be started, values at the edge, signals while a trap runs, texts that end where their length says, restricted shells, `read -s` on a real terminal of its own, arguments, shells side by side, what threads share while they are stopped, steps that run out, failing allocations; under ASan, UBSan, LSan, TSan |
| `test/embed_test.c` | the public header and the archives alone |
| `test/test_term.h` | part of it: the line editor on a terminal in memory, start-up files, `--exec-json` |
| `test/cli_test.py` | the program from outside: options, arguments both ways, signals, a pseudo terminal, `read -s` on one, jobs that want it together with the editor or the end, lines of any length and what is behind them, a portable root, `--exec-json`, the installers of uv and Bun offline; two compilers, the same bytes |
| `test/interop_parity.py` | gzip, zstd, tar, zip, hashes, text tools and `diff` against other implementations |
| `test/fuzz_entry.c` | scripts, aliases, patterns, sed, awk, jq, archives, keys for the editor and `--exec-json` for a coverage-guided fuzzer, in a sandbox |
| `test/audit.py` | size, imports, symbols, sources, the lock, workflows, privacy |
