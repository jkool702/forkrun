/* mempolicy_eperm_shim.c — LD_PRELOAD shim: deny set_mempolicy with
 * EPERM via the libc syscall() entry point (FULLDRY pin-only arm).
 *
 * Effect: DPL executors keep node affinity (sched_setaffinity is not
 * intercepted) but set_mempolicy(MPOL_BIND) fails EPERM, taking the
 * engine's affinity-only degradation path (loudly attested:
 * mempolicy_ok=0, placement_degraded=true in the DPL report). This
 * isolates the SCHEDULING benefit of pinning from memory locality:
 *   locality   = aware - pin-only
 *   scheduling = pin-only - blind
 * Pattern adapted from python/tests/test_dpl_numa_blind.py (EPERM
 * degradation test). Build: gcc -shared -fPIC -O2 -o shim.so this.c -ldl
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <sys/syscall.h>

typedef long (*syscall_fn)(long, ...);
static syscall_fn real_syscall_fn;

long syscall(long n, ...) {
    if (n == SYS_set_mempolicy) { errno = EPERM; return -1; }
    if (!real_syscall_fn)
        real_syscall_fn = (syscall_fn)dlsym(RTLD_NEXT, "syscall");
    va_list ap;
    va_start(ap, n);
    unsigned long a1 = va_arg(ap, unsigned long);
    unsigned long a2 = va_arg(ap, unsigned long);
    unsigned long a3 = va_arg(ap, unsigned long);
    unsigned long a4 = va_arg(ap, unsigned long);
    unsigned long a5 = va_arg(ap, unsigned long);
    unsigned long a6 = va_arg(ap, unsigned long);
    va_end(ap);
    return real_syscall_fn(n, a1, a2, a3, a4, a5, a6);
}
