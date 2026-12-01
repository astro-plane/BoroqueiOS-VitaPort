/* Import resolution: real shims where the ABI matches, logging stubs everywhere else. */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include "macho.h"
#include "binds_gen.h"
#include "stubs_gen.h"

int missing_import(int idx) {
    /* GL / UIGraphics imports are tolerated for now (log once, return 0) so one run reveals many problems.
     * Everything else is fatal: log, then abort -> crash dump. */
    static unsigned char seen[N_IMPORTS];
    const char *n = import_names[idx];
    if (!strncmp(n, "_gl", 3) || !strncmp(n, "_UIGraphics", 11)) {
        if (!seen[idx]) { seen[idx] = 1; fprintf(stderr, "[stub] first call: %s\n", n); fflush(stderr); }
        return 0;
    }
    fprintf(stderr, "[baroque] UNIMPLEMENTED import called: %s (%s)\n", n, import_cats[idx]);
    fflush(stderr);
    abort();
    return 0;
}

/* --- C++ runtime (Apple libstdc++ 4.2 ABI, only what the engine imports) --- */
#include <stdint.h>
#include <pthread.h>
/* qsort with a guest comparator: newlib's qsort may keep values in r9 across compar calls, and r9 is scratch for the
 * guest (iOS ABI), so every compare goes through guest_call2 (saves r9). */
extern int guest_call2(void *fn, uintptr_t a, uintptr_t b);
static void *g_qs_fn; static pthread_mutex_t g_qs_mx = PTHREAD_MUTEX_INITIALIZER;
static int qs_cmp(const void *a, const void *b) { return guest_call2(g_qs_fn, (uintptr_t)a, (uintptr_t)b); }
static void w_qsort(void *base, size_t n, size_t sz, int (*cmp)(const void *, const void *)) {
    pthread_mutex_lock(&g_qs_mx); void *prev = g_qs_fn; g_qs_fn = (void *)cmp; qsort(base, n, sz, qs_cmp); g_qs_fn = prev; pthread_mutex_unlock(&g_qs_mx);
}
static void *shim_new(unsigned n)      { return malloc(n); }
static void  shim_delete(void *p)      { free(p); }
static int   shim_cxa_atexit(void (*f)(void *), void *a, void *d) { (void)f; (void)a; (void)d; return 0; }
static int   shim_guard_acquire(char *g) { if (*g) return 0; return 1; }   /* ARM EABI guard: byte 0 */
static void  shim_guard_release(char *g) { *g = 1; }
static void  shim_noop(void) {}
static void  shim_pure_virtual(void) { abort(); }

typedef struct { const char *name; void *fn; } shim_t;
static const shim_t shims[] = {
    /* libc: plain-pointer/int signatures are ABI-identical */
    {"_malloc", malloc}, {"_free", free}, {"_calloc", calloc}, {"_realloc", realloc},
    {"_memcpy", memcpy}, {"_memmove", memmove}, {"_memset", memset}, {"_memcmp", memcmp},
    {"_strlen", strlen}, {"_strcmp", strcmp}, {"_strncmp", strncmp}, {"_strcpy", strcpy}, {"_strncpy", strncpy},
    {"_strcat", strcat}, {"_strncat", strncat}, {"_strchr", strchr}, {"_strrchr", strrchr}, {"_strstr", strstr},
    {"_atoi", atoi}, {"_qsort", w_qsort}, {"_abort", abort}, {"_exit", exit},
    /* C++ */
    {"__Znwm", shim_new}, {"__Znam", shim_new}, {"__ZdlPv", shim_delete}, {"__ZdaPv", shim_delete},
    {"___cxa_atexit", shim_cxa_atexit}, {"___cxa_guard_acquire", shim_guard_acquire},
    {"___cxa_guard_release", shim_guard_release}, {"___cxa_pure_virtual", shim_pure_virtual},
    {"__ZNSt8ios_base4InitC1Ev", shim_noop}, {"__ZNSt8ios_base4InitD1Ev", shim_noop},
    /* TODO (needs wrappers, see NOTES.md):
     *  - float-arg functions (sinf, cosf, powf, glClearColor, ...): iOS armv7 is softfp
     *  - pthread_*, sem_*: iOS struct sizes differ (pthread_mutex_t = 44 bytes on iOS armv7)
     *  - stdio FILE*: iOS FILE layout differs; ___stdoutp/___stderrp are data symbols
     *  - std::basic_ifstream/ofstream: game allocates the object; treat storage as opaque + FILE*
     *  - all GLES1 calls -> vitaGL (+ OES_matrix_palette emulation)
     */
};

extern void *libc_shim_lookup(const char *);
extern void *libc_data_lookup(const char *);
void *shim_lookup(const char *name) {
    void *l = libc_shim_lookup(name); if (l) return l;
    for (size_t i = 0; i < sizeof shims / sizeof *shims; i++) if (!strcmp(shims[i].name, name)) return shims[i].fn;
    return NULL;
}
void *shim_for_import(int idx) {
    void *f = shim_lookup(import_names[idx]);
    return f ? f : stub_table[idx];
}

uint32_t shim_resolve(int idx) {
    if (import_is_data[idx]) return (uint32_t)(uintptr_t)libc_data_lookup(import_names[idx]);
    return (uint32_t)(uintptr_t)shim_for_import(idx);
}
