/* zc_fault_splice.c -- LD_PRELOAD fault injection for DPL ZC second-leg
 * splice failures (external review R1-F1/F2 regression test).
 *
 * Interposes splice(2): when ZC_FAULT_SPLICE_EVERY=N is set, every Nth
 * splice CALL whose destination is NOT a pipe (i.e. the pipe->memfd
 * second leg) fails once with EINVAL -- a structural-refusal errno, so
 * the executor's fallback path executes for real. The first leg
 * (file/pipe -> private pipe) is never faulted: that is the leg whose
 * consumed bytes the fallback must recover/drain correctly.
 *
 * To tell legs apart without depending on fd numbers: the private
 * pipe write end is the only pipe fd passed as splice SOURCE that we
 * cannot easily identify... instead: second leg has NULL offset-out
 * target = memfd (not a pipe). We detect pipe fds via fstat(S_ISFIFO).
 * A splice is second-leg iff fstat(dst) is NOT a FIFO.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

typedef ssize_t (*splice_fn)(int, loff_t *, int, loff_t *, size_t, unsigned int);
static splice_fn real_splice = NULL;
static unsigned long call_no = 0;

static int is_fifo(int fd) {
    struct stat st;
    return fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode);
}

ssize_t splice(int fd_in, loff_t *off_in, int fd_out, loff_t *off_out,
               size_t len, unsigned int flags) {
    if (!real_splice)
        real_splice = (splice_fn)dlsym(RTLD_NEXT, "splice");
    const char *every = getenv("ZC_FAULT_SPLICE_EVERY");
    if (every && *every && !is_fifo(fd_out)) {
        unsigned long n = strtoul(every, NULL, 10);
        if (n && (++call_no % n) == 0) {
            errno = EINVAL;
            return -1;
        }
    }
    return real_splice(fd_in, off_in, fd_out, off_out, len, flags);
}
