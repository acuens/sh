# AGENTS.md: working on acuens/sh

acuens/sh is a POSIX shell with the everyday Bash additions and nearly seventy tools built in, in pure C99:
`libacuens_sh.a`, `include/acuens_sh.h`, the CLI `acuens-sh`. Using it rather than changing it? Read
`skills/acuens-sh/SKILL.md`. How it works inside: `docs/ARCHITECTURE.md`.

## Hard rules

- **Pure C99, nothing added**: no third-party code or header, no `<math.h>`, no `<regex.h>`, no network. The public
  header includes `<stddef.h>` and `<stdint.h>` only. New includes go on `ALLOWED` in `test/audit.py`.
- **No `fork()`, `exec`, `system()`, `chdir()`, `setenv()`**: the process belongs to the host. A subshell is
  `ash_i_fork`, a second context; the directory is `sh->cwd`; programs start in `ash_i_spawn` alone.
- **acuens/pack is the only dependency** and stays outside: `deps.lock` pins it, `./build.sh deps` checks it.
  Never copy Deflate, Zstandard, CRC-32 or BLAKE3 here; call `apack_*`. It must also build with `-DASH_NO_PACK`.
- **System calls live in `src/ash_os.c` only** (signals and the terminal of the line editor in the CLI). Memory goes through
  `ash_i_alloc`, which tests can make fail; no global variable that changes.
- **Global symbols are `ash_*` (public) or `ash_i_*`**; the archive has no `main`.
- **Bash and GNU are the specification.** What a tool prints, its messages and status are those of the reference
  on Debian 13. New behavior comes with a script in `test/cases/`; `test/parity.py --record` (Linux with
  bash and dash) writes `expected.json` from the reference shells, never from acuens-sh.
- **An allocation that fails is never silent**: the script ends with `ASH_ERR_NOMEM` or the tool says so. Tools
  are written with the `x` functions, which jump back to `ash_i_call`; whatever must be released is
  registered with `ash_i_later` first.
- **Every loop over input counts**: `ash_i_tick`, or `ash_i_spend` for bytes, so that `max_steps` and `ash_cancel` reach it. Nothing takes
  exponential time, whatever the pattern, the word or the script.
- **Limits are in the header** and in `test/invariants.json`; the audit compares them.
- **Zero warnings** with `-std=c99 -O2 -Wall -Wextra -Wpedantic -Wc++-compat -Werror -ffp-contract=off`: GCC, Clang,
  `aarch64-w64-mingw32`. C sources are ASCII with LF line ends; `build.sh` runs in Bash 3.2.
- **Size gates**: at most 415,000 B (Windows GCC), 435,000 (Windows Clang), 400,000 (Linux GCC), 425,000 (Linux
  Clang, macOS). There is little to spare: measure (`./build.sh build`) after every change.
- **No private data** in files, commits or remotes (`./build.sh audit privacy`).

## Commands

```sh
./build.sh deps                # acuens/pack by deps.lock, or from ACUENS_PACK_DIR
./build.sh build               # build/acuens-sh, build/libacuens_sh.a, build/libacuens_pack.a
./build.sh test [PART]         # unit, sanitize, cli, interop; all of them side by side
./build.sh fuzz DRIVER.c [...] # a coverage-guided driver that calls ac_fuzz_target (test/fuzz_entry.c), with ASan and UBSan
./build.sh bench               # --bench with its gate: the 1,000-file pipeline in 15 ms
./build.sh audit [PART]        # binaries, source, deps, workflows, privacy, arm64 (it compiles for Windows and macOS)
python3 test/parity.py --sh build/acuens-sh --work build/p --only NAME   # one script against the references
```

Environment: `CC`, `PYTHON`, `SANITIZE=0`, `PARITY` (more arguments for `test/parity.py`), `BENCH_GATE=0`,
`AUDIT_IDENTITY=0`.
