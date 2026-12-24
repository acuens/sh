#!/usr/bin/env bash
# Builds, tests, benchmarks and audits acuens/sh. Linux, macOS, Windows (MSYS2 or Git Bash with
# MinGW-w64). Runs under Bash 3.2 (macOS /bin/bash) to 5.x, and under acuens-sh itself.
#
#   ./build.sh                  deps, build, test, bench, audit
#   ./build.sh deps             acuens/pack into build/_deps/acuens-pack-v1.0.0/, every file checked against deps.lock:
#                               from ACUENS_PACK_DIR, else the checked cache, else the locked release URL
#   ./build.sh update-deps TAG  lock a published release of acuens/pack (its tarball and acuens-release.json)
#   ./build.sh build            build/acuens-sh (the CLI, one stripped file), build/libacuens_sh.a (ash_*.o only)
#                               and build/libacuens_pack.a (hashes, Deflate and Zstandard of acuens/pack)
#   ./build.sh test [PART]      PART: unit      test_sh (the API, limits, hostile patterns, every allocation failing),
#                                               embed_test (the public header and the two archives alone),
#                                               the library without acuens/pack (-DASH_NO_PACK)
#                                     sanitize  test_sh under Clang's trapping UBSan; on Linux under ASan + UBSan +
#                                               LSan and TSan, and the scripts of test/cases with such programs
#                                     cli       --selftest and test/cli_test.py (the CLI contract, arguments of other
#                                               programs, GCC against Clang output where both exist)
#                                     interop   test/parity.py (bash, dash and the system's tools, byte for byte) and
#                                               test/interop_parity.py (gzip, zstd, hashes against other implementations)
#                                     all (default): these four, side by side
#   ./build.sh fuzz DRIVER [ARG...]  test/fuzz_entry.c with a coverage-guided DRIVER.c (Clang, ASan + UBSan)
#   ./build.sh bench            the CLI's --bench; fails when a gate is missed (BENCH_GATE=0: only reports)
#   ./build.sh audit [PART]     PART: binaries, source, deps, workflows, privacy, arm64, all (default)
#
#   ACUENS_PACK_DIR  a checkout or unpacked release of acuens/pack (offline); its files must match deps.lock
#   CC          C compiler. Default: cc (gcc on Windows)
#   AR          archiver. Default: ar (llvm-ar where there is no ar)
#   PYTHON      Python 3.8+. Default: .venv's python, then python3, then python
#   CURL        the curl for deps. Default: curl on PATH
#   SANITIZE=0  skip the sanitizer builds
#   PARITY      more arguments for test/parity.py, such as --only NAME; under the sanitizers too
#   AUDIT_IDENTITY=0  audit privacy without checking commit authors
set -euo pipefail
cd "$(dirname "$0")"

# the CLI's size in bytes, at most: Windows GCC / Clang, Linux GCC / Clang, macOS
MAX_WIN_GCC=415000
MAX_WIN_CLANG=435000
MAX_LINUX_GCC=400000
MAX_LINUX_CLANG=425000
MAX_MACOS=425000
MACOS_MIN=12.0
GLIBC_MAX=2.34
DEP=build/_deps/acuens-pack-v1.0.0
WARN=(-std=c99 -O2 -Wall -Wextra -Wpedantic -Wc++-compat -Werror -ffp-contract=off -Iinclude -Isrc "-I$DEP/include")
LIB_SRC=(src/ash_util.c src/ash_vars.c src/ash_parse.c src/ash_arith.c src/ash_glob.c src/ash_expand.c src/ash_eval.c src/ash_pipe.c
    src/ash_os.c src/ash_api.c src/ash_regex.c src/ash_builtins_sh.c src/ash_builtins_sys.c src/ash_builtins_fs.c src/ash_builtins_text.c
    src/ash_builtins_pack.c src/ash_find.c src/ash_sed.c src/ash_diff.c src/ash_rg.c src/ash_jq.c src/ash_awk.c src/ash_tar.c src/ash_edit.c src/ash_start.c src/ash_tool.c
    src/ash_self.c)
# acuens/pack's sources that have no operating system in them, as they are; src/ash_dep.h ties their loose ends
PACK_SRC=("$DEP/src/apk_util.c" "$DEP/src/apk_hash.c" "$DEP/src/apk_deflate.c" "$DEP/src/apk_zstd.c")
PACK_FLAGS=(-include src/ash_dep.h "-I$DEP/src")
# _FORTIFY_SOURCE calls functions the sanitizers do not know: with __longjmp_chk TSan takes every call that was left for one still under way
SAN=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all -U_FORTIFY_SOURCE)
TSAN=(-O1 -g -fno-omit-frame-pointer -fsanitize=thread -U_FORTIFY_SOURCE)
TRAP=(-O1 -g -fsanitize=undefined -fsanitize-trap=all)

die() { echo "build.sh: $*" >&2; exit 1; }

case "$(uname -s)" in
    MINGW* | MSYS* | CYGWIN*) OS=windows EXE=.exe ;;
    Darwin) OS=macos EXE='' ;;
    Linux) OS=linux EXE='' ;;
    *) die "unsupported system $(uname -s)" ;;
esac
CLI=build/acuens-sh$EXE
LIB=build/libacuens_sh.a
LIB_PACK=build/libacuens_pack.a

find_python() {
    local c
    for c in "${PYTHON:-}" .venv/bin/python .venv/Scripts/python.exe python3 python; do
        [ -n "$c" ] || continue
        # a python on PATH can be a stub that does not start: run it
        if command -v "$c" >/dev/null 2>&1 && "$c" -c 'import sys; sys.exit(sys.version_info < (3, 8))' >/dev/null 2>&1; then
            echo "$c"
            return 0
        fi
    done
    return 1
}

compiler() {
    local cc=${CC:-cc}
    if [ "$OS" = windows ]; then
        cc=${CC:-gcc}
        "$cc" -dumpmachine 2>/dev/null | grep -Eq 'mingw|windows-gnu' ||
            die "on Windows, CC must be a MinGW-w64 gcc or clang (got $("$cc" -dumpmachine 2>&1))"
    fi
    echo "$cc"
}

# a compiler for this machine's programs, as compiler() requires of CC: on Windows a MinGW-w64
# target, never the MSVC-target clang.exe a hosted runner may have on PATH (other headers and CRT)
is_host_cc() {
    command -v "$1" >/dev/null 2>&1 || return 1
    [ "$OS" != windows ] || "$1" -dumpmachine 2>/dev/null | grep -Eq 'mingw|windows-gnu'
}

is_clang() {
    local defs
    # read whole before matching: no `| grep -q` under pipefail
    defs=$("$1" -dM -E -x c - </dev/null 2>/dev/null || true)
    case $defs in *__clang__*) return 0 ;; *) return 1 ;; esac
}

# ------------------------------------------------------------------ deps.lock

lock_get() { sed -n "s/^$1 //p" deps.lock | head -n 1; }

sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1 | tr -d '\\*'
    elif command -v shasum >/dev/null 2>&1; then shasum -a 256 "$1" | cut -d' ' -f1
    else die "no sha256sum or shasum"; fi
}

lock_files() { sed -n 's/^file [0-9a-f]\{64\} //p' deps.lock; }

# every locked file under dir has its locked SHA-256: 0, else 1 (the first difference on stderr)
verify_tree() {
    local dir=$1 kind sha path got n=0
    while read -r kind sha path; do
        [ "$kind" = file ] || continue
        if [ ! -f "$dir/$path" ]; then echo "deps: $path missing" >&2; return 1; fi
        got=$(sha256_of "$dir/$path")
        if [ "$got" != "$sha" ]; then echo "deps: $path has SHA-256 $got, deps.lock says $sha" >&2; return 1; fi
        n=$((n + 1))
    done <deps.lock
    [ "$n" -gt 0 ] || { echo "deps: deps.lock lists no file" >&2; return 1; }
}

copy_tree() {
    local from=$1 path
    rm -rf "$DEP"
    mkdir -p "$DEP"
    for path in $(lock_files); do
        mkdir -p "$DEP/$(dirname "$path")"
        cp "$from/$path" "$DEP/$path"
    done
}

download() { # url file
    local curl=${CURL:-curl}
    command -v "$curl" >/dev/null 2>&1 || die "deps: no curl to fetch $1 (set ACUENS_PACK_DIR to a local acuens/pack)"
    "$curl" --proto '=https' -fsSL --retry 3 --limit-rate 2M -o "$2" "$1"
}

deps() {
    local n ver url want got tmp
    n=$(lock_files | wc -l | tr -d ' ')
    ver=$(lock_get version)
    [ -n "$ver" ] && [ "$(lock_get repo)" = acuens/pack ] || die "deps.lock: no acuens/pack version"
    if [ -n "${ACUENS_PACK_DIR:-}" ]; then
        verify_tree "$ACUENS_PACK_DIR" || die "deps: ACUENS_PACK_DIR is not acuens/pack $ver as deps.lock pins it"
        # what is in the cache and right stays: another build may be reading it
        verify_tree "$DEP" 2>/dev/null || copy_tree "$ACUENS_PACK_DIR"
        verify_tree "$DEP" || die "deps: the copy in $DEP does not verify"
        echo "deps: acuens/pack $ver from ACUENS_PACK_DIR, $n files verified against deps.lock, cached in $DEP"
        return 0
    fi
    if [ -d "$DEP" ] && verify_tree "$DEP" 2>/dev/null; then
        echo "deps: acuens/pack $ver from the cache $DEP, $n files verified against deps.lock"
        return 0
    fi
    url=$(lock_get url)
    want=$(lock_get tarball_sha256)
    [ "${#want}" = 64 ] || die "deps: deps.lock has no tarball_sha256 yet: ./build.sh update-deps $(lock_get tag) once that release is published, or set ACUENS_PACK_DIR to a local acuens/pack"
    tmp=build/_deps/fetch
    rm -rf "$tmp"
    mkdir -p "$tmp"
    download "$url" "$tmp/src.tar.gz" || die "deps: cannot fetch $url (set ACUENS_PACK_DIR to a local acuens/pack)"
    got=$(sha256_of "$tmp/src.tar.gz")
    [ "$got" = "$want" ] || die "deps: the tarball has SHA-256 $got, deps.lock says $want"
    tar -xzf "$tmp/src.tar.gz" -C "$tmp"
    verify_tree "$tmp/acuens-pack-$(lock_get tag)" || die "deps: the tarball's files do not match deps.lock"
    copy_tree "$tmp/acuens-pack-$(lock_get tag)"
    rm -rf "$tmp"
    verify_tree "$DEP" || die "deps: the copy in $DEP does not verify"
    echo "deps: acuens/pack $ver fetched from $url (tarball SHA-256 checked), $n files verified against deps.lock"
}

update_deps() {
    local tag=${1:-} py base tmp sha commit path
    [[ $tag =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "update-deps: give a tag, vMAJOR.MINOR.PATCH"
    py=$(find_python) || die "update-deps: needs Python 3.8+"
    base="https://github.com/acuens/pack/releases/download/$tag"
    tmp=build/_deps/update
    rm -rf "$tmp"
    mkdir -p "$tmp"
    download "$base/acuens-pack-$tag-source.tar.gz" "$tmp/src.tar.gz" || die "update-deps: cannot fetch the $tag tarball"
    download "$base/acuens-release.json" "$tmp/release.json" || die "update-deps: cannot fetch acuens-release.json of $tag"
    sha=$(sha256_of "$tmp/src.tar.gz")
    commit=$("$py" -I -c 'import json,sys; m=json.load(open(sys.argv[1])); a=[x for x in m["artifacts"] if x["kind"]=="source"]
assert m["tag"]==sys.argv[2] and a and a[0]["sha256"]==sys.argv[3], "the release does not list this tarball"
print(m["commit"])' "$tmp/release.json" "$tag" "$sha") || die "update-deps: acuens-release.json does not vouch for the tarball"
    tar -xzf "$tmp/src.tar.gz" -C "$tmp"
    if [ "$tag" = "$(lock_get tag)" ]; then # the same version: its files are locked already and may not change
        verify_tree "$tmp/acuens-pack-$tag" || die "update-deps: the published $tag is not the one deps.lock pins"
    fi
    {
        sed -n '1,2p' deps.lock
        echo "repo acuens/pack"
        echo "version ${tag#v}"
        echo "tag $tag"
        echo "commit $commit"
        echo "url $base/acuens-pack-$tag-source.tar.gz"
        echo "tarball_sha256 $sha"
        for path in $(lock_files); do
            [ -f "$tmp/acuens-pack-$tag/$path" ] || die "update-deps: $tag has no $path"
            echo "file $(sha256_of "$tmp/acuens-pack-$tag/$path") $path"
        done
    } >"$tmp/deps.lock"
    sed "s/acuens-pack-v[0-9][0-9.]*/acuens-pack-$tag/g" "$tmp/deps.lock" >deps.lock
    rm -rf "$tmp" "$DEP"
    sed "s/acuens-pack-v[0-9][0-9.]*/acuens-pack-$tag/g" build.sh >build/build.sh.new
    cat build/build.sh.new >build.sh # keeps the file's mode
    rm -f build/build.sh.new
    echo "update-deps: deps.lock now pins acuens/pack $tag ($commit); run ./build.sh deps"
    exit 0 # this script has changed under the shell that reads it
}

need_deps() {
    if [ -n "${ACUENS_PACK_DIR:-}" ] || ! verify_tree "$DEP" >/dev/null 2>&1; then deps; fi
}

# ------------------------------------------------------------------ flags

# code generation for size. Each of these was measured on this code: what moves values out of loops, copies tails or
# inlines makes it larger. Speed is made by the algorithms; ./build.sh bench has the gates.
CALLED_ONCE=inline-threshold=-13500 # LLVM: what is called in one place only goes there when it is small, nothing else does
size_flags() {
    if is_clang "$1"; then
        echo -Oz -fno-jump-tables -mllvm -$CALLED_ONCE -Wno-unused-command-line-argument -fno-vectorize -fno-slp-vectorize
    else
        echo -Oz -fno-jump-tables -fno-ipa-cp -fno-caller-saves -fno-tree-dominator-opts -fno-tree-loop-im -fno-tree-sra \
            -fno-inline-functions-called-once -fno-optimize-sibling-calls -fno-move-loop-invariants -fno-shrink-wrap \
            -fno-gcse -fno-tree-tail-merge -fno-ipa-modref -fno-tree-forwprop -fno-tree-vrp -fno-tree-scev-cprop \
            -fno-tree-loop-optimize
    fi
}
# the same for LLVM's back end, which runs in the linker
llvm_flags() {
    local f
    for f in enable-machine-outliner=always disable-machine-licm disable-lsr enable-gvn-memdep=false tail-merge-size=1 \
        enable-pre=false two-entry-phi-node-folding-threshold=2 disable-block-placement split-spill-mode=size \
        disable-machine-cse enable-merge-functions addr-sink-using-gep=false greedy-reverse-local-assignment \
        outliner-benefit-threshold=2 $CALLED_ONCE; do
        printf ' -Wl,-mllvm,-%s' "$f"
    done
}

# objects of the library and the tests: position-independent and hardened where it matters
target_flags() {
    case $OS in
        # No _GNU_SOURCE anywhere: glibc 2.38+ would redirect symbols past GLIBC_2.34. -U first:
        # some distributions' gcc already define _FORTIFY_SOURCE=3.
        linux) echo -fPIE -fstack-protector -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2 ;;
        macos) echo "-mmacosx-version-min=$MACOS_MIN" -fstack-protector ;;
        # No -fstack-protector on Windows: MinGW's libssp imports ADVAPI32.
        windows) ;;
    esac
}

# compiling the program: link-time optimization, no unwind tables (C without exceptions; longjmp is used without them)
cli_flags() {
    echo -flto -fno-asynchronous-unwind-tables -fno-unwind-tables
    if [ "$OS" != macos ] && ! is_clang "$1"; then echo -flto-partition=one; fi
    if [ "$OS" = linux ]; then echo -fno-plt; fi # everything is bound at the start anyway (-z now)
}

# linking anything: threads on Linux; on Windows the static runtime pieces and the main thread's stack
base_link() {
    case $OS in
        linux) echo -pie -pthread ;;
        macos) ;;
        windows) echo "-static -Wl,--stack,4194304" ;;
    esac
}

# CC FLAGS MORE...: the flags, and as many of the others as this linker takes. Linkers differ; the audit has the size gate
fitting() {
    local cc=$1 out=$2 flag probe=build/link_probe
    shift 2
    mkdir -p build
    echo 'int main(void) { return 0; }' >$probe.c
    # shellcheck disable=SC2086
    if "$cc" $(target_flags) -flto $out "$@" -o "$probe$EXE" $probe.c >/dev/null 2>&1; then
        out="$out $*"
    else
        for flag in "$@"; do
            # shellcheck disable=SC2086
            if "$cc" $(target_flags) -flto $out "$flag" -o "$probe$EXE" $probe.c >/dev/null 2>&1; then out="$out $flag"; fi
        done
    fi
    rm -f "$probe$EXE" $probe.c
    echo "$out"
}

# linking the program: KERNEL32 and the UCRT only on Windows; PIE, RELRO, BIND_NOW and no
# executable stack on Linux
cli_link() {
    local cc=$1 out
    case $OS in
        linux)
            out="$(base_link) -s -Wl,--gc-sections -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack -Wl,-z,noseparate-code -Wl,--hash-style=gnu -Wl,--build-id=none"
            # shellcheck disable=SC2046
            if is_clang "$cc"; then fitting "$cc" "$out -fuse-ld=lld" $(llvm_flags); else echo "$out"; fi ;;
        # it maps a program in pages of 16 KiB, so a segment with a few bytes too many costs a whole one: the constants go
        # where there is room, into the segment that is read-only once the program has started
        # shellcheck disable=SC2046
        macos) fitting "$cc" -Wl,-dead_strip -Wl,-fixup_chains -Wl,-rename_section,__TEXT,__const,__DATA_CONST,__const $(llvm_flags) -Wl,-mllvm,-homogeneous-prolog-epilog ;;
        windows)
            out="$(base_link) -s -Wl,--gc-sections -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va -Wl,--disable-auto-import"
            # a section takes 512 bytes at least: the three small read-only ones go where the constants are
            # shellcheck disable=SC2046
            if is_clang "$cc"; then fitting "$cc" "$out -fuse-ld=lld" $(llvm_flags) -Wl,-Xlink=-merge:.{pdata,tls,eh_frame}=.rdata; else echo "$out"; fi ;;
    esac
}

cli_max() {
    case $OS in
        windows) if is_clang "$1"; then echo $MAX_WIN_CLANG; else echo $MAX_WIN_GCC; fi ;;
        linux) if is_clang "$1"; then echo $MAX_LINUX_CLANG; else echo $MAX_LINUX_GCC; fi ;;
        macos) echo $MAX_MACOS ;;
    esac
}

archiver() {
    local ar=${AR:-ar}
    command -v "$ar" >/dev/null 2>&1 || ar=llvm-ar
    command -v "$ar" >/dev/null 2>&1 || die "no archiver (set AR)"
    echo "$ar"
}

# ------------------------------------------------------------------ build

# how many compilers side by side; ./build.sh test starts five sets of them at once
JOBS=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)

# sources into dir/*.o, $JOBS at a time: compiler dir flags... -- sources...
objects() {
    local cc=$1 dir=$2 flags=() src k i pids="" pid bad=0
    shift 2
    while [ "$1" != -- ]; do flags+=("$1"); shift; done
    shift
    mkdir -p "$dir"
    for ((k = 0; k < JOBS; k++)); do
        (
            i=0
            for src in "$@"; do
                if [ $((i++ % JOBS)) = "$k" ]; then object "$cc" "$dir" "$src" ${flags[@]+"${flags[@]}"} || exit 1; fi
            done
        ) &
        pids="$pids $!"
    done
    for pid in $pids; do wait "$pid" || bad=1; done
    [ "$bad" = 0 ]
}
object() { # compiler dir source flags...
    local cc=$1 dir=$2 src=$3 small=-UASH_SMALL
    shift 3
    case $src in
        "$DEP"/*)
            case $src in */apk_hash.c) small=-DASH_SMALL ;; esac # the small tables for CRC-32
            set -- "${PACK_FLAGS[@]}" "$small" "$@" ;;
    esac
    "$cc" "${WARN[@]}" "$@" -c -o "$dir/$(basename "${src%.c}").o" "$src"
}

# a program of the library, acuens/pack and main.c: compiler out main.c "link flags" compile flags...
program() {
    local cc=$1 out=$2 main=$3 link=$4 dir=$2.obj src objs=()
    shift 4
    rm -rf "$dir"
    objects "$cc" "$dir" ${1+"$@"} -- "${LIB_SRC[@]}" "${PACK_SRC[@]}" "$main" || return 1
    for src in "${LIB_SRC[@]}" "${PACK_SRC[@]}" "$main"; do objs+=("$dir/$(basename "${src%.c}").o"); done
    # plain flags without spaces: split on purpose
    # shellcheck disable=SC2086
    "$cc" -std=c99 -O2 -ffp-contract=off ${1+"$@"} -o "$out" "${objs[@]}" $link
}

build_cli() {
    local cc
    cc=$(compiler)
    mkdir -p build
    # shellcheck disable=SC2046
    program "$cc" "$CLI" src/ash_cli.c "$(cli_link "$cc")" $(size_flags "$cc") $(target_flags) $(cli_flags "$cc")
    if [ "$OS" = macos ]; then
        strip "$CLI"
        codesign --force --sign - "$CLI" # strip invalidates the ad-hoc signature Apple silicon requires
    fi
    echo "cli: $CLI $(wc -c <"$CLI" | tr -d ' ') bytes ($("$CLI" --version | head -n 1), acuens/pack $(lock_get version))"
}

build_lib() {
    local cc ar src extra=() objs=() packs=()
    cc=$(compiler)
    ar=$(archiver)
    # shellcheck disable=SC2207
    extra=($(size_flags "$cc") $(target_flags) -ffunction-sections)
    rm -rf build/obj "$LIB" "$LIB_PACK"
    objects "$cc" build/obj "${extra[@]}" -- "${LIB_SRC[@]}" "${PACK_SRC[@]}" || die "build: a library source does not compile"
    for src in "${LIB_SRC[@]}"; do objs+=("build/obj/$(basename "${src%.c}").o"); done
    for src in "${PACK_SRC[@]}"; do packs+=("build/obj/$(basename "${src%.c}").o"); done
    "$ar" rcs "$LIB" "${objs[@]}"
    "$ar" rcs "$LIB_PACK" "${packs[@]}"
    echo "lib: $LIB $(wc -c <"$LIB" | tr -d ' ') bytes, ${#objs[@]} objects; $LIB_PACK $(wc -c <"$LIB_PACK" | tr -d ' ') bytes, ${#packs[@]} objects"
}

build() {
    build_cli
    build_lib
}

# ------------------------------------------------------------------ tests

sanitizer_works() {
    local cc=$1 probe=build/san_probe_$2
    shift 2
    rm -f "$probe$EXE" # another compiler may have left one
    echo 'int main(void){return 0;}' >"$probe.c"
    "$cc" "$@" -o "$probe$EXE" "$probe.c" >/dev/null 2>&1 && "./$probe$EXE"
}

# the other compiler of this machine, for the GCC-against-Clang check
other_compiler() {
    local cc c
    cc=$(compiler)
    if is_clang "$cc"; then
        for c in gcc cc; do if is_host_cc "$c" && ! is_clang "$c"; then echo "$c"; return 0; fi; done
    else
        if is_host_cc clang && is_clang clang; then echo clang; return 0; fi
    fi
    return 1
}

# a clang for this machine's programs
host_clang() {
    local c
    for c in "${CC:-}" clang; do
        if [ -n "$c" ] && is_host_cc "$c" && is_clang "$c"; then echo "$c"; return 0; fi
    done
    return 1
}

# test_sh with every allocation counted; extra flags follow
unit_program() {
    local cc=$1 out=$2
    shift 2
    # shellcheck disable=SC2046
    program "$cc" "$out" test/test_sh.c "$(base_link)" $(target_flags) ${1+"$@"} -DASH_TRACK_ALLOC
}

test_unit() {
    local cc src objs=()
    cc=$(compiler)
    unit_program "$cc" "build/test_sh$EXE"
    "./build/test_sh$EXE"
    build_lib
    # the public header alone, no include path to acuens/pack
    # shellcheck disable=SC2046
    "$cc" -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Iinclude -o "build/embed_test$EXE" test/embed_test.c -Lbuild -lacuens_sh -lacuens_pack $([ "$OS" = linux ] && echo -pthread)
    "./build/embed_test$EXE"
    # without acuens/pack: no gzip, zstd, blake3sum and crc32, and nothing of it needed
    rm -rf build/obj-nopack
    objects "$cc" build/obj-nopack -DASH_NO_PACK -- "${LIB_SRC[@]}" src/ash_cli.c
    for src in "${LIB_SRC[@]}" src/ash_cli.c; do objs+=("build/obj-nopack/$(basename "${src%.c}").o"); done
    # shellcheck disable=SC2046
    "$cc" -o "build/acuens-sh-nopack$EXE" "${objs[@]}" $(base_link)
    [ "$("./build/acuens-sh-nopack$EXE" -c 'echo hi | sha256sum | cut -c1-8; PATH=/none; gzip 2>/dev/null; echo $?')" = "98ea6e4f
127" ] || die "test: the build without acuens/pack does not work"
    echo "no_pack: the shell builds and runs with -DASH_NO_PACK and without acuens/pack"
}

# what a run that failed has said: the first 80 lines and the last 30, or all of up to 110. Of what is between them the
# lines that are not in the depth of a stack: a second thread's part of a report may start there
show_log() {
    awk -v n="$(wc -l <"$1")" 'n <= 110 || NR <= 80 || NR > n - 30 { print; cut = 0; next }
        ($1 !~ /^#[0-9]+$/ || substr($1, 2) + 0 < 12) && ++k <= 120 { print; cut = 0; next }
        !cut++ { print "    [...]" }' "$1"
}

# test_sh from compiler cc with a sanitizer's flags, built and run
sanitized() {
    local cc=$1 kind=$2 out=build/test_sh_$2 rc=0 part parts=("")
    shift 2
    unit_program "$cc" "$out$EXE" "$@"
    # TSan's memory only grows: the parts that take most of it get a process of their own
    if [ "$kind" = tsan ]; then parts=("not limits jq awk interrupted memory memory_term" limits "jq awk" interrupted "memory memory_term"); fi
    for part in "${parts[@]}"; do
        # shellcheck disable=SC2086
        ${RUN:-} "./$out$EXE" $part >"$out.log" 2>&1 || rc=$?
        if [ "$rc" != 0 ]; then show_log "$out.log"; echo "test_sh ($kind) $part: exit code $rc"; return 1; fi
        echo "$kind: $(tail -n 1 "$out.log")${part:+ ($part)}"
    done
}

# the program with a sanitizer against every script of test/cases
sanitized_cli() {
    local cc=$1 kind=$2 py out=build/acuens-sh-$2 rc=0
    shift 2
    py=$(find_python) || die "test: needs Python 3.8+ (set PYTHON)"
    # shellcheck disable=SC2046
    program "$cc" "$out" src/ash_cli.c "$(base_link)" $(target_flags) "$@"
    ${RUN:-} "$py" -I test/parity.py --sh "$out" --work "build/parity-$kind" --jobs 4 ${PARITY:-} >"$out.log" 2>&1 || rc=$?
    if [ "$rc" != 0 ]; then show_log "$out.log"; echo "scripts ($kind): exit code $rc"; return 1; fi
    echo "$kind: $(tail -n 1 "$out.log")"
}

test_sanitize() {
    local cc clang pids="" pid bad=0
    if [ "${SANITIZE:-1}" = 0 ]; then echo "sanitizers: skipped (SANITIZE=0)"; return 0; fi
    cc=$(compiler)
    mkdir -p build
    if clang=$(host_clang) && sanitizer_works "$clang" trap "${TRAP[@]}"; then
        sanitized "$clang" ubsan-trap "${TRAP[@]}" & pids="$pids $!"
    else
        echo "UBSan (trap): skipped (no clang for this host that builds -fsanitize-trap=all; on Windows a MinGW-w64 clang)"
    fi
    if [ "$OS" = linux ]; then
        sanitizer_works "$cc" asan -fsanitize=address,undefined ||
            die "test: the compiler cannot build with -fsanitize=address,undefined (SANITIZE=0 to skip)"
        export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1:quarantine_size_mb=16 UBSAN_OPTIONS=print_stacktrace=1 TSAN_OPTIONS=halt_on_error=1
        sanitized "$cc" asan "${SAN[@]}" & pids="$pids $!"
        sanitized_cli "$cc" asan "${SAN[@]}" & pids="$pids $!"
        for pid in $pids; do wait "$pid" || bad=1; done
        pids=""
        RUN=""
        # with many random bits in its addresses a kernel leaves TSan no room: then without them
        if ! sanitizer_works "$cc" tsan -fsanitize=thread && command -v setarch >/dev/null 2>&1; then RUN="setarch -R"; fi
        if [ -x build/san_probe_tsan ] && $RUN ./build/san_probe_tsan; then
            sanitized "$cc" tsan "${TSAN[@]}" & pids="$pids $!"
            sanitized_cli "$cc" tsan "${TSAN[@]}" & pids="$pids $!"
        else
            echo "TSan: skipped (the compiler or this kernel cannot run -fsanitize=thread)"
        fi
    fi
    for pid in $pids; do wait "$pid" || bad=1; done
    [ "$bad" = 0 ]
}

test_cli() {
    local py occ alt=""
    py=$(find_python) || die "test: needs Python 3.8+ (set PYTHON)"
    "$CLI" --selftest | tail -n 1
    # the same program from the other compiler, not optimized for size: its output must match byte for byte
    if occ=$(other_compiler); then
        # shellcheck disable=SC2046
        program "$occ" "build/acuens-sh-alt$EXE" src/ash_cli.c "$(base_link)" $(target_flags)
        alt="--cli2 build/acuens-sh-alt$EXE"
    else
        echo "acuens-sh-alt: skipped (no other compiler for this host; on Windows a MinGW-w64 one)"
    fi
    # shellcheck disable=SC2086
    "$py" -I test/cli_test.py --cli "$CLI" --work build/cli $alt
}

test_interop() {
    local py bad=0
    py=$(find_python) || die "test: needs Python 3.8+ (set PYTHON)"
    # shellcheck disable=SC2086
    "$py" -I test/interop_parity.py --cli "$CLI" --work build/interop --json build/interop.json || bad=1
    # shellcheck disable=SC2086
    "$py" -I test/parity.py --sh "$CLI" --work build/parity --json build/parity.json ${PARITY:-} || bad=1
    [ "$bad" = 0 ]
}

run_tests() {
    local part pids="" bad=0 pid
    mkdir -p build
    case ${1:-all} in
        unit) test_unit; return ;;
        sanitize) test_sanitize; return ;;
        cli) build_cli; test_cli; return ;;
        interop) build_cli; test_interop; return ;;
        all) ;;
        *) die "test: unknown part $1 (unit, sanitize, cli, interop, all)" ;;
    esac
    build_cli # never test a stale program
    # they share nothing but the program just built: side by side, each with its output in one piece
    JOBS=$(((JOBS + 1) / 2))
    for part in unit sanitize cli interop; do
        ("test_$part") >"build/test-$part.log" 2>&1 &
        pids="$pids $!:$part"
    done
    for pid in $pids; do
        part=${pid#*:}
        if wait "${pid%%:*}"; then echo "--- test $part: PASS"; else echo "--- test $part: FAIL"; bad=1; fi
        cat "build/test-$part.log"
    done
    [ "$bad" = 0 ] || die "test: failures above"
}

# DRIVER.c has main() and calls ac_fuzz_target(); it brings its own coverage hooks
fuzz() {
    local clang driver=${1:-} src objs=() out=build/fuzz_sh
    [ -f "$driver" ] || die "fuzz: give the C file of a driver that calls int ac_fuzz_target(const uint8_t *, size_t)"
    shift
    clang=$(host_clang) || die "fuzz: needs clang"
    rm -rf "$out.obj"
    objects "$clang" "$out.obj" "${SAN[@]}" -fsanitize=float-cast-overflow -fsanitize-coverage=trace-pc-guard -DASH_TRACK_ALLOC -- "${LIB_SRC[@]}" "${PACK_SRC[@]}" test/fuzz_entry.c
    for src in "${LIB_SRC[@]}" "${PACK_SRC[@]}" test/fuzz_entry.c; do objs+=("$out.obj/$(basename "${src%.c}").o"); done
    # shellcheck disable=SC2046
    "$clang" -std=c99 "${SAN[@]}" -o "$out$EXE" "$driver" "${objs[@]}" $(base_link)
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 "./$out$EXE" ${1+"$@"}
}

bench() {
    local text
    text=$("$CLI" --bench)
    echo "$text"
    case $text in
        *"all gates met"*) ;;
        *) [ "${BENCH_GATE:-1}" = 0 ] || die "bench: a gate was missed (BENCH_GATE=0 on a shared machine)" ;;
    esac
}

# ------------------------------------------------------------------ ARM64, audit

# macOS: everything but ash_os.c compiles for it without its SDK, given the few declarations it needs, and the
# library has no global symbol that is not ours
macho_check() {
    local c=$1 d=build/macho ar py src srcs=() objs=()
    rm -rf "$d"
    mkdir -p "$d/include"
    echo '#include <stddef.h>
void *memcpy(void *, const void *, size_t); void *memmove(void *, const void *, size_t); void *memset(void *, int, size_t);
void *memchr(const void *, int, size_t); int memcmp(const void *, const void *, size_t); size_t strlen(const char *);
int strcmp(const char *, const char *); int strncmp(const char *, const char *, size_t); char *strchr(const char *, int);
char *strrchr(const char *, int); char *strstr(const char *, const char *); char *strcpy(char *, const char *);
size_t strspn(const char *, const char *); size_t strcspn(const char *, const char *); char *strpbrk(const char *, const char *);' >"$d/include/string.h"
    echo '#include <stddef.h>
void *malloc(size_t); void *realloc(void *, size_t); void free(void *); void abort(void);' >"$d/include/stdlib.h"
    echo 'typedef int jmp_buf[48]; int _setjmp(jmp_buf); void _longjmp(jmp_buf, int) __attribute__((noreturn));' >"$d/include/setjmp.h"
    echo 'typedef struct { long a[8]; } pthread_mutex_t; typedef struct { long a[6]; } pthread_cond_t;' >"$d/include/pthread.h"
    for src in "${LIB_SRC[@]}"; do
        [ "$src" = src/ash_os.c ] || { srcs+=("$src"); objs+=("$d/$(basename "${src%.c}").o"); }
    done
    objects "$c" "$d" "--target=arm64-apple-macos$MACOS_MIN" -ffreestanding -isystem "$d/include" -- "${srcs[@]}" || die "audit: a source does not compile for macOS on ARM64"
    ar=$(command -v llvm-ar || archiver)
    "$ar" rcs "$d/libacuens_sh.a" "${objs[@]}"
    py=$(find_python) || die "audit: needs Python 3.8+"
    "$py" -I test/audit.py --macho "$d/libacuens_sh.a"
}

# ARM64: the sources compile for Windows on ARM (Clang, -Werror), the same C as everywhere. Without
# an aarch64 sysroot the MinGW CRT headers next to clang serve: they are the same for both CPUs.
# The probe includes windows.h: a Linux clang finds some stdlib.h but no Windows header.
arm64_check() {
    local c d inc="" sys=() to
    for c in clang "${CC:-}"; do
        [ -n "$c" ] && command -v "$c" >/dev/null 2>&1 && is_clang "$c" || continue
        if ! echo '#include <windows.h>' | "$c" --target=aarch64-w64-mingw32 -x c -fsyntax-only - >/dev/null 2>&1; then
            d=$(dirname "$(command -v "$c")")
            for inc in "$d/../aarch64-w64-mingw32/include" "$d/../include" "$d/../x86_64-w64-mingw32/include" /usr/x86_64-w64-mingw32/include; do
                [ -f "$inc/windows.h" ] && break
            done
            [ -f "$inc/windows.h" ] || { echo "audit arm64: skipped (no MinGW headers for clang)"; return 0; }
            if command -v cygpath >/dev/null 2>&1; then inc=$(cygpath -m "$inc"); fi
            sys=(-isystem "$inc")
        fi
        to=("$c" --target=aarch64-w64-mingw32 ${sys[@]+"${sys[@]}"} "${WARN[@]}" -fsyntax-only)
        "${to[@]}" "${LIB_SRC[@]}" src/ash_cli.c test/embed_test.c test/fuzz_entry.c
        "${to[@]}" "${PACK_FLAGS[@]}" "${PACK_SRC[@]}"
        "${to[@]}" -DASH_TRACK_ALLOC test/test_sh.c
        echo "audit arm64: ${#LIB_SRC[@]} library sources, acuens/pack's ${#PACK_SRC[@]}, the CLI and the tests compile for aarch64-w64-mingw32 with -Werror"
        macho_check "$c"
        return 0
    done
    echo "audit arm64: skipped (no clang)"
}

audit() {
    local py
    py=$(find_python) || die "audit: needs Python 3.8+"
    case ${1:-all} in
        binaries)
            [ -x "$CLI" ] || build_cli
            [ -f "$LIB" ] || build_lib
            "$py" -I test/audit.py --binaries build --os "$OS" --cli-max "$(cli_max "$(compiler)")" --glibc-max "$GLIBC_MAX" ;;
        source) "$py" -I test/audit.py --source . ;;
        deps) "$py" -I test/audit.py --deps . ;;
        workflows) "$py" -I test/audit.py --workflows .github/workflows ;;
        privacy)
            if [ "${AUDIT_IDENTITY:-1}" = 0 ]; then "$py" -I test/audit.py --privacy . --any-author
            else "$py" -I test/audit.py --privacy .; fi ;;
        arm64) arm64_check ;;
        all)
            audit binaries
            "$py" -I test/audit.py --source . --deps . --workflows .github/workflows
            audit privacy
            arm64_check
            echo "audit: all gates PASS" ;;
        *) die "audit: unknown part $1 (binaries, source, deps, workflows, privacy, arm64, all)" ;;
    esac
}

case ${1:-all} in
    deps) deps ;;
    update-deps) update_deps "${2:-}" ;;
    build) need_deps; build ;;
    test) need_deps; run_tests "${2:-all}" ;;
    fuzz) need_deps; shift; fuzz ${1+"$@"} ;;
    bench) need_deps; [ -x "$CLI" ] || build_cli; bench ;;
    audit) need_deps; audit "${2:-all}" ;;
    all) deps; build; run_tests; bench; audit all ;;
    *) die "unknown command $1 (deps, update-deps, build, test, fuzz, bench, audit)" ;;
esac
