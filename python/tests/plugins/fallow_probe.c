/* Test-only LD_PRELOAD probe/fault injector for physical Fallow punches.
 * Logs every fallocate64/fallocate PUNCH_HOLE call to FALLOW_PROBE_LOG:
 *   call_index<TAB>offset<TAB>len<TAB>rc<TAB>errno
 * FALLOW_FAIL_FIRST=N fails the first N punch calls with ENOSPC; -1 fails all.
 * Non-punch fallocate calls pass straight through without logging.
 * FALLOW_FAKE_PAGESIZE=N makes sysconf(_SC_PAGESIZE) report N so the
 * base-page validation can be exercised on a 4 KiB-base-page host.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif

typedef int (*fallocate_fn)(int, int, off_t, off_t);
#if defined(__GLIBC__)
extern long __sysconf(int);
#endif
static fallocate_fn real_f64;
static fallocate_fn real_f32;
static int inited;
static int log_fd = -1;
static int fail_first;
static int calls;

static void probe_init(void) {
    if (inited) return;
    inited = 1;
    real_f64 = (fallocate_fn)dlsym(RTLD_NEXT, "fallocate64");
    real_f32 = (fallocate_fn)dlsym(RTLD_NEXT, "fallocate");
    const char *lp = getenv("FALLOW_PROBE_LOG");
    if (lp && lp[0]) log_fd = open(lp, O_WRONLY | O_CREAT | O_APPEND, 0600);
    const char *ff = getenv("FALLOW_FAIL_FIRST");
    if (ff && ff[0]) fail_first = atoi(ff);
}

static int probe_common(int fd, int mode, off_t off, off_t len) {
    probe_init();
    if (!real_f64 && !real_f32) { errno = ENOSYS; return -1; }
    if (!(mode & FALLOC_FL_PUNCH_HOLE)) {
        if (real_f64) return real_f64(fd, mode, off, len);
        return real_f32(fd, mode, off, len);
    }
    calls++;
    int should_fail = (fail_first < 0) || (fail_first > 0 && calls <= fail_first);
    int rc, saved;
    if (should_fail) {
        rc = -1;
        saved = ENOSPC;
        errno = saved;
    } else {
        if (real_f64) rc = real_f64(fd, mode, off, len);
        else rc = real_f32(fd, mode, off, len);
        saved = errno;
    }
    if (log_fd >= 0) {
        char buf[160];
        int n = snprintf(buf, sizeof(buf), "%d\t%lld\t%lld\t%d\t%d\n",
                         calls, (long long)off, (long long)len,
                         rc, rc < 0 ? saved : 0);
        if (n > 0) {
            ssize_t w = write(log_fd, buf, (size_t)n);
            (void)w;
        }
    }
    if (rc < 0) errno = saved;
    return rc;
}

int fallocate64(int fd, int mode, off_t off, off_t len) {
    return probe_common(fd, mode, off, len);
}

int fallocate(int fd, int mode, off_t off, off_t len) {
    return probe_common(fd, mode, off, len);
}

long sysconf(int name) {
    /* Must not call probe_init/dlsym/strtol here: ASan calls sysconf during
     * its own initialization, before its interceptors are safe to re-enter. */
    const char *v = getenv("FALLOW_FAKE_PAGESIZE");
    if (v && v[0] && name == _SC_PAGESIZE) {
        long n = 0;
        for (const char *p = v; *p >= '0' && *p <= '9'; p++)
            n = n * 10 + (*p - '0');
        return n;
    }
#if defined(__GLIBC__)
    return __sysconf(name);
#else
    return -1;
#endif
}
