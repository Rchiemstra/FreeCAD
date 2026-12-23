/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Helgrind view of C and C++ atomics.
 *
 * Helgrind understands pthread locks, conditions and semaphores. It does not
 * understand atomic acquire/release, so every std::atomic flag, shared_ptr
 * count, std::future state and stop_token handoff in FreeCAD looked like a
 * race (pipeline 1328: 602 errors in App_tests_run alone).
 *
 * The debug variant is built with -fno-inline-atomics and linked with
 * -latomic, so every atomic operation in FreeCAD code (and in the libstdc++
 * templates FreeCAD instantiates) calls libatomic's __atomic_* functions.
 * freecad-valgrind.sh preloads this library for Helgrind only. It defines
 * those functions and:
 *
 *   - turns off race checking on the atomic object itself. A plain access
 *     to an atomic is ThreadSanitizer's job. Without this, libstdc++'s
 *     shared_ptr fast path (a plain store after an acquire load of both
 *     counts) races the other owner's decrement;
 *   - annotates a happens-before edge before a release (or stronger) store;
 *   - performs the operation as seq_cst, a store as an exchange (Helgrind
 *     treats a locked instruction as a read, so two atomic operations on one
 *     object never race with each other);
 *   - annotates a happens-after edge after an acquire (or stronger) load.
 *
 * Limits: precompiled code (Qt, Python, OCCT, Coin) keeps inline atomics and
 * stays invisible, as before. A failed compare-exchange still sends its
 * release edge, because the edge must be recorded before the store can be
 * seen; that can hide a race behind a failed CAS but never adds one. The
 * clean and defect controls in controls/helgrind_control.cpp prove both
 * directions on every run.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define Py_BUILD_CORE
#include <Python.h>
#if PY_MAJOR_VERSION != 3 || PY_MINOR_VERSION != 12
#error "hgatomic Python flag offsets require CPython 3.12 headers"
#endif
#include <internal/pycore_interp.h>
#include <internal/pycore_runtime.h>
#include <valgrind/helgrind.h>

/* CPython 3.12 accesses these flags with relaxed inline atomics, which
   Helgrind cannot recognize. Do not add synchronization edges, or exclude
   other Python memory. Controls that do not load Python need no exclusions. */
__attribute__((constructor)) static void untrack_python_flags(void)
{
    _PyRuntimeState* runtime = dlsym(RTLD_DEFAULT, "_PyRuntime");
    if (!runtime) {
        return;
    }
    const char* (*get_version)(void) = dlsym(RTLD_DEFAULT, "Py_GetVersion");
    const char* version = get_version ? get_version() : NULL;
    const size_t n = strlen(PY_VERSION);
    if (!version || strncmp(version, PY_VERSION, n) != 0 || version[n] != ' ') {
        fputs("hgatomic: Python runtime and headers do not match\n", stderr);
        _Exit(1);
    }
    VALGRIND_HG_DISABLE_CHECKING(&runtime->_main_interpreter.ceval.eval_breaker,
                                 sizeof(runtime->_main_interpreter.ceval.eval_breaker));
    VALGRIND_HG_DISABLE_CHECKING(&runtime->_main_interpreter.ceval.gil_drop_request,
                                 sizeof(runtime->_main_interpreter.ceval.gil_drop_request));
}

#define ORDER(m) ((m) & 0xffff)
#define ACQUIRES(m) (ORDER(m) == __ATOMIC_CONSUME || ORDER(m) == __ATOMIC_ACQUIRE \
                     || ORDER(m) == __ATOMIC_ACQ_REL || ORDER(m) == __ATOMIC_SEQ_CST)
#define RELEASES(m) (ORDER(m) == __ATOMIC_RELEASE || ORDER(m) == __ATOMIC_ACQ_REL \
                     || ORDER(m) == __ATOMIC_SEQ_CST)
#define UNTRACK(p, n) VALGRIND_HG_DISABLE_CHECKING(p, n)
#define BEFORE(p, m) do { if (RELEASES(m)) ANNOTATE_HAPPENS_BEFORE(p); } while (0)
#define AFTER(p, m) do { if (ACQUIRES(m)) ANNOTATE_HAPPENS_AFTER(p); } while (0)

/* Each function has a private C name and is bound to the libatomic symbol
   with an asm label. Naming it __atomic_load_4 directly would make the
   builtin inside it call itself. */
#define DEFINE_RMW(N, T, op)                                                   \
T hg_##op##_##N(volatile void* p, T v, int m) __asm__("__atomic_" #op "_" #N); \
T hg_##op##_##N(volatile void* p, T v, int m)                                  \
{                                                                              \
    UNTRACK(p, N);                                                             \
    BEFORE(p, m);                                                              \
    T r = __atomic_##op((volatile T*)p, v, __ATOMIC_SEQ_CST);                  \
    AFTER(p, m);                                                               \
    return r;                                                                  \
}

#define DEFINE_N(N, T)                                                         \
T hg_load_##N(const volatile void* p, int m) __asm__("__atomic_load_" #N);     \
T hg_load_##N(const volatile void* p, int m)                                   \
{                                                                              \
    UNTRACK(p, N);                                                             \
    T v = __atomic_load_n((const volatile T*)p, __ATOMIC_SEQ_CST);             \
    AFTER(p, m);                                                               \
    return v;                                                                  \
}                                                                              \
void hg_store_##N(volatile void* p, T v, int m) __asm__("__atomic_store_" #N); \
void hg_store_##N(volatile void* p, T v, int m)                                \
{                                                                              \
    UNTRACK(p, N);                                                             \
    BEFORE(p, m);                                                              \
    (void)__atomic_exchange_n((volatile T*)p, v, __ATOMIC_SEQ_CST);            \
}                                                                              \
T hg_exchange_##N(volatile void* p, T v, int m) __asm__("__atomic_exchange_" #N); \
T hg_exchange_##N(volatile void* p, T v, int m)                                \
{                                                                              \
    UNTRACK(p, N);                                                             \
    BEFORE(p, m);                                                              \
    T r = __atomic_exchange_n((volatile T*)p, v, __ATOMIC_SEQ_CST);            \
    AFTER(p, m);                                                               \
    return r;                                                                  \
}                                                                              \
bool hg_cas_##N(volatile void* p, void* e, T d, int s, int f)                  \
    __asm__("__atomic_compare_exchange_" #N);                                  \
bool hg_cas_##N(volatile void* p, void* e, T d, int s, int f)                  \
{                                                                              \
    UNTRACK(p, N);                                                             \
    BEFORE(p, s);                                                              \
    bool ok = __atomic_compare_exchange_n((volatile T*)p, (T*)e, d, false,     \
                                          __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); \
    if (ok) {                                                                  \
        AFTER(p, s);                                                           \
    }                                                                          \
    else {                                                                     \
        AFTER(p, f);                                                           \
    }                                                                          \
    return ok;                                                                 \
}                                                                              \
DEFINE_RMW(N, T, fetch_add)                                                    \
DEFINE_RMW(N, T, fetch_sub)                                                    \
DEFINE_RMW(N, T, fetch_and)                                                    \
DEFINE_RMW(N, T, fetch_or)                                                     \
DEFINE_RMW(N, T, fetch_xor)                                                    \
DEFINE_RMW(N, T, fetch_nand)                                                   \
DEFINE_RMW(N, T, add_fetch)                                                    \
DEFINE_RMW(N, T, sub_fetch)                                                    \
DEFINE_RMW(N, T, and_fetch)                                                    \
DEFINE_RMW(N, T, or_fetch)                                                     \
DEFINE_RMW(N, T, xor_fetch)                                                    \
DEFINE_RMW(N, T, nand_fetch)

DEFINE_N(1, uint8_t)
DEFINE_N(2, uint16_t)
DEFINE_N(4, uint32_t)
DEFINE_N(8, uint64_t)

bool hg_test_and_set(volatile void* p, int m) __asm__("__atomic_test_and_set");
bool hg_test_and_set(volatile void* p, int m)
{
    UNTRACK(p, 1);
    BEFORE(p, m);
    bool r = __atomic_test_and_set(p, __ATOMIC_SEQ_CST);
    AFTER(p, m);
    return r;
}
