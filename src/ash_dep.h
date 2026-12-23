/*
 * ash_dep.h - put in front (-include) of the four sources of acuens/pack that build.sh compiles from
 * build/_deps. They are used as they are; the one loose end, the allocator that the whole library has
 * in apk_os.c, is tied to the C library's by macros. The header is read first, so that its
 * declarations keep their meaning and only the calls behind it change. The tables for CRC-32 are the
 * ones the library has where size counts (ASH_SMALL, given for apk_hash.c alone), and what it wants
 * inlined at any price is left to the compiler's judgement.
 */
#ifndef ASH_DEP_H
#define ASH_DEP_H

#include <stdlib.h>
#ifdef ASH_TRACK_ALLOC /* tests: every allocation counted, or made to fail */
void *ash_i_alloc(size_t n);
void *ash_i_realloc(void *p, size_t n);
void ash_i_free(void *p);
#define apk_sys_malloc ash_i_alloc
#define apk_sys_realloc ash_i_realloc
#define apk_sys_free ash_i_free
#else
#define apk_sys_malloc malloc
#define apk_sys_realloc realloc
#define apk_sys_free free
#endif
#define always_inline
#ifdef ASH_SMALL
#define __wasm__ 1
#endif

#endif
