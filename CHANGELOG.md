# Changelog

All notable user-facing changes to this project are documented here.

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
