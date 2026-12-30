// forkrun_ring.c v3.5.0 - Cumulative Line Count Chain & Unified NUMA Tail Winding
// ======================================================================================
// ARCHITECTURE OVERVIEW:
//
// 1. Zero-Copy Ingest: Data moved from stdin to memfd via
// splice/copy_file_range.
// 2. Lock-Free Meta Ring: Ingest publishes chunk coordinates to GlobalState.
// 3. Per-Node Indexers: Find physical boundaries instantly in local memory.
// 4. Unified Scanners: A single core hot-loop handles both UMA and NUMA
// execution.
// 5. Min-Heap Orderer: Resolves extreme skew with O(log N) sorting.
// ======================================================================================

// PHYSICS PARADIGM OVERVIEW:
//
// forkrun operates as a frictionless, one-way, born-local river of data:
// 1. Ingest (Born-local): Data pages are physically pinned to specific NUMA
// sockets at birth
//    via `set_mempolicy(MPOL_BIND)` driven by backpressure from indexers. This
//    minimizes cross-socket migration and enforces conservation of locality.
// 2. Single-Slot Claiming (Workers): Workers are water wheels that claim exactly 1
//    slot (1 batch) at a time via lock-free `atomic_fetch_add`. The scanner
//    pre-calculates optimal sizes. If a worker process fails mid-execution, its
//    active transaction is rolled back and re-deposited into an escrow pipe
//    for other workers to claim.
// 3. Fallow (Entropy Export): As the workflow unspools, a background fallow
// thread
//    punches holes in the backing memfd via `fallocate(PUNCH_HOLE)` to prevent
//    OOM without breaking the absolute integer offsets.
//
// CRITICAL INVARIANT: The fast path has no locks and no CAS retry loops.


// FEATURE-TEST MACROS FIRST — this ordering is load-bearing.
// Canonical order: FTMs -> system headers -> bash headers -> project headers.
// glibc's <features.h> evaluates feature-test macros exactly once, the first
// time ANY libc header is included, and bakes the result into __USE_GNU etc.
// A header (or anything else) included before the #define closes the gate:
// every GNU extension below silently loses its declaration (pipe2, splice,
// CPU_*/sched_setaffinity, F_GETPIPE_SZ, copy_file_range, memrchr, fallocate,
// fputs_unlocked...) — the exact failure this file hit when the
// substrate include sat above this block.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <dlfcn.h>      // dlopen/dlsym for -C plugin loading
#include <spawn.h>
#include <sys/wait.h>

// forkrun_substrate.h — Stage 1 state-ownership boundary (v1.3 §2.1).
// Included AFTER the FTMs and system headers (project-header rule): the
// header is FTM-independent and self-contained, so it compiles from any
// position — but keeping it here preserves the canonical order above.
// PACK_KEY / FR_MINOR_BITS / ENGINE_KNOWN_FLAGS stay in one place with the
// fr_config_t/fr_state_t contract they also constrain.
#include "forkrun_substrate.h"

// The FROZEN plugin-ABI header (v2, frozen at v3.5.0) — single source for
// struct forkrun_ctx, the use_ctx encoding (FORKRUN_CTX_ENABLE /
// VERSION_MASK / FLAG_RAW), and the strong substrate<->ABI packing asserts.
// Quoted include resolves relative to THIS file's directory, so it works
// in-repo (product + canary), in CI (full checkout), and from any cwd.
#include "ring_loadables/forkrun_plugin.h"

// ==============================================================================
// AVX2 FAST DELIMITER SCANNER
// ==============================================================================

#if defined(__x86_64__) || defined(__i386__)
#pragma GCC push_options
#pragma GCC target("avx2,popcnt,bmi")
#include <immintrin.h>

// High-throughput AVX2 SIMD scanner. Scans 32 bytes at a time for delimiters.
// Uses `_mm256_movemask_epi8` and `__builtin_popcount` on the bitmask of
// matches to instantly skip ahead by multiple records rather than branching per
// character. If the batch 'target' constraint is met inside the 32-byte vector,
// `__builtin_ctz` finds the exact boundary.
__attribute__((target("avx2,popcnt,bmi"))) static inline char *
scan_batch_avx2(char *p, char *end, uint64_t target, char delim) {
  uint64_t remaining = target;
  const __m256i d_vec = _mm256_set1_epi8(delim);

  while (p + 32 <= end) {
    __m256i v = _mm256_loadu_si256((const __m256i *)p);
    __m256i cmp = _mm256_cmpeq_epi8(v, d_vec);
    uint32_t mask = (uint32_t)_mm256_movemask_epi8(cmp);

    if (!mask) {
      p += 32;
      continue;
    }

    uint32_t hits = (uint32_t)__builtin_popcount(mask);

    if (hits < remaining) {
      remaining -= hits;
      p += 32;
      continue;
    }

        /*
        // note: add bmi2 to target
        // We crossed the target in this vector — find exact position
        // O(1) Branchless finding of the N-th set bit
        uint32_t isolated_bit = _pdep_u32(1U << (remaining - 1), mask);
        int exact_idx = __builtin_ctz(isolated_bit);
        */

        // O(N) Fallback for older AMD CPUs without fast PDEP
        uint32_t to_drop = (uint32_t)(remaining - 1);
        for (uint32_t i = 0; i < to_drop; i++) {
            mask &= mask - 1; // BLSR
        }
        int exact_idx = __builtin_ctz(mask); // TZCNT
    return p + exact_idx + 1;
  }

  while (p < end) {
    if (*p == delim) {
      remaining--;
      if (remaining == 0)
        return p + 1;
    }
    p++;
  }

  return NULL;
}

// Pure popcount over a buffer — no position extraction needed.
// Used by the pre-flight scan to count total delimiters at AVX2 speed.
__attribute__((target("avx2,popcnt"))) static inline uint64_t
fast_count_delim_avx2(const char *p, const char *end, char delim) {
  uint64_t count = 0;
  const __m256i d_vec = _mm256_set1_epi8(delim);
  while (p + 32 <= end) {
    __m256i v   = _mm256_loadu_si256((const __m256i *)p);
    __m256i cmp = _mm256_cmpeq_epi8(v, d_vec);
    count += (uint64_t)__builtin_popcount((uint32_t)_mm256_movemask_epi8(cmp));
    p += 32;
  }
  while (p < end) {
    if (*p == delim) count++;
    p++;
  }
  return count;
}
#pragma GCC pop_options
#endif

#if defined(__aarch64__)
#include <arm_neon.h>

// ARM NEON equivalent of the AVX2 scanner. Scans 16 bytes at a time.
static inline char *scan_batch_neon(char *p, char *end, uint64_t target,
                                    char delim) {
  uint64_t remaining = target;
  uint8x16_t d_vec = vdupq_n_u8(delim);

  while (p + 16 <= end) {
    uint8x16_t v = vld1q_u8((const uint8_t *)p);
    uint8x16_t cmp = vceqq_u8(v, d_vec);

    uint64_t lo = vgetq_lane_u64(vreinterpretq_u64_u8(cmp), 0);
    uint64_t hi = vgetq_lane_u64(vreinterpretq_u64_u8(cmp), 1);

    if (lo == 0 && hi == 0) {
      p += 16;
      continue;
    }

    uint32_t hits_lo = __builtin_popcountll(lo) / 8;
    if (hits_lo < remaining) {
      remaining -= hits_lo;
    } else {
      uint32_t to_drop = (uint32_t)(remaining - 1);
      for (uint32_t i = 0; i < to_drop; i++) {
        int idx = __builtin_ctzll(lo) / 8;
        lo &= ~(0xFFULL << (idx * 8));
      }
      int exact_idx = __builtin_ctzll(lo) / 8;
      return p + exact_idx + 1;
    }

    uint32_t hits_hi = __builtin_popcountll(hi) / 8;
    if (hits_hi < remaining) {
      remaining -= hits_hi;
    } else {
      uint32_t to_drop = (uint32_t)(remaining - 1);
      for (uint32_t i = 0; i < to_drop; i++) {
        int idx = __builtin_ctzll(hi) / 8;
        hi &= ~(0xFFULL << (idx * 8));
      }
      int exact_idx = __builtin_ctzll(hi) / 8;
      return p + 8 + exact_idx + 1;
    }
    p += 16;
  }

  while (p < end) {
    if (*p == delim) {
      remaining--;
      if (remaining == 0)
        return p + 1;
    }
    p++;
  }

  return NULL;
}

// Pure popcount over a buffer using NEON — no position extraction needed.
static inline uint64_t
fast_count_delim_neon(const char *p, const char *end, char delim) {
  uint64_t count = 0;
  uint8x16_t d_vec = vdupq_n_u8((uint8_t)delim);
  while (p + 16 <= end) {
    uint8x16_t v   = vld1q_u8((const uint8_t *)p);
    uint8x16_t cmp = vceqq_u8(v, d_vec);
    uint64_t lo = vgetq_lane_u64(vreinterpretq_u64_u8(cmp), 0);
    uint64_t hi = vgetq_lane_u64(vreinterpretq_u64_u8(cmp), 1);
    count += (uint64_t)(__builtin_popcountll(lo) / 8);
    count += (uint64_t)(__builtin_popcountll(hi) / 8);
    p += 16;
  }
  while (p < end) {
    if (*p == delim) count++;
    p++;
  }
  return count;
}
#endif

static inline char *try_simd_scan(char *p, char *safe_end, uint64_t target,
                                  char delim) {
  if (target == 0 || p >= safe_end)
    return NULL;

#if defined(__x86_64__) || defined(__i386__)
  static __thread int avx2_supported = -1;
  if (__builtin_expect(avx2_supported == -1, 0)) {
    __builtin_cpu_init();
    avx2_supported =
        __builtin_cpu_supports("avx2") && __builtin_cpu_supports("popcnt");
  }

  if (avx2_supported) {
    return scan_batch_avx2(p, safe_end, target, delim);
  }
#elif defined(__aarch64__)
  return scan_batch_neon(p, safe_end, target, delim);
#else
  (void)delim; // Silence unused parameter warning on non-SIMD architectures
#endif

  return NULL;
}

/* TLS-cached SIMD capability probe: the dispatch predicate of try_simd_scan
 * above, factored out WITHOUT touching try_simd_scan (whose NULL-means-
 * unsupported-or-not-found contract its callers depend on). */
static inline bool fr_simd_available(void) {
#if defined(__x86_64__) || defined(__i386__)
  static __thread int avx2_supported = -1;
  if (__builtin_expect(avx2_supported == -1, 0)) {
    __builtin_cpu_init();
    avx2_supported = __builtin_cpu_supports("avx2") &&
                     __builtin_cpu_supports("popcnt");
  }
  return avx2_supported;
#elif defined(__aarch64__)
  return true;
#else
  return false;
#endif
}

/* -L path only: pointer past the Nth delimiter in [p, end), or NULL if
 * fewer than N exist. Scalar fallback reproduces the current -L semantics
 * exactly on non-SIMD arches — zero behavior change where the test matrix
 * cannot reach. try_simd_scan's contract is untouched. */
static inline char *scan_nth_delim(char *p, char *end, uint64_t n, char delim) {
  char *hit = try_simd_scan(p, end, n, delim);
  if (hit)
    return hit;
  if (!fr_simd_available()) { /* NULL = unsupported, not not-found */
    while (n > 0 && p < end) {
      char *nl = memchr(p, delim, (size_t)(end - p));
      if (!nl)
        return NULL;
      p = nl + 1;
      n--;
    }
    return (n == 0) ? p : NULL;
  }
  return NULL; /* SIMD live: genuinely fewer than n */
}

// Architecture-dispatched delimiter popcount. O(N) over the buffer, no
// per-delimiter position extraction. Used exclusively by the pre-flight scan.
static inline uint64_t
fast_count_delim(const char *p, const char *end, char delim) {
#if defined(__x86_64__) || defined(__i386__)
  static __thread int avx2_supported = -1;
  if (__builtin_expect(avx2_supported == -1, 0)) {
    __builtin_cpu_init();
    avx2_supported = __builtin_cpu_supports("avx2") &&
                     __builtin_cpu_supports("popcnt");
  }
  if (avx2_supported)
    return fast_count_delim_avx2(p, end, delim);
#elif defined(__aarch64__)
  return fast_count_delim_neon(p, end, delim);
#endif
  uint64_t count = 0;
  while (p < end) {
    if (*p == delim) count++;
    p++;
  }
  return count;
}

// --- Architecture Specific Pause Logic ---
#if defined(__x86_64__) || defined(__i386__)
#define cpu_relax() __builtin_ia32_pause()
#elif defined(__aarch64__) || defined(__arm__)
#define cpu_relax() __asm__ __volatile__("yield" ::: "memory")
#elif defined(__riscv)
#define cpu_relax()                                                            \
  __asm__ __volatile__(                                                        \
      ".option push; .option arch, +zihintpause; pause; .option pop" ::        \
          : "memory")
#elif defined(__powerpc__) || defined(__ppc__) || defined(__PPC__)
#define cpu_relax() __asm__ __volatile__("or 27,27,27" ::: "memory")
#elif defined(__s390__) || defined(__s390x__)
#define cpu_relax() __asm__ __volatile__("diag 0,0,0x44" ::: "memory")
#else
#define cpu_relax() __asm__ __volatile__("" ::: "memory")
#endif

// --- NUMA Syscalls & Constants ---
#ifndef MPOL_DEFAULT
#define MPOL_DEFAULT 0
#endif
#ifndef MPOL_BIND
#define MPOL_BIND 2
#endif

#ifndef __NR_set_mempolicy
#if defined(__x86_64__)
#define __NR_set_mempolicy 238
#elif defined(__aarch64__) || defined(__riscv)
#define __NR_set_mempolicy 237
#elif defined(__powerpc__) || defined(__PPC__)
#define __NR_set_mempolicy 260
#elif defined(__s390x__)
#define __NR_set_mempolicy 276
#else
#define __NR_set_mempolicy -1
#endif
#endif

#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif
#ifndef O_TMPFILE
#define O_TMPFILE 020200000
#endif
#ifndef MADV_HUGEPAGE
#define MADV_HUGEPAGE 14
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#endif
#ifndef F_SEAL_SEAL
#define F_SEAL_SEAL 0x0001
#endif
#ifndef F_SEAL_SHRINK
#define F_SEAL_SHRINK 0x0002
#endif
#ifndef F_SEAL_GROW
#define F_SEAL_GROW 0x0004
#endif
#ifndef F_SEAL_WRITE
#define F_SEAL_WRITE 0x0008
#endif
#ifndef F_SETPIPE_SZ
#define F_SETPIPE_SZ 1031
#endif

#define MAX_BATCH_LINES  281474976710656ULL
#define FLAG_MAJOR_EOF (1U << 31)
/* Packing constants (FR_MINOR_BITS/FR_MINOR_MASK/FR_MAJOR_MASK/FR_PACK_KEY),
 * the use_ctx encoding (FORKRUN_CTX_*), and struct forkrun_ctx all come
 * from the substrate + frozen plugin headers — single source, no local
 * aliases. ENGINE_KNOWN_FLAGS is engine-side only (the plugin header
 * explicitly does not define it) and lives here. */

/* v3.5.2: FLAG_RAW is live — raw window delivery for C plugins. */
#define ENGINE_KNOWN_FLAGS          FORKRUN_CTX_FLAG_RAW

#define HUGE_PAGE_SIZE (2 * 1024 * 1024)
#define SCANNER_CHUNK_SIZE (2 * 1024 * 1024)
#define RING_SIZE_LOG2 20
#define RING_SIZE (1ULL << RING_SIZE_LOG2)
#define RING_MASK (RING_SIZE - 1)
#define CACHE_LINE 128 // Safe for all modern architectures
#define ALIGNED(x) __attribute__((aligned(x > CACHE_LINE ? x : CACHE_LINE)))
#define MAX_CHUNK_SIZE (32 * 1024 * 1024)
#define DAMPING_OFFSET 6

#ifndef FORKRUN_RING_VERSION
#define FORKRUN_RING_VERSION "v3.6.2"
#endif

#define atomic_load_acquire(ptr) __atomic_load_n(ptr, __ATOMIC_ACQUIRE)
#define atomic_load_relaxed(ptr) __atomic_load_n(ptr, __ATOMIC_RELAXED)
#define atomic_store_release(ptr, val)                                         \
  __atomic_store_n(ptr, val, __ATOMIC_RELEASE)
#define atomic_store_relaxed(ptr, val)                                         \
  __atomic_store_n(ptr, val, __ATOMIC_RELAXED)
#define atomic_fetch_add(ptr, val)                                             \
  __atomic_fetch_add(ptr, val, __ATOMIC_ACQ_REL)
#define atomic_fetch_sub(ptr, val)                                             \
  __atomic_fetch_sub(ptr, val, __ATOMIC_ACQ_REL)
#define atomic_compare_exchange(ptr, exp, des)                                 \
  __atomic_compare_exchange_n(ptr, exp, des, 0, __ATOMIC_ACQ_REL,              \
                              __ATOMIC_RELAXED)

// v3.3: Pre-flight popcount optimally skips the geometric ramp-up in the
// common case. The scanner does a pure delimiter count at AVX2 speed before
// committing any ring slots, computes the optimal L = total_lines / W, and
// enters PID steady-state directly. Workers always claim exactly 1 slot.

#ifndef GIT_HASH
#define GIT_HASH "unknown"
#endif
#ifndef BUILD_OS
#define BUILD_OS "unknown"
#endif
#ifndef BUILD_ARCH
#define BUILD_ARCH "unknown"
#endif
#ifndef COMPILER_FLAGS
#define COMPILER_FLAGS "unknown"
#endif

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

// clang-format off
#include "command.h"
#include "shell.h"
#include "variables.h"
#include "builtins.h"
#include "common.h"
#include "xmalloc.h" // MUST precede undefs so xfree(argv) compiles correctly

// PHYSICS FIX: Bash violently hijacks memory allocators via macros in config.h.
// We MUST undefine them here to ensure our C structures strictly use glibc libc allocators.
// Crossing streams causes `invalid chunk size` and `double free` heap detonations.
#undef malloc
#undef free
#undef realloc
#undef calloc
// clang-format on

extern void dispose_command(COMMAND *);
extern int execute_command(COMMAND *);

static int g_debug = 0;

#define SYS_CHK(x)                                                             \
  do {                                                                         \
    if ((long)(x) == -1) {                                                     \
      if (g_debug)                                                             \
        fprintf(stderr, "forkrun[DEBUG] %s:%d: %s failed: %s\n", __FILE__,     \
                __LINE__, #x, strerror(errno));                                \
    }                                                                          \
  } while (0)

// ==============================================================================
// PHYSICS FIX: ROBUST IPC IO WRAPPERS
// ==============================================================================

// For IPC Pipes (Order/Fallow/Escrow). Uses poll() to wait for EAGAIN without
// burning CPU.
static inline ssize_t robust_pipe_read(int fd, void *buf, size_t count,
                                       bool exact) {
  char *p = (char *)buf;
  size_t left = count;
  while (left > 0) {
    ssize_t r = read(fd, p, left);
    if (r < 0) {
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        poll(&pfd, 1, -1);
        continue;
      }
      return (count - left) > 0 ? (ssize_t)(count - left) : -1;
    }
    if (r == 0)
      return count - left; // EOF
    p += r;
    left -= r;

    // CRITICAL FIX: If exact is false, return immediately after ANY successful
    // read to prevent Fallow/Order threads from deadlocking on partial queues.
    if (!exact)
      return count - left;
  }
  return count;
}

static inline ssize_t robust_pipe_write(int fd, const void *buf, size_t count) {
  const char *p = (const char *)buf;
  size_t left = count;
  while (left > 0) {
    ssize_t w = write(fd, p, left);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        struct pollfd pfd = {.fd = fd, .events = POLLOUT};
        poll(&pfd, 1, -1);
        continue;
      }
      return -1;
    }
    p += w;
    left -= w;
  }
  return count;
}

// For EventFDs. Strictly returns -1 EAGAIN if empty so lock-free loops can
// proceed.
static inline ssize_t sys_read(int fd, void *buf, size_t count) {
  ssize_t r;
  do {
    r = read(fd, buf, count);
  } while (r < 0 && errno == EINTR);
  return r;
}

static inline ssize_t sys_write(int fd, const void *buf, size_t count) {
  ssize_t w;
  do {
    w = write(fd, buf, count);
  } while (w < 0 && errno == EINTR);
  return w;
}

/* W-REL6-4.3: checked hole-punch. PUNCH_HOLE is advisory space
 * reclamation (a failure leaks backing pages, never data), but an
 * unchecked failure also advances last_punched past the hole, so a
 * transient error permanently skips that range. Returns 0 on
 * success (caller advances); on failure warns once per consecutive
 * streak (strerror-named) and returns -1 (caller retries the same
 * range next round -- "stop advancing on persistent failure"). */
static inline int fallocate_punch_checked(int fd, off_t off, off_t len,
                                          unsigned *fail_streak,
                                          const char *site) {
  if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                off, len) == 0) {
    *fail_streak = 0;
    return 0;
  }
  int saved_errno = errno;
  (*fail_streak)++;
  if (*fail_streak == 1)
    fprintf(stderr,
            "forkrun [WARN]: %s: fallocate(PUNCH_HOLE, off=%jd, "
            "len=%jd) failed: %s (retrying; backing pages retained)\n",
            site, (intmax_t)off, (intmax_t)len, strerror(saved_errno));
  return -1;
}

static __thread off_t tls_batch_offset = 0;
static __thread uint32_t tls_batch_lines = 0;

extern char **environ; // Required for posix_spawnp

// Thread-local arrays to eliminate malloc/free overhead on the hot path
static __thread char *tls_map_buf = NULL;
static __thread size_t tls_map_buf_cap = 0;
static __thread char **tls_argv = NULL;
static __thread size_t tls_argv_cap = 0;

// Shared tokenizer core.
// If `arr` is non-NULL, it populates the Bash array.
// If `arr` is NULL, it populates `tls_argv` starting at `fixed_argc`.
static int do_tokenize(int fd, size_t length, off_t offset, char delim, SHELL_VAR *arr, int fixed_argc, size_t *out_batch_argc) {
    if (length == 0) {
        if (out_batch_argc) *out_batch_argc = 0;
        return EXECUTION_SUCCESS;
    }

    // Shield against integer overflow and POSIX pread limits
    if (length > SSIZE_MAX - 65536) return 254;

    if (length + 1 > tls_map_buf_cap) {
        size_t new_cap = length + 65536; // Add padding to avoid constant reallocs
        char *new_buf = realloc(tls_map_buf, new_cap);
        if (!new_buf) return 254;
        tls_map_buf = new_buf;
        tls_map_buf_cap = new_cap;
    }

    size_t total_read = 0;
    while (total_read < length) {
        ssize_t n = pread(fd, tls_map_buf + total_read, length - total_read, offset + total_read);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 254;
        }
        if (n == 0) break; // EOF reached before expected length
        total_read += n;
    }

    // If we couldn't fulfill the exact claimed length, the batch is broken.
    if (total_read < length) return 254;

    tls_map_buf[total_read] = '\0'; // Safety terminator

    char *ptr = tls_map_buf;
    char *end = tls_map_buf + total_read;
    size_t idx = 0;

    while (ptr < end) {
        // Dynamic capacity doubling for argv mode (prevents segfaults on tiny records)
        if (!arr) {
            if ((size_t)fixed_argc + idx + 2 > tls_argv_cap) {
                tls_argv_cap = tls_argv_cap ? tls_argv_cap * 2 : 1024;
                char **new_argv = realloc(tls_argv, tls_argv_cap * sizeof(char *));
                if (!new_argv) return 254;
                tls_argv = new_argv;
            }
        }

        char *next = memchr(ptr, delim, end - ptr);
        if (next) {
            *next = '\0'; // Swap delimiter for null terminator
            if (arr) {
                if (!bind_array_element(arr, (arrayind_t)idx, ptr, 0))
                    return 254;
            } else {
                tls_argv[fixed_argc + idx] = ptr;
            }
            idx++;
            ptr = next + 1;
        } else {
            // Trailing data without a delimiter
            if (ptr < end && *ptr != '\0') {
                if (arr) {
                    if (!bind_array_element(arr, (arrayind_t)idx, ptr, 0))
                        return 254;
                } else {
                    tls_argv[fixed_argc + idx] = ptr;
                }
                idx++;
            }
            break;
        }
    }

    if (out_batch_argc) *out_batch_argc = idx;
    return EXECUTION_SUCCESS;
}

// ---------------------------------------------------------
// ring_map: For Bash functions, Builtins, and -U/-i/-I modes
// ---------------------------------------------------------
static int ring_map_main(int argc, char **argv) {
    if (argc < 4) return EXECUTION_FAILURE;

    int fd = atoi(argv[1]);
    size_t length = (size_t)atoll(argv[2]);
    const char *arr_name = argv[3];
    char delim = (argc >= 5) ? argv[4][0] : '\n';

    // Clear the target array safely
    if (find_variable(arr_name)) {
        unbind_variable(arr_name);
    }

    SHELL_VAR *v = make_new_array_variable((char *)arr_name);
    if (!v) return EXECUTION_FAILURE;

    int ret = do_tokenize(fd, length, tls_batch_offset, delim, v, 0, NULL);
    if (ret != EXECUTION_SUCCESS) return 254;
    return EXECUTION_SUCCESS;
}

// Returns 0 (true) if safe to execute directly via posix_spawnp (Binary or Shebang)
// Returns 1 (false) if it is a text script without a shebang (needs Bash AST parsing)
static int ring_is_spawnable_main(int argc, char **argv) {
    if (argc < 2) return EXECUTION_FAILURE;

    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) return EXECUTION_FAILURE; // File not found/unreadable -> Let Bash handle it

    unsigned char buf[1024];
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);

    if (n <= 0) return EXECUTION_FAILURE;

    // 1. Shebang: The kernel handles this perfectly via binfmt_script
    if (n >= 2 && buf[0] == '#' && buf[1] == '!') return EXECUTION_SUCCESS;

    // 2. Binary Heuristic: Any file containing a NULL byte in the first 1KB is a compiled binary.
    // Text scripts cannot contain NULL bytes. This catches ELF, Mach-O, WASM, etc., instantly.
    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] == '\0') return EXECUTION_SUCCESS;
    }

    // 3. Pure text without a shebang.
    // posix_spawnp might choke or pass it to /bin/sh (breaking Bashisms).
    // Return failure to enforce ring_map fallback!
    return EXECUTION_FAILURE;
}

// ---------------------------------------------------------
// ring_exec: Ultra-fast path for external binaries
// ---------------------------------------------------------
static int ring_exec_main(int argc, char **argv) {
    // Usage: ring_exec <fd> <length> <delim> <cmd> [fixed_args...]
    if (argc < 5) return EXECUTION_FAILURE;

    int fd = atoi(argv[1]);
    size_t length = (size_t)atoll(argv[2]);
    char delim = argv[3][0];

    int fixed_argc = argc - 4;

    // 1. Ensure baseline capacity for fixed arguments
    if (tls_argv_cap < (size_t)(fixed_argc + 1024)) {
        tls_argv_cap = fixed_argc + 1024;
        char **new_argv = realloc(tls_argv, tls_argv_cap * sizeof(char *));
        if (!new_argv) return EXECUTION_FAILURE;
        tls_argv = new_argv;
    }

    // 2. Load fixed command and args directly from Bash's parsed argv
    for (int i = 0; i < fixed_argc; i++) {
        tls_argv[i] = argv[4 + i];
    }

    // 3. Tokenize batch directly into tls_argv
    size_t batch_argc = 0;
    int ret = do_tokenize(fd, length, tls_batch_offset, delim, NULL, fixed_argc, &batch_argc);
    if (ret != EXECUTION_SUCCESS) return ret;

    // 4. Terminate argv array for execve
    tls_argv[fixed_argc + batch_argc] = NULL;

    // 5. SHIELD AGAINST BASH'S JOB CONTROL (Block SIGCHLD)
    sigset_t set, oset;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, &oset);

    posix_spawn_file_actions_t actions;
    /* W-REL6-4.14: init can fail (ENOMEM) -- spawning on a garbage
     * actions object is UB. Mask already blocked above: restore it. */
    if (posix_spawn_file_actions_init(&actions) != 0) {
        sigprocmask(SIG_SETMASK, &oset, NULL);
        return 254;
    }
    if (fd > 2) posix_spawn_file_actions_addclose(&actions, fd);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    // NOTE: Ingress & output memfds are created with MFD_CLOEXEC/O_CLOEXEC,
    // while engine pipes use FD_CLOEXEC to prevent descriptor leakage into children.

    // 6. Spawn the child (inherits FDs natively)
    pid_t pid;
    ret = posix_spawnp(&pid, tls_argv[0], &actions, NULL, tls_argv, environ);

    // 7. Wait for the child synchronously
    int status = 0;
    if (ret == 0) {
        while (waitpid(pid, &status, 0) == -1) {
            if (errno == EINTR) continue;
            // waitpid failed with ECHILD or other non-EINTR error: child already reaped
            // or wait failed. Do NOT call kill() here – PID may have been recycled,
            // which would risk killing an unrelated process (PID recycling race).
            ret = -1;
            break;
        }
    }

    posix_spawn_file_actions_destroy(&actions);
    // 8. Restore signal mask
    sigprocmask(SIG_SETMASK, &oset, NULL);

    if (ret != 0) return 254; // posix_spawnp failed (EAGAIN/ENOMEM) — Internal Framework Error

    // Return exact status correctness (crucial for -E auto-retry)
    if (WIFEXITED(status)) {
        return (WEXITSTATUS(status) == 0) ? EXECUTION_SUCCESS : WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status); // Standard shell convention for fatal signals
    }
    return EXECUTION_FAILURE;
}

// ---------------------------------------------------------
// ring_exec_splice: Spawn binary and splice data to its stdin
// ---------------------------------------------------------
static int ring_exec_splice_main(int argc, char **argv) {
    // Usage: ring_exec_splice <fd> <length> <cmd> [args...]
    if (argc < 4) return EXECUTION_FAILURE;

    int fd = atoi(argv[1]);
    size_t length = (size_t)atoll(argv[2]);
    int fixed_argc = argc - 3;

    // 1. Load command and args into tls_argv
    if (tls_argv_cap < (size_t)(fixed_argc + 1)) {
        tls_argv_cap = fixed_argc + 1;
        char **new_argv = realloc(tls_argv, tls_argv_cap * sizeof(char *));
        if (!new_argv) return 254;
        tls_argv = new_argv;
    }
    for (int i = 0; i < fixed_argc; i++) {
        tls_argv[i] = argv[3 + i];
    }
    tls_argv[fixed_argc] = NULL;

    // 2. Create the pipe
    int pfd[2];
#if defined(O_CLOEXEC)
    if (pipe2(pfd, O_CLOEXEC) != 0) return EXECUTION_FAILURE;
#else
    if (pipe(pfd) != 0) return EXECUTION_FAILURE;
    fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
#endif

    // Optional: Maximize pipe buffer size for throughput
    fcntl(pfd[1], F_SETPIPE_SZ, 1048576);

    // 3. Map pfd[0] to the child's STDIN
    posix_spawn_file_actions_t actions;
    /* W-REL6-4.14: init can fail (ENOMEM) -- close the just-made pipe
     * and fail rather than spawning on garbage. */
    if (posix_spawn_file_actions_init(&actions) != 0) {
        close(pfd[0]);
        close(pfd[1]);
        return 254;
    }
    posix_spawn_file_actions_adddup2(&actions, pfd[0], STDIN_FILENO);
    posix_spawn_file_actions_addclose(&actions, pfd[1]); // Child doesn't need write end
    if (fd > 2) posix_spawn_file_actions_addclose(&actions, fd); // Shield memfd
    // DO NOT add /dev/null here! Child STDIN is fed by pfd[0]!

    // 4. Block SIGCHLD
    sigset_t set, oset;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, &oset);

    // 5. Spawn the child!
    pid_t pid;
    int ret = posix_spawnp(&pid, tls_argv[0], &actions, NULL, tls_argv, environ);

    // 6. Close the read end in the parent (child owns it now)
    close(pfd[0]);
    posix_spawn_file_actions_destroy(&actions);

    // 7. Feed the child concurrently via splice
    if (ret == 0) {
        // IGNORE SIGPIPE so 'head -n' doesn't kill the worker!
        struct sigaction sa_ign, sa_old;
        sa_ign.sa_handler = SIG_IGN;
        sigemptyset(&sa_ign.sa_mask);
        sa_ign.sa_flags = 0;
        sigaction(SIGPIPE, &sa_ign, &sa_old);

        size_t written = 0;
        off_t offset = tls_batch_offset;
        while (written < length) {
            ssize_t s = splice(fd, &offset, pfd[1], NULL, length - written, 0);
            if (s < 0) {
                if (errno == EINTR) continue;
                break; // Broken pipe (EPIPE) or error
            }
            if (s == 0) break;
            written += s;
        }

        // Restore previous SIGPIPE handler
        sigaction(SIGPIPE, &sa_old, NULL);
    }

    // 8. Close the write end to send EOF to the child
    close(pfd[1]);

    // 9. Wait for the child to finish
    int status = 0;
    if (ret == 0) {
        while (waitpid(pid, &status, 0) == -1) {
            if (errno == EINTR) continue;
            // Do NOT kill on ECHILD – PID may be recycled (see comment above)
            ret = -1;
            break;
        }
    }

    // 10. Restore signal mask
    sigprocmask(SIG_SETMASK, &oset, NULL);

    if (ret != 0) return 254; // posix_spawnp failed (EAGAIN/ENOMEM) — Internal Framework Error

    if (WIFEXITED(status)) return (WEXITSTATUS(status) == 0) ? EXECUTION_SUCCESS : WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return EXECUTION_FAILURE;
}

// ---------------------------------------------------------
// ring_call: Zero-Tax C Plugin Callback Execution
// ---------------------------------------------------------
// Note: ring_call_main has been moved to the bottom of the file to resolve definition ordering.

// RESTORED LOADABLES MACRO
#define FORKRUN_LOADABLES(X)                                                   \
  X(ring_map, ring_map_main, "ring_map <fd> <len> <array> [delim]", "Fast user-space mapfile") \
  X(ring_exec, ring_exec_main, "ring_exec <fd> <len> <delim> <cmd> [args...]", "Ultra-fast execution of external binaries") \
  X(ring_exec_splice, ring_exec_splice_main, "ring_exec_splice <fd> <len> <cmd> [args...]", "Spawn binary and splice to its stdin") \
  X(ring_call, ring_call_main, "ring_call <fd> <len> <delim> <so> <fn>", "Zero-Tax C Plugin Execution") \
  X(ring_is_spawnable, ring_is_spawnable_main, "ring_is_spawnable <file>", "Check if file is binary or has shebang") \
  X(ring_init, ring_init_main, "ring_init [FLAGS]",                            \
    "Initialize ring with config")                                             \
  X(ring_destroy, ring_destroy_main, "ring_destroy", "Destroy ring")           \
  X(ring_scanner, ring_scanner_main, "ring_scanner <fd> [spawn_fd]",           \
    "Run unified legacy scanner")                                              \
  X(ring_numa_ingest, ring_numa_ingest_main,                                   \
    "ring_numa_ingest <infd> <outfd> <nodes> [ordered]", "Run NUMA topological ingest") \
  X(ring_numa_ingest_distributed_pwrite_lazy, ring_numa_ingest_distributed_pwrite_lazy_main, \
    "ring_numa_ingest_distributed_pwrite_lazy <infd> <outfd> <nodes> [ordered] [mode] [nodes] [Q]", \
    "Opt-in distributed pwrite_lazy NUMA ingest (experimental)")               \
  X(ring_indexer_numa, ring_indexer_numa_main,                                 \
    "ring_indexer_numa <memfd> <node_id>", "Run NUMA chunk indexer")           \
  X(ring_numa_scanner, ring_numa_scanner_main,                                 \
    "ring_numa_scanner <memfd> <node_id> <spawn_fd> <nodes>",                  \
    "Run unified NUMA scanner")                                                \
  X(ring_claim, ring_claim_main, "ring_claim [VAR]", "Claim batch")            \
  X(ring_worker, ring_worker_main, "ring_worker [inc|dec]",                    \
    "Worker control")                                                          \
  X(ring_cleanup_waiter, ring_cleanup_waiter_main, "ring_cleanup_waiter",      \
    "Cleanup waiter")                                                          \
  X(ring_ingest, ring_ingest_main, "ring_ingest", "Signal ingest")             \
  X(ring_fallow, ring_fallow_main, "ring_fallow <PIPE> <FILE> [dry]",          \
    "Logical fallow")                                                          \
  X(ring_ack, ring_ack_main, "ring_ack <FD> <FD_OUT>", "Ack batch")            \
  X(ring_order, ring_order_main, "ring_order <FD> <PFX|memfd> [unordered]",    \
    "Reorder output")                                                          \
  X(ring_copy, ring_copy_main, "ring_copy <OUT> <IN>", "Zero-copy ingest")     \
  X(ring_signal, ring_signal_main, "ring_signal <FD>", "Signal eventfd")       \
  X(ring_lseek, ring_lseek_main, "ring_lseek <FD> <OFF> [WHENCE] [VAR]", "Seek fd")    \
  X(ring_indexer, ring_indexer_main, "ring_indexer", "NUMA Indexer")           \
  X(ring_fetcher, ring_fetcher_main, "ring_fetcher", "NUMA Fetcher")           \
  X(ring_fallow_phys, ring_fallow_phys_main, "ring_fallow_phys",               \
    "Physical fallow")                                                         \
  X(ring_memfd_create, ring_memfd_create_main, "ring_memfd_create <VAR>",      \
    "Create memfd")                                                            \
  X(ring_seal, ring_seal_main, "ring_seal <FD>", "Seal memfd")                 \
  X(ring_fcntl, ring_fcntl_main, "ring_fcntl <FD> <cmd>", "File control")      \
  X(ring_pipe, ring_pipe_main, "ring_pipe <ARR|RD> [WR]", "Create pipe")       \
  X(ring_splice, ring_splice_main,                                             \
    "ring_splice <IN> <OUT> <OFF> <LEN> [close]", "Splice data")               \
  X(ring_version, ring_version_main, "ring_version [-t|-o|-m|-g|-f|-a]",       \
    "Show build metadata")                                                     \
  X(ring_numa_stats, ring_numa_stats_main, "ring_numa_stats",                  \
    "Print NUMA telemetry")                                                    \
  X(ring_dpl_frontier, ring_dpl_frontier_main, "ring_dpl_frontier",            \
    "Read published DPL frontier (read-only)")                                 \
  X(ring_dpl_source_identity, ring_dpl_source_identity_main, "ring_dpl_source_identity <fd> [revalidate]", \
    "Capture DPL source identity (read-only)")                                 \
  X(ring_dpl_launch, ring_dpl_launch_main, "ring_dpl_launch",                  \
    "Read DPL launch attestation (read-only)")                                 \
  X(ring_list, ring_list_main, "ring_list [VAR]", "List loadables")            \
  X(ring_poll, ring_poll_main, "ring_poll <spawn_fd> <scan_pairs> <work_pairs> [timer] [trap_ack] [indexer_pairs] [ingest_pairs]", "Poll FDs") \
  X(ring_revert_output, ring_revert_output_main, "ring_revert_output <fd>", "Revert partial output") \
  X(ring_ack_init, ring_ack_init_main, "ring_ack_init <fd>", "Sync output offset") \
  X(ring_escrow_put, ring_escrow_put_main, "ring_escrow_put <node> <idx> <cnt> <kills>", "Deposit to escrow") \
  X(ring_recover_worker, ring_recover_worker_main, "ring_recover_worker <wid> <incarn> [output_fd] [exit_code]", "Recover dead worker's in-flight batch") \
  X(ring_dump_resume, ring_dump_resume_main, "ring_dump_resume [bytes]", "Dump checkpoint state") \
  X(ring_set_resume, ring_set_resume_main, "ring_set_resume <horizon> [jagged...]", "Set checkpoint state") \
  X(ring_abort, ring_abort_main, "ring_abort", "Trigger global emergency abort") \
  X(ring_abort_reason, ring_abort_reason_main, "ring_abort_reason [VAR]", "Query abort reason (0=unset 1=sigpipe 2=fault)") \
  X(ring_tui, ring_tui_main, "ring_tui [expected_bytes] [order_mode]", "Real-Time Telemetry Dashboard")

#define X(name, func, usage, doc) static int func(int argc, char **argv);
FORKRUN_LOADABLES(X)
#undef X

static inline int auto_detect_numa_node() {
#ifdef __NR_getcpu
  unsigned cpu, node;
  if (syscall(__NR_getcpu, &cpu, &node, NULL) == 0)
    return (int)node;
#endif
  return 0;
}

static int pin_to_numa_node(int node_id) {
  char path[256];
  snprintf(path, sizeof(path), "/sys/devices/system/node/node%d/cpulist",
           node_id);
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return -1;
  char buf[1024] = {0};
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0)
    return -1;

  cpu_set_t cpuset;
  CPU_ZERO(&cpuset);
  char *p = buf;
  while (*p) {
    while (*p && !isdigit((unsigned char)*p))
      p++;
    if (!*p)
      break;
    int start = strtol(p, &p, 10);
    int end = start;
    if (*p == '-') {
      p++;
      end = strtol(p, &p, 10);
    }
    for (int i = start; i <= end; i++) {
      if (i >= 0 && i < CPU_SETSIZE) {
        CPU_SET(i, &cpuset);
      }
    }
    while (*p && *p != ',' && *p != '\n')
      p++;
  }
  return sched_setaffinity(0, sizeof(cpu_set_t), &cpuset);
}

static SHELL_VAR *bind_var_or_array(const char *name, char *value, int flags) {
  if (!name)
    return NULL;
  const char *lb = strchr(name, '[');
  if (!lb || name[strlen(name) - 1] != ']')
    return bind_variable(name, value, flags);

  size_t base_len = (size_t)(lb - name);
  char base_tmp[256];
  if (base_len >= sizeof(base_tmp))
    return NULL;
  memcpy(base_tmp, name, base_len);
  base_tmp[base_len] = '\0';

  size_t idx_len = strlen(lb + 1) - 1;
  char idx_tmp[256];
  if (idx_len >= sizeof(idx_tmp))
    return NULL;
  memcpy(idx_tmp, lb + 1, idx_len);
  idx_tmp[idx_len] = '\0';

  SHELL_VAR *var = find_variable(base_tmp);
  if (!var) {
    var = make_new_array_variable(base_tmp);
    if (!var)
      return NULL;
  }

  SHELL_VAR *ret = NULL;
  if (assoc_p(var))
    ret = bind_assoc_variable(var, base_tmp, idx_tmp, value, flags);
  else if (array_p(var)) {
    char *endp = NULL;
    errno = 0;
    long n = strtol(idx_tmp, &endp, 10);
    if (endp == idx_tmp || *endp != '\0' || errno == ERANGE) {
    } else
      ret = bind_array_variable(base_tmp, (arrayind_t)n, value, flags);
  }
  return ret;
}

static uint64_t get_cache_bytes() {
  long sz = -1;
#ifdef _SC_LEVEL2_CACHE_SIZE
  sz = sysconf(_SC_LEVEL2_CACHE_SIZE);
#endif
  if (sz <= 0) {
#ifdef _SC_LEVEL3_CACHE_SIZE
    sz = sysconf(_SC_LEVEL3_CACHE_SIZE);
#endif
  }
  if (sz <= 0)
    return 512 * 1024;
  return (uint64_t)sz;
}

static uint64_t get_llc_size() {
#ifdef _SC_LEVEL3_CACHE_SIZE
  long sz = sysconf(_SC_LEVEL3_CACHE_SIZE);
  if (sz > 0)
    return (uint64_t)sz;
#endif
  int fd = open("/sys/devices/system/cpu/cpu0/cache/index3/size", O_RDONLY);
  if (fd >= 0) {
    char buf[32];
    ssize_t n = sys_read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n > 0) {
      buf[n] = '\0';
      char *end;
      uint64_t val = strtoull(buf, &end, 10);
      if (*end == 'K' || *end == 'k')
        val *= 1024;
      else if (*end == 'M' || *end == 'm')
        val *= 1024 * 1024;
      if (val > 0)
        return val;
    }
  }
  return get_cache_bytes() * 8;
}

static uint64_t get_optimal_chunk_size() {
  uint64_t llc = get_llc_size();
  uint64_t target = llc >> 3;
  uint64_t mask = HUGE_PAGE_SIZE - 1;
  target = (target + mask) & ~mask;
  if (target < HUGE_PAGE_SIZE)
    target = HUGE_PAGE_SIZE;
  if (target > MAX_CHUNK_SIZE)
    target = MAX_CHUNK_SIZE;
  return target;
}

static uint64_t get_arg_max_bytes() {
  long sys_arg_max = sysconf(_SC_ARG_MAX);
  if (sys_arg_max <= 0)
    return 2097152;
  size_t env_len = 0;
  extern char **environ;
  for (char **ep = environ; *ep; ++ep)
    env_len += strlen(*ep) + 1;
  if ((long)env_len < sys_arg_max) {
    // Subtract an extra 1MB of safety margin to account for bash environment exports
    long safe_margin = sys_arg_max - (long)env_len - 1048576;
    if (safe_margin > 0)
      return (uint64_t)(safe_margin * 15 / 16);
  }
  return 32768;
}

// PHYSICS: forkrun's shared ring-state mapping (g_state/state, a MAP_SHARED
// anonymous mapping, i.e. kernel-backed by shmem) is madvise(MADV_HUGEPAGE)-hinted
// below, so it can be promoted to a Shmem Transparent Huge Page whenever
// shmem_enabled is 'always' or 'advise'.
//
// IMPORTANT SCOPE NOTE: this does NOT extend to the memfd-backed input/output
// files, which forkrun only ever touches via read/write/pread/copy_file_range/
// sendfile -- never mmap. Under shmem_enabled=advise, the kernel only grants huge
// folios to pages faulted in through a VM_HUGEPAGE-flagged mapping; plain
// buffered I/O syscalls carry no such mapping, so 'advise' mode has no effect on
// that data no matter what forkrun madvises elsewhere. The large throughput gain
// observed in testing (50-60% on -s/-b/-C modes, big systime cut in -C) was
// measured with shmem_enabled=always, which is a pure inode/size-based policy
// that isn't gated on any mapping and so does apply to that data. Getting the
// same effect under 'advise' would require forkrun to mmap the memfd itself and
// access it through that mapping -- a real change to the I/O path, not yet done.
static void check_thp_shmem_config(void) {
  int fd = open("/sys/kernel/mm/transparent_hugepage/shmem_enabled", O_RDONLY);
  if (fd < 0)
    return; // Not present on this kernel; nothing useful to report.
  char buf[256];
  ssize_t n = sys_read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0)
    return;
  buf[n] = '\0';
  if (strstr(buf, "[never]") != NULL) {
    fprintf(stderr,
            "forkrun: NOTICE: /sys/kernel/mm/transparent_hugepage/shmem_enabled "
            "is 'never'.\n"
            "         forkrun's internal shared ring-state mapping can use Shmem "
            "Transparent\n"
            "         Huge Pages when this is 'advise' or 'always' (forkrun hints "
            "for it\n"
            "         automatically). For the larger throughput gain observed on "
            "memfd-backed\n"
            "         I/O (~50-60%% on -s/-b/-C modes, and a large drop in system "
            "time, most\n"
            "         notably in -C mode), 'always' is currently required -- "
            "'advise' does not\n"
            "         cover plain read/write I/O the way forkrun uses it today. "
            "Consider:\n"
            "           echo always | sudo tee "
            "/sys/kernel/mm/transparent_hugepage/shmem_enabled\n"
            "         or, for the more conservative system-wide setting:\n"
            "           echo advise | sudo tee "
            "/sys/kernel/mm/transparent_hugepage/shmem_enabled\n");
  }
}

static int xcreate_anon_file(const char *name, bool cloexec) {
  const char *force_fallback = get_string_value("FORKRUN_FORCE_FALLBACK");
  bool use_memfd = true;
  if (force_fallback && (strcmp(force_fallback, "1") == 0))
    use_memfd = false;
  unsigned int mfd_flags = MFD_ALLOW_SEALING | (cloexec ? MFD_CLOEXEC : 0);
  if (use_memfd) {
    int fd = syscall(__NR_memfd_create, name, mfd_flags);
    if (fd >= 0)
      return fd;
    if (errno == EINVAL) {
      fd = syscall(__NR_memfd_create, name, cloexec ? MFD_CLOEXEC : 0);
      if (fd >= 0)
        return fd;
    }
  }
  int o_flags = O_TMPFILE | O_RDWR | O_EXCL | (cloexec ? O_CLOEXEC : 0);
  int fd = open("/dev/shm", o_flags, 0600);
  if (fd >= 0)
    return fd;
  fd = open("/tmp", o_flags, 0600);
  if (fd >= 0)
    return fd;
  char path[64];
  const char *tmpdir = getenv("TMPDIR");
  if (tmpdir)
    snprintf(path, sizeof(path), "%s/forkrun.XXXXXX", tmpdir);
  else
    snprintf(path, sizeof(path), "/tmp/forkrun.XXXXXX");
  fd = mkstemp(path);
  if (fd >= 0) {
    unlink(path);
    if (cloexec) fcntl(fd, F_SETFD, FD_CLOEXEC);
  }
  return fd;
}

static inline void u64toa(uint64_t value, char *buffer) {
  char temp[24];
  char *p = temp;
  if (value == 0) {
    *buffer++ = '0';
    *buffer = '\0';
    return;
  }
  do {
    *p++ = (char)(value % 10) + '0';
    value /= 10;
  } while (value > 0);
  int i = 0;
  while (p > temp)
    buffer[i++] = *--p;
  buffer[i] = '\0';
}

static inline uint64_t get_us_time() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000;
}

static inline uint64_t fast_log2(uint64_t v) {
  if (v < 2)
    return 0;
  return 63 - __builtin_clzll(v);
}

// ==============================================================================
// 2. TLS AND SHARED STATE
// ==============================================================================

static __thread int my_numa_node = -1;
static __thread bool is_waiting_on_ring = false;
static __thread off_t last_ack_offset = 0;
/* W-PY29: TLS output position cursor (rollback frontier).
 *
 * Invariant: worker_output_end is the output-stream byte position
 * immediately following the most recently completed batch whose
 * output was fully emitted. worker_txn_publish snapshots it as
 * txn.output_start (no lseek on the claim path). It advances ONLY
 * after a COMPLETE emit succeeds (fr_py_emit, emit_record call
 * sites, ordered-ack sync) — never during partial emission, so a
 * death mid-emit still rolls back to the pre-batch frontier.
 * Initialized once per worker (fresh or respawned) by
 * worker_txn_init_output_cursor (the ONLY cursor lseek). */
static __thread off_t worker_output_end = 0;
static __thread int ack_cached_target_fd = -1;
static __thread int ack_cached_order_pipe = -1;
static __thread int ack_cached_mode = 0;
static __thread uint64_t worker_last_idx = 0;
static __thread uint64_t worker_last_cnt = 0;
static __thread uint64_t worker_last_major = 0;
static __thread uint32_t worker_last_minor = 0;
static __thread uint32_t worker_last_num_kills = 0;
static __thread bool tl_drain_escrow = true;

// ------------------------------------------------------------------
// W-STAGE1: worker-local engine config (v1.3 §2.1 fr_config_t).
//
// The bash frontend injects configuration by exporting shell variables
// before forking workers (spawn_worker in frun.bash); fr_config_fill_from_env()
// snapshots them here ONCE at worker start (ring_worker inc, plus a lazy
// backstop in ring_claim's node init). All worker-side reads below consume
// this struct — never get_string_value per call.
//
// NO config sync verb exists: the worker's copy is fixed for its life.
// The Python frontend (Stage 4+) will fill the same struct directly via
// ctypes and fork inheriting it as plain memory — no bash env required.
// Plain (non-TLS) static: workers are forked processes, so copy-on-write
// already isolates them (T-CONFIG-4 locks this in).
// ------------------------------------------------------------------
static fr_config_t g_fr_config = {
    .ring_wid = 0, .ring_node_id = -1, .ring_wincarn = 0,
    .fd_order_pipe = -1, .retry_limit = 3, .debug = 0,
    .trap_ack_grace_ms = FR_TRAP_ACK_GRACE_MS_DEFAULT,
    .respawn_cap = -1, .spawn_ceiling = -1,
};
static bool g_fr_config_filled = false;

// Snapshot the bash-surface transport into g_fr_config. Idempotent: the
// worker's environment is fixed for its lifetime, so re-reading yields the
// same values. Each fallback mirrors the pre-struct call site exactly
// (atoi-on-empty included), so the move is behavior-preserving by
// construction. ring_init's own FORKRUN_DEBUG parse (parent side) stays
// untouched; this only gives the WORKER its struct-carried copy.
static void fr_config_fill_from_env(void) {
    const char *s;
    if ((s = get_string_value("RING_WID")))
        g_fr_config.ring_wid = atoi(s);
    else
        g_fr_config.ring_wid = 0; /* ring_call's old `? atoi : 0` */
    if ((s = get_string_value("RING_NODE_ID")))
        g_fr_config.ring_node_id = atoi(s);
    else
        g_fr_config.ring_node_id = -1; /* unset -> auto-detect, as before */
    if ((s = get_string_value("RING_WINCARN")))
        g_fr_config.ring_wincarn = (int)strtoul(s, NULL, 10);
    else
        g_fr_config.ring_wincarn = 0;
    if ((s = get_string_value("FORKRUN_RETRY_LIMIT")))
        g_fr_config.retry_limit = atoi(s);
    else
        g_fr_config.retry_limit = 3;
    if ((s = get_string_value("FD_ORDER_PIPE")))
        g_fr_config.fd_order_pipe = atoi(s);
    else
        g_fr_config.fd_order_pipe = -1;
    if ((s = get_string_value("FORKRUN_DEBUG")))
        g_fr_config.debug = (strcmp(s, "1") == 0 || strcmp(s, "true") == 0);
    else
        g_fr_config.debug = 0;
    g_debug = g_fr_config.debug; /* same value the fork inherited; now struct-sourced */
    /* trap_ack_grace_ms / respawn_cap / spawn_ceiling keep their header
     * defaults: protocol constant + safety-limit defaults, no env source. */
    g_fr_config_filled = true;
}

#define MAX_POLL_WORKERS 8192
static uint64_t g_worker_deadlines[MAX_POLL_WORKERS] = {0};


// ------------------------------------------------------------------
// WorkerBatchState: Pure value struct returned by do_lockfree_claim.
// Contains everything ring_claim_main needs to bind Bash variables,
// without any side-effects during the claim itself.
//
// W-STAGE1: field names match fr_state_t (forkrun_substrate.h) exactly
// for the shared coordinate identity (batch_idx/major/minor/slots/
// num_kills/poisoned) — the claim out-param IS the future Python claim
// contract ("state travels with the claim", no fr_get_state() ever).
// The extra payload-window fields (lines/offset/length) have no
// fr_state_t counterpart by design: fr_state_t carries coordination
// identity only, while the byte window travels as Batch.data (MAP_SHARED
// view). A whole-struct sizeof assert would therefore be WRONG here;
// per-field width asserts live with the substrate tie asserts below.
// poisoned is DECIDED in ring_claim_main (needs the retry limit), not
// in do_lockfree_claim (pure, limit-unaware): the pure helper zeroes it.
// ------------------------------------------------------------------
struct WorkerBatchState {
    uint64_t batch_idx;
    uint32_t slots;      /* always 1 (single-slot invariant) */
    uint32_t lines;
    uint32_t num_kills;
    uint32_t poisoned;   /* 1 once kill count reaches the retry limit */
    uint64_t offset;
    uint64_t length;
    uint64_t major;
    uint32_t minor;
};

static int *evfd_data_arr = NULL;
static int *evfd_eof_arr = NULL;
static int *evfd_indexer_arr = NULL;
static int *evfd_meta_arr = NULL;
static int *fd_escrow_r = NULL;
static int *fd_escrow_w = NULL;
// Preconditions gate (v1.3 §2.0): kernel-observable indexer death detection.
// The MECHANISM is bash-owned (frun.bash creates one pipe per node via
// ring_pipe into the fd_indexer_death_r/w arrays): the indexer child
// inherits the write end, the parent closes its write copy at spawn, and
// ring_poll's optional 6th argument (the fd_indexer_death_r array name)
// turns in-kernel write-end teardown on indexer SIGKILL/OOM into POLLHUP
// -> INDEXER_DEATH -> ring_abort. Traps/`|| ring_abort` in the spawning
// subshell structurally cannot be the mechanism: a SIGKILLed indexer runs
// no exit code at all.
// The engine deliberately does NOT create or hold these pipes: the
// orchestrator owns their lifecycle (this is exactly the §2.1 taxonomy —
// pipe topology is frontend orchestration, the poll/abort path is
// mechanism). A C-side twin previously lived here and was removed as dead
// infrastructure: never polled, held open tree-wide, could never fire
// POLLHUP, and looked load-bearing to future readers — the worst kind of
// dead code (v1.3 preconditions prune).

static int evfd_data = -1;
static int evfd_ingest_data = -1;
static int evfd_ingest_eof = -1;
static int evfd_chunk_done = -1;
static int fd_escrow[2] = {-1, -1};

static uint32_t global_num_nodes = 0;
static uint32_t allocated_num_nodes = 0;
static uint32_t *g_logical_to_phys_map = NULL;
static uint8_t g_explicit_pinning = 0; // NEW
/* Track 3 (WO-NUMA-DPL-PRE-RENTAL-READINESS-FOUR-TRACKS-1): NUMA-blind
 * DPL placement mode.  When set (FORKRUN_NUMA_BLIND=1 at ring_init),
 * the engine does not node-pin indexer/scanner/worker processes; the
 * DPL ingest executors additionally skip affinity+mempolicy in
 * fr_dist_setup_node (distributed_pwrite_lazy.c).  Shard ownership,
 * routing, and the logical->physical map are unchanged -- this flag
 * gates ONLY the sched_setaffinity pin calls below.  Default 0:
 * existing behavior byte-identical when unset.  Minimal frozen-file
 * change, justified in TRACK3_NUMA_BLIND.md: the pin sites are
 * engine-internal with no existing disable knob, and poisoning
 * g_logical_to_phys_map (the only DPL-side lever) breaks worker node
 * resolution (reverse lookups at the claim/inc sites). */
static uint8_t g_numa_blind = 0;

// EscrowPacket: Used as an optimistic transaction recovery queue. If a worker
// process fails or is killed mid-execution, its active transaction is
// rolled back and re-deposited into a side-channel pipe (escrow) for other
// idle workers to steal. Because workers claim exactly 1 slot, there are no
// partial remainders.
// NOTE: A given worker can (at any given time) only have a single escrow claim,
// and these claims are inherently rare occurrences (happen only in crashes).
// This means in practice the escrow pipe buffer will NEVER fill up (even if
// its capacity is 64 KB, and especially not at 1 MB).
struct EscrowPacket {
  uint64_t idx;
  uint64_t cnt;
  uint32_t num_kills;
  uint32_t _pad;
};

/* W-REL6-4.6: escrow anti-recycle guard. An escrowed idx must name a
 * live batch: published (idx < write snapshot) and not slot-recycled
 * (idx + RING_SIZE > read snapshot). A stale/duplicate packet (batch
 * already claimed+acked through the normal path, or a
 * double-deposited idx) fails here and is rejected by the caller
 * instead of executing a live batch twice. */
static inline bool escrow_idx_live(uint64_t idx, uint64_t w_snap,
                                   uint64_t r_curr) {
  if (idx >= w_snap)
    return false; /* unpublished/future -- never a live batch */
  if (idx + RING_SIZE <= r_curr)
    return false; /* slot recycled under this ticket */
  return true;
}

// IndexPacket: Legacy flat-mode packet for passing physical offsets.
struct IndexPacket {
  uint64_t idx;
  uint64_t cnt;
};

struct PhysPacket {
  uint64_t off;
  uint64_t len;
};

struct OrderPacket {
  uint64_t major_idx;
  uint32_t minor_idx;
  uint32_t cnt;
  int32_t fd;
  uint64_t off;
  uint64_t len;
  uint64_t in_off;   // NEW: Absolute input byte start
  uint64_t in_len;   // NEW: Input byte length
};

// W-PY28: Universal worker transaction record (Tier-1/2/3 recovery).
//
// The worker publishes its in-flight batch identity at claim time and
// clears it at ack time. The parent reads a dead worker's record to
// recover the orphan batch — one path for Python exceptions, graceful
// exits, SIGSEGV, SIGKILL, and OOM alike.
//
// Memory ordering: fields are RELAXED stores, state is the RELEASE
// publish (written LAST) / ACQUIRE read. The parent only trusts fields
// when state reads TXN_CLAIMED.
//
// Sizing: 48 bytes of fields + 80 bytes pad = 128 bytes = exactly one
// engine cache line (CACHE_LINE), so array elements never share a line
// (asserted below). MAX_TXN_WORKERS covers the engine's worker range
// with headroom (frontends cap far below: Python 64, bash -j flags);
// out-of-range wids fail safe (publish/clear no-op, recover FATAL).
#define MAX_TXN_WORKERS 1024
/* W-PY29: universal 4-state transaction machine.
 * IDLE → CLAIMING → CLAIMED → COMMITTING → IDLE.
 * The only early edge is CLAIMING → IDLE (claim returned EOF/abort,
 * no batch acquired). CLAIMING/COMMITTING deaths are ambiguous →
 * parent aborts/resumes (conservative). No CAS: plain release
 * stores with defensive checks. */
#define TXN_IDLE      0
#define TXN_CLAIMING  1  /* Claim in progress — ticket unattributable */
#define TXN_CLAIMED   2  /* Batch fully published — safe to recover */
#define TXN_COMMITTING 3 /* Ack side effects in progress — ambiguous */

struct WorkerTxn {
  // NOTE: field order is load-bearing for the 128B size below — all
  // u32s are grouped before the u64s so no implicit alignment padding
  // appears (the static assert underneath pins the total; if you add
  // a field, resize _pad to compensate).
  volatile uint32_t state;  /* TXN_IDLE/CLAIMING/CLAIMED/COMMITTING (release/acquire) */
  uint32_t num_kills;       // kill count at claim time
  uint32_t slots;           // claimed slot count (single-slot invariant: 1)
  uint32_t incarnation;     // worker generation (stale-record detection)
  uint32_t node;            // NUMA node (escrow routing + EOF check)
  uint32_t minor;           // within-chunk coordinate (slot-recycle check)
  uint32_t _pad0;
  uint32_t _pad1;
  uint64_t batch_idx;       // claimed batch index (ticket number)
  uint64_t output_start;    // pre-batch output memfd position (rollback)
  uint64_t major;           // NUMA major coordinate (slot-recycle check)
  uint8_t _pad[72];         // pad to 128B (one engine cache line)
};

typedef char fr_txn_size_128_bytes[(sizeof(struct WorkerTxn) == 128) ? 1 : -1];

#define FLAG_META_READY (1ULL << 63)
#define FLAG_CUM_READY  (1ULL << 63)  // v3.5: Cumulative line count ready flag
#define META_RING_SIZE 4096
#define META_RING_MASK (META_RING_SIZE - 1)

/* W-REL3/R17: hard ceiling for logical NUMA nodes, shared by the
 * init-time cap (ring_init_main) and the ingest clamp
 * (ring_numa_ingest_main). state[] and every evfd/escrow array are
 * mmap'd/calloc'd for exactly global_num_nodes entries, so any
 * target_node at or above this bound is an OOB index (the ingest
 * clamp used 1024 while the arrays stop at 512 — latent; Python
 * defended it, the engine did not). Single source: the two use
 * sites cannot textually diverge again. */
#define FR_MAX_LOGICAL_NODES 512
_Static_assert(FR_MAX_LOGICAL_NODES <= META_RING_SIZE,
               "node ceiling must stay within meta-ring capacity "
               "(see the C3-fix headroom note in ring_init_main)");

// ChunkMeta: Lock-free metadata describing a slice of physical data added by
// ingest. Workers and the global scanner use this to align physical bounds
// without taking locks.
struct ChunkMeta {
  uint64_t raw_offset;
  uint64_t raw_length;
  uint32_t target_node;
  // major_id aligns with chunk boundaries, minor_id will align with individual
  // records.
  uint64_t major_id;
  volatile uint64_t actual_end ALIGNED(CACHE_LINE);
  // v3.5: Cumulative line count through this chunk (inclusive).
  // Published by the scanning scanner at chunk completion with FLAG_CUM_READY set.
  volatile uint64_t cum_lines ALIGNED(CACHE_LINE);
};

// PHYSICS: Wait for (meta_ptr)->actual_end to have FLAG_META_READY set, spinning
// briefly first, then registering as a waiter on (node_var)'s meta_waiters count
// and blocking via poll() on its meta-ready eventfd once the spin budget is
// spent. Resolved value (flag bit still set) is stored into out_var.
// on_abort_stmt runs (and must not fall through) if emergency_abort fires while
// blocked in poll().
//
// NOTE: the post-registration double-check deliberately re-stores its read into
// out_var before breaking -- an earlier hand-written copy of this pattern read
// the fresh value only to test the flag and then discarded it, leaving out_var
// holding the pre-registration (not-yet-ready, i.e. zero) value on that path.
#define WAIT_FOR_META_READY(out_var, meta_ptr, node_var, on_abort_stmt)         \
  do {                                                                         \
    int _wmr_spin = 0;                                                         \
    int _wmr_budget = (global_num_nodes > (uint32_t)get_logical_cores()) ? 1000 : 10000; \
    while (!(((out_var) = atomic_load_acquire(&(meta_ptr)->actual_end)) &      \
             FLAG_META_READY)) {                                               \
      if (atomic_load_relaxed(&state[0].emergency_abort)) { on_abort_stmt; }    \
      if (_wmr_spin < _wmr_budget) {                                           \
        for (int _b = 0; _b < 16; _b++) cpu_relax();                          \
        _wmr_spin += 16;                                                       \
        int _del = (_wmr_spin < 3000) ? _wmr_spin : 3000;                     \
        for (volatile int _d = 0; _d < _del; _d++) cpu_relax();                \
      } else {                                                                 \
        __atomic_fetch_add(&state[(node_var)].meta_waiters, 1,                 \
                            __ATOMIC_SEQ_CST);                                 \
        if (((out_var) = atomic_load_acquire(&(meta_ptr)->actual_end)) &       \
            FLAG_META_READY) {                                                \
          __atomic_fetch_sub(&state[(node_var)].meta_waiters, 1,               \
                              __ATOMIC_SEQ_CST);                              \
          break;                                                              \
        }                                                                     \
        struct pollfd _wmr_pfds[2] = {                                         \
            {.fd = evfd_meta_arr[(node_var)], .events = POLLIN},              \
            {.fd = evfd_ingest_eof, .events = POLLIN}};                       \
        poll(_wmr_pfds, 2, 100);                                               \
        if (atomic_load_relaxed(&state[0].emergency_abort)) {                 \
          __atomic_fetch_sub(&state[(node_var)].meta_waiters, 1,               \
                              __ATOMIC_SEQ_CST);                              \
          on_abort_stmt;                                                      \
        }                                                                     \
        if (_wmr_pfds[0].revents & POLLIN) {                                  \
          uint64_t _wmr_v;                                                    \
          sys_read(evfd_meta_arr[(node_var)], &_wmr_v, 8);                    \
        }                                                                     \
        __atomic_fetch_sub(&state[(node_var)].meta_waiters, 1,                 \
                            __ATOMIC_SEQ_CST);                                \
        _wmr_spin = 0;                                                        \
      }                                                                       \
    }                                                                         \
  } while (0)


// Like WAIT_FOR_CUM_LINES, but with a cutoff escape: if the global -n cutoff
// is set and (my_major + 1) > cutoff, the predecessor's count will NEVER be
// published (its scanner exited via limit_reached without claiming it).
// Bounded poll is mandatory: ingest may be blocked in queue gating, so
// evfd_ingest_eof may never fire and poll(-1) would sleep through the cutoff.
#define WAIT_FOR_CUM_LINES_OR_CUTOFF(out_var, meta_ptr, node_var, my_major,    \
                                     out_past, on_abort_stmt)                   \
  do {                                                                          \
    int _wcl_spin = 0;                                                          \
    int _wcl_budget = (global_num_nodes > (uint32_t)get_logical_cores()) ? 1000 : 10000; \
    (out_past) = false;                                                         \
    while (1) {                                                                 \
      uint64_t _raw = atomic_load_acquire(&(meta_ptr)->cum_lines);              \
      if (_raw & FLAG_CUM_READY) { (out_var) = _raw; break; }                   \
      uint64_t _co = atomic_load_acquire(&g_state->limit_cutoff_major);         \
      if (_co > 0 && ((uint64_t)(my_major) + 1) > _co) {                        \
        (out_past) = true; break;                                               \
      }                                                                         \
      if (atomic_load_relaxed(&state[0].emergency_abort)) { on_abort_stmt; }    \
      if (_wcl_spin < _wcl_budget) {                                            \
        for (int _b = 0; _b < 16; _b++) cpu_relax();                           \
        _wcl_spin += 16;                                                        \
        int _del = (_wcl_spin < 3000) ? _wcl_spin : 3000;                      \
        for (volatile int _d = 0; _d < _del; _d++) cpu_relax();                 \
      } else {                                                                  \
        __atomic_fetch_add(&state[(node_var)].meta_waiters, 1, __ATOMIC_SEQ_CST);\
        _raw = atomic_load_acquire(&(meta_ptr)->cum_lines);                     \
        _co = atomic_load_acquire(&g_state->limit_cutoff_major);                \
        if (_raw & FLAG_CUM_READY) {                                            \
          __atomic_fetch_sub(&state[(node_var)].meta_waiters, 1, __ATOMIC_SEQ_CST); \
          (out_var) = _raw; break;                                              \
        }                                                                       \
        if (_co > 0 && ((uint64_t)(my_major) + 1) > _co) {                      \
          __atomic_fetch_sub(&state[(node_var)].meta_waiters, 1, __ATOMIC_SEQ_CST); \
          (out_past) = true; break;                                             \
        }                                                                       \
        struct pollfd _wcl_pfds[2] = {                                          \
            {.fd = evfd_meta_arr[(node_var)], .events = POLLIN},                \
            {.fd = evfd_ingest_eof, .events = POLLIN}};                         \
        poll(_wcl_pfds, 2, 100);                                                \
        if (atomic_load_relaxed(&state[0].emergency_abort)) {                   \
          __atomic_fetch_sub(&state[(node_var)].meta_waiters, 1, __ATOMIC_SEQ_CST); \
          on_abort_stmt;                                                        \
        }                                                                       \
        if (_wcl_pfds[0].revents & POLLIN) {                                    \
          uint64_t _wcl_v; sys_read(evfd_meta_arr[(node_var)], &_wcl_v, 8);     \
        }                                                                       \
        __atomic_fetch_sub(&state[(node_var)].meta_waiters, 1, __ATOMIC_SEQ_CST); \
        _wcl_spin = 0;                                                          \
      }                                                                         \
    }                                                                           \
  } while (0)


struct IntervalNode {
    uint64_t s;

    uint64_t e;
};

static int cmp_interval(const void *a, const void *b) {
    uint64_t sa = ((const struct IntervalNode *)a)->s;
    uint64_t sb = ((const struct IntervalNode *)b)->s;
    return (sa < sb) ? -1 : ((sa > sb) ? 1 : 0);
}

// GlobalState: Contains cross-socket coordination for the pipeline,
struct GlobalState {
  uint64_t ingest_publish_idx ALIGNED(CACHE_LINE);
  uint64_t ingest_eof_idx ALIGNED(CACHE_LINE);
  uint64_t _pad_ingest_waiters[7];

  // Abort reason: 0 = unset, 1 = downstream SIGPIPE (clean exit),
  //               2 = internal fault (checkpoint needed).
  // Written once by the first pull_fire_alarm caller (protected by
  // the CAS on emergency_abort). Read by the Bash wrapper after
  // ring_poll returns ABORT to decide whether to generate a checkpoint.
  uint8_t abort_reason ALIGNED(CACHE_LINE);

  // NEW: Orderer Ledger (The Checkpoint)
  uint8_t is_resume_mode ALIGNED(CACHE_LINE);
  volatile uint32_t resume_seq; // NEW: Seqlock counter
  uint64_t resume_horizon;
  uint64_t resume_stdout_bytes;
  uint64_t fallow_horizon_bytes; // NEW: Fallback for realtime mode
  uint32_t resume_jagged_count;
  struct IntervalNode resume_jagged[1024];

  uint32_t poisoned_count ALIGNED(CACHE_LINE);

  // v3.5: 1-based limit cutoff major ID (0 = unset, M+1 = chunk M crossed the -n limit)
  volatile uint64_t limit_cutoff_major ALIGNED(CACHE_LINE);

  // W-PY28: Per-worker transaction records (universal Tier-1/2/3 recovery).
  // Each worker publishes its in-flight batch identity at claim time
  // (release) and clears it at ack time (release). The parent reads a
  // dead worker's record (acquire) to recover the orphan batch —
  // no EXIT trap, no trap-ACK, no grace timeout. Additive: all
  // existing fields above are untouched; only this array is new.
  // Each element is exactly one engine cache line (128B, asserted
  // below); the array itself is cache-line aligned so elements never
  // straddle lines (no false sharing between workers/parent).
  struct WorkerTxn worker_txn[MAX_TXN_WORKERS] ALIGNED(CACHE_LINE);

  struct ChunkMeta meta_ring[META_RING_SIZE];

  // G3-closure: DPL launch attestation (additive tail). Written ONLY by the
  // DPL entry point after full argument validation, token stored LAST with
  // release semantics; read by the surviving parent after ingest reap via
  // ring_dpl_launch. 0 = no DPL launch attested this run.
  uint64_t dpl_launch_token ALIGNED(CACHE_LINE);   /* 0 none, 1 fresh attested */
  uint64_t dpl_launch_infd;
  uint64_t dpl_launch_outfd;
  uint64_t dpl_launch_global_nodes;
  uint64_t dpl_launch_q;
  uint64_t dpl_launch_mode_code;                    /* 1 = aware, 2 = blind */
  uint64_t dpl_launch_zero_copy;                    /* 0 off, 1 ladder, 2 pread-only */
  uint64_t dpl_launch_src_base;                     /* inherited source offset at launch */
  uint64_t dpl_launch_degraded;                     /* R5c: 1 once any executor degraded (EPERM mempolicy) */
  uint64_t dpl_launch_selected_mask[8];             /* 512-node bitmask */
};

// SharedState: Per-NUMA-socket lock-free ring and state counters.
// This enforces "Conservation of Momentum" - each socket manages its own data
// river. Workers on node i read from state[i]. Variables are CACHE_LINE aligned
// to prevent false-sharing ping-pong between cores on the fast path.
struct SharedState {
  uint64_t chunk_queue_head ALIGNED(CACHE_LINE);
  uint8_t _pad_cq_head[CACHE_LINE - sizeof(uint64_t)];

  uint64_t chunk_ready_head ALIGNED(CACHE_LINE);
  uint8_t _pad_cr_head[CACHE_LINE - sizeof(uint64_t)];

  uint64_t chunk_queue_tail ALIGNED(CACHE_LINE);
  uint8_t _pad_cq_tail[CACHE_LINE - sizeof(uint64_t)];

  uint64_t chunk_queue[META_RING_SIZE];

  /* F-NUMA1: per-node indexer progress (last fully consumed chunk
   * major, relaxed). The ingest meta-lifetime bound reads this to
   * keep the global publish frontier within META_RING_SIZE/2 of the
   * oldest indexer-unread chunk, so a ChunkMeta slot can never be
   * recycled (same slot mod META_RING_SIZE) before every reader is
   * done with it. Without the bound, a stalled node holds
   * claimed-but-unread chunks while the frontier laps it by a full
   * ring: readers then stamp batches with a future major (dup keys
   * + gap at the victim major → the C orderer drops the tail,
   * silent partial output, exit 0). Published once per consumed
   * chunk; reset to 0 at init (conservative: pins the first 2048). */
  uint64_t indexer_major ALIGNED(CACHE_LINE);
  uint8_t _pad_indexer_major[CACHE_LINE - sizeof(uint64_t)];

  /* F-NUMA1: per-node scanner progress (latest successfully claimed
   * chunk major, relaxed). The ingest meta-lifetime bound pins on
   * min(indexer_major, scan_claim_major): the indexer can race far
   * ahead of its scanner (fast pread search vs shield-stalled scan),
   * so indexer progress alone does not bound the scanner's reads —
   * nine consecutive +4096-stale first-reads were observed on a node
   * whose indexer had long moved on. Published at every successful
   * claim (with the meta snapshot); abandon paths (F15 over-claim
   * continue) publish nothing, leaving a conservative stale-low pin
   * that self-heals on the next claim. */
  uint64_t scan_claim_major ALIGNED(CACHE_LINE);
  uint8_t _pad_scan_claim_major[CACHE_LINE - sizeof(uint64_t)];

  uint64_t read_idx ALIGNED(CACHE_LINE);
  uint8_t _pad_read_idx[CACHE_LINE - sizeof(uint64_t)];

  uint64_t write_idx ALIGNED(CACHE_LINE);
  uint8_t _pad_write_idx[CACHE_LINE - sizeof(uint64_t)];

  uint64_t total_lines_consumed ALIGNED(CACHE_LINE);
  uint8_t _pad_lines[CACHE_LINE - sizeof(uint64_t)];

  uint32_t active_waiters ALIGNED(CACHE_LINE);
  uint8_t _pad_waiters[CACHE_LINE - sizeof(uint32_t)];

  uint64_t active_workers ALIGNED(CACHE_LINE);
  uint64_t global_scanned;
  uint64_t tail_idx;
  uint8_t scanner_finished;
  uint8_t fallow_active;
  uint8_t ingest_complete;
  uint8_t emergency_abort;
  // v3.3: set to 1 (release) by ring_escrow_put_main whenever a packet is
  // deposited; cleared to 0 (release) by the first worker that drains the
  // pipe to EAGAIN.  Workers check this with a relaxed acquire on every
  // dlc_restart_loop iteration to re-arm tl_drain_escrow — zero syscall cost
  // on the hot path (stays 0 in cache for 99.9% of the run).
  uint8_t escrow_pending;

  uint32_t indexer_waiters ALIGNED(CACHE_LINE);
  uint32_t meta_waiters ALIGNED(CACHE_LINE);
  uint64_t min_idx;

  uint64_t cfg_w_start ALIGNED(CACHE_LINE);
  uint64_t cfg_w_max;
  uint64_t cfg_batch_start;
  uint64_t cfg_batch_max;
  uint64_t cfg_limit;
  uint64_t cfg_chunk_bytes;
  uint64_t cfg_line_max;
  int64_t cfg_timeout_us;
  uint8_t mode_byte;
  uint8_t fixed_workers;
  uint8_t fixed_batch;
  uint8_t numa_enabled;
  uint8_t exact_lines;
  uint8_t cfg_delim; // Record delimiter character (default '\n')
  uint32_t cfg_halt_count; // Absolute count threshold for halt
  uint32_t cfg_halt_pct;   // Percentage threshold for halt

  uint64_t current_batch_size ALIGNED(CACHE_LINE);
  uint64_t uma_ingest_offset ALIGNED(CACHE_LINE);
  uint64_t total_lines_scanned ALIGNED(CACHE_LINE);

  uint64_t stats_chunks_assigned ALIGNED(CACHE_LINE);
  uint64_t stats_chunks_processed;
  uint64_t stats_chunks_i_stole;
  uint64_t stats_chunks_stolen_from_me;

  uint64_t current_stall_meter ALIGNED(CACHE_LINE);
  uint64_t current_starve_meter;

  uint64_t offset_ring[RING_SIZE] ALIGNED(4096);
  uint64_t end_ring[RING_SIZE] ALIGNED(4096);
  uint64_t major_ring[RING_SIZE] ALIGNED(4096);
  uint32_t minor_ring[RING_SIZE] ALIGNED(4096);
  uint32_t lines_ring[RING_SIZE] ALIGNED(4096);

  // NEW: Dynamic Topology-Aware Steal Thresholds
  uint8_t steal_threshold[1024] ALIGNED(CACHE_LINE);
  uint8_t base_steal_threshold[1024]; // Stores baseline invariants
  uint32_t chunk_buffer_limit; // Dynamic limit (Ingest -> Scanner)
  // C0.7: per-node count of COMMITTED DATA frames. Appended at the END
  // of the struct so no existing field offset shifts (the mmap layout is
  // sized from sizeof(SharedState) * node_count, so growing the struct
  // is a pure extension).
  //
  // It counts COMMITTED, not WRITTEN, frames. A worker accumulates a
  // thread-local pending count and transfers it here ONLY after every
  // acknowledgement side effect has succeeded and immediately before
  // worker_txn_clear() publishes TXN_IDLE. A batch whose worker dies
  // first has its output truncated (ring_revert_output) and its pending
  // count discarded, so a rolled-back attempt never reaches this field.
  // Counting at write time instead would overcount every recovered run:
  // measured 2 writes : 1 committed record at one death, and 4 : 1 at
  // three.
  //
  // Written with __atomic_fetch_add(RELAXED): several workers share a
  // node, so a plain store would lose updates. Readers must snapshot
  // only once producers are quiescent -- RELEASE/ACQUIRE alone cannot
  // establish that, because quiescence is a lifecycle fact, not an
  // ordering property.
  _Atomic uint64_t committed_data_frames ALIGNED(CACHE_LINE);
};

static struct GlobalState *g_state = NULL;

/* ── Poison-index relay (cleanroom stats channel) ──────────────────────────
 *
 * The poison COUNT already reaches the parent: poisoned_count lives in
 * g_state, which fr_py_init maps MAP_SHARED precisely so forked children
 * share it, so a worker's atomic increment is visible in the launcher.
 * The batch INDICES have no such home -- the engine does not model poison
 * as a ring_poll event (the six events are ABORT/EOF/IGNORE/SPAWN/
 * TIMEOUT/TRAP_ACK), so nothing already carries them.
 *
 * Rather than grow GlobalState, relay them through the stats memfd the
 * launcher ALREADY creates for the scalar count, using one fixed slot per
 * worker. Each worker writes only its own slot, so there is no shared
 * writer and no atomic protocol beyond a release store of the count; the
 * launcher writes the header after joining every worker.
 *
 * The fd number arrives by environment rather than by config, for the
 * same reason FORKRUN_C_STDIN and FD_WORKER_W do: it is frontend
 * plumbing, not engine configuration, and getenv is valid post-fork where
 * running bash internals would not be.
 *
 * Entirely best-effort. Absent env var (every non-cleanroom run) means the
 * first call costs one getenv and then nothing; a full slot stops
 * recording rather than growing, so the relay is BOUNDED and cannot make
 * a run fail.
 *
 * The capacity constant lives HERE because _shim.c includes this file and
 * fr_py_poison_relay (defined in _shim.c) needs it. It is a #define, so it
 * creates no link dependency -- which is the point: ring.c must stay free
 * of shim symbols so the substrate canary can link it with
 * -Wl,--no-undefined and no shim present.
 */
#define FR_POISON_SLOT_U32 1024u   /* slot capacity in u32 indices */


static struct SharedState *state = NULL;

static inline void cleanup_waiter_state() {
  if (is_waiting_on_ring) {
    int node = (my_numa_node == -1) ? 0 : my_numa_node;
    if (state) {
      /* R5-18: CAS decrement, never wrap. The old guarded
       * check-then-subtract raced across processes: two cleanups
       * could both load 1 and both subtract, wrapping the gauge to
       * 0xFFFFFFFF -- which the scanner then committed as ~4e9 wake
       * tokens in one eventfd write (Track-1 wedge root cause).
       * Load; if 0 stop; CAS(v -> v-1); retry on contention. The
       * Python shim's popcount mirror remains a competing writer and
       * repairs any transient value at its next transition; this
       * loop ensures THIS writer can never create the wrap. */
      uint32_t _aw = atomic_load_relaxed(&state[node].active_waiters);
      while (_aw > 0 &&
             !__atomic_compare_exchange_n(&state[node].active_waiters,
                                          &_aw, _aw - 1, true,
                                          __ATOMIC_SEQ_CST,
                                          __ATOMIC_ACQUIRE)) {
        /* _aw reloaded by the failed CAS; retest the zero guard. */
      }
    }
    is_waiting_on_ring = false;
  }
}

// EMERGENCY SHUTDOWN: Global fire alarm sentry.
// Any thread (Worker or Orderer) can call this to trigger an immediate
// system-wide abort. It atomically flips emergency_abort to 1 (CAS ensures
// we only blast once), records the abort reason, then blasts ALL EOF
// eventfds to wake every sleeping poll across the engine.
// Data eventfds are left untouched to preserve the conservation laws of
// the ring.
//
// reason: 1 = downstream SIGPIPE / consumer closed pipe (clean exit,
//             no checkpoint needed)
//         2 = internal fault (worker crash, scanner death, OOM, etc. —
//             checkpoint IS needed)
static inline void pull_fire_alarm_reason(uint8_t reason) {
    if (!state) return;
    /* W-REL6-4.4: publish abort_reason BEFORE the CAS that gates
     * readers. The old order (CAS on emergency_abort, then store the
     * reason) let a reader observe abort==1 with a still-zero reason
     * (winner descheduled between the two). Election now rides the
     * reason word itself: the first reason-CAS wins and is visible
     * before emergency_abort is ever set, so any reader gated on
     * abort==1 observes a settled reason. Same single-attempt CAS
     * shape and orderings (no retry loop, no fence change); the
     * evfd blast still fires exactly once, for the winner. */
    if (reason != 0) {
        uint8_t expected = 0;
        if (!__atomic_compare_exchange_n(&g_state->abort_reason, &expected,
                                         reason, 0, __ATOMIC_SEQ_CST,
                                         __ATOMIC_RELAXED))
            return; /* another reason already published; its winner
                     * sets the abort flag (same liveness as before:
                     * losers never set it). */
    }
    uint8_t expected = 0;
    if (__atomic_compare_exchange_n(&state[0].emergency_abort, &expected, 1,
                                    0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
        // First caller wins: blast the EOF eventfds.
        uint64_t blast = 999999;
        for (uint32_t n = 0; n < allocated_num_nodes; n++) {
            if (evfd_eof_arr && evfd_eof_arr[n] >= 0)
                sys_write(evfd_eof_arr[n], &blast, 8);
        }
        if (evfd_ingest_eof >= 0) sys_write(evfd_ingest_eof, &blast, 8);
        if (evfd_chunk_done >= 0) sys_write(evfd_chunk_done, &blast, 8);
    }
}

// Backward-compatible wrapper: internal fault (reason = 2).
static inline void pull_fire_alarm(void) {
    pull_fire_alarm_reason(2);
}

#define OOM_WAIT_FOR_MEMORY(free_b_var, threshold, si_var, mu_var)             \
  do {                                                                         \
    int _oom_sleep_us = 1000;                                                  \
    int _oom_waited_us = 0;                                                    \
    while ((free_b_var) < (threshold) && _oom_waited_us < 30000000) {          \
      if (state && atomic_load_relaxed(&state[0].emergency_abort)) break;      \
      usleep(_oom_sleep_us);                                                   \
      _oom_waited_us += _oom_sleep_us;                                         \
      sysinfo(&(si_var));                                                      \
      (free_b_var) = (uint64_t)(si_var).freeram * (mu_var);                    \
      _oom_sleep_us += _oom_sleep_us >> 1;                                     \
      if (_oom_sleep_us > 100000)                                              \
        _oom_sleep_us = 100000;                                                \
    }                                                                          \
  } while (0)

static int get_cgroup_free_memory(uint64_t *free_mem) {
  char buf[128];
  int fd = open("/sys/fs/cgroup/memory.max", O_RDONLY);
  if (fd >= 0) {
    ssize_t n = sys_read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n > 0) {
      buf[n] = '\0';
      if (strncmp(buf, "max", 3) == 0)
        return -1;
      uint64_t max_val = strtoull(buf, NULL, 10);
      fd = open("/sys/fs/cgroup/memory.current", O_RDONLY);
      if (fd >= 0) {
        n = sys_read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n > 0) {
          buf[n] = '\0';
          uint64_t cur_val = strtoull(buf, NULL, 10);
          *free_mem = (max_val > cur_val) ? (max_val - cur_val) : 0;
          return 0;
        }
      }
    }
  }
  fd = open("/sys/fs/cgroup/memory/memory.limit_in_bytes", O_RDONLY);
  if (fd >= 0) {
    ssize_t n = sys_read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n > 0) {
      buf[n] = '\0';
      uint64_t max_val = strtoull(buf, NULL, 10);
      if (max_val > 9000000000000000000ULL)
        return -1;
      fd = open("/sys/fs/cgroup/memory/memory.usage_in_bytes", O_RDONLY);
      if (fd >= 0) {
        n = sys_read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n > 0) {
          buf[n] = '\0';
          uint64_t cur_val = strtoull(buf, NULL, 10);
          *free_mem = (max_val > cur_val) ? (max_val - cur_val) : 0;
          return 0;
        }
      }
    }
  }
  return -1;
}

static inline uint64_t get_effective_total_memory(void) {
  uint64_t mem_limit = 0;
  int fd = open("/sys/fs/cgroup/memory.max", O_RDONLY);
  if (fd >= 0) {
    char buf[64];
    ssize_t n = sys_read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n > 0) {
      buf[n] = '\0';
      if (strncmp(buf, "max", 3) != 0) {
        mem_limit = strtoull(buf, NULL, 10);
      }
    }
  }
  if (mem_limit == 0) {
    fd = open("/sys/fs/cgroup/memory/memory.limit_in_bytes", O_RDONLY);
    if (fd >= 0) {
      char buf[64];
      ssize_t n = sys_read(fd, buf, sizeof(buf) - 1);
      close(fd);
      if (n > 0) {
        buf[n] = '\0';
        uint64_t v = strtoull(buf, NULL, 10);
        if (v > 0 && v < 9000000000000000000ULL) mem_limit = v;
      }
    }
  }
  struct sysinfo si;
  if (sysinfo(&si) == 0) {
    uint64_t mu = (uint64_t)si.mem_unit ? si.mem_unit : 1;
    uint64_t host_ram = (uint64_t)si.totalram * mu;
    if (mem_limit == 0 || mem_limit > host_ram) mem_limit = host_ram;
  }
  return (mem_limit > 0) ? mem_limit : (1024ULL * 1024ULL * 1024ULL);
}

// ==============================================================================
// OOM PROTECTION AND MEMORY SENSING
// ==============================================================================


// Helper to get available memory (accounting for reclaimable cache like memfd)
static inline uint64_t get_mem_available(struct sysinfo *si) {
    uint64_t mem_avail = 0;
    int fd = open("/proc/meminfo", O_RDONLY);
    if (fd >= 0) {
        char buf[1024];
        ssize_t n = sys_read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n > 0) {
            buf[n] = '\0';
            char *p = strstr(buf, "MemAvailable:");
            if (p) {
                p += 13;
                while (*p == ' ' || *p == '\t') p++;
                mem_avail = strtoull(p, NULL, 10) * 1024ULL; // KB to Bytes
            }
        }
    }
    if (mem_avail > 0) return mem_avail;

    // Fallback for very old kernels without MemAvailable exposed
    uint64_t mu = (uint64_t)si->mem_unit ? si->mem_unit : 1;
    return ((uint64_t)si->freeram + (uint64_t)si->bufferram) * mu;
}

static inline void check_memory_pressure(uint64_t *total_moved,
                                         uint64_t *next_check,
                                         uint64_t oom_threshold) {
  if (*total_moved > *next_check) {
    uint64_t free_b = 0;
    if (get_cgroup_free_memory(&free_b) == 0) {
      if (free_b < oom_threshold && state) {
        int _oom_sleep_us = 1000;
        int _oom_waited_us = 0;
        while (free_b < oom_threshold && _oom_waited_us < 30000000) {
          if (atomic_load_relaxed(&state[0].emergency_abort)) break;
          usleep(_oom_sleep_us);
          _oom_waited_us += _oom_sleep_us;
          get_cgroup_free_memory(&free_b);
          _oom_sleep_us += _oom_sleep_us >> 1;
          if (_oom_sleep_us > 100000)
            _oom_sleep_us = 100000;
        }
      }
    } else {
      struct sysinfo si;
      if (sysinfo(&si) == 0) {
        free_b = get_mem_available(&si);
        if (free_b < oom_threshold && state) {
          int _oom_sleep_us = 1000;
          int _oom_waited_us = 0;
          while (free_b < oom_threshold && _oom_waited_us < 30000000) {
            if (atomic_load_relaxed(&state[0].emergency_abort)) break;
            usleep(_oom_sleep_us);
            _oom_waited_us += _oom_sleep_us;
            sysinfo(&si);
            free_b = get_mem_available(&si);
            _oom_sleep_us += _oom_sleep_us >> 1;
            if (_oom_sleep_us > 100000)
              _oom_sleep_us = 100000;
          }
        }
      }
    }
    // PHYSICS FIX: properly track next check boundary to prevent check spamming
    *next_check = *total_moved + 16 * 1024 * 1024;
  }
}

#define S_DIS 0
#define S_MIN 1
#define S_DEF 2
#define S_MAX 4
#define S_USER 8

#define SH_W_A 0
#define SH_W_B 4
#define SH_L_A 8
#define SH_L_B 12
#define SH_B_A 16
#define SH_B_B 20
#define SH_STDIN 24
#define SH_BMODE 25

#define M_W_A (0xF << SH_W_A)
#define M_W_B (0xF << SH_W_B)
#define M_L_A (0xF << SH_L_A)
#define M_L_B (0xF << SH_L_B)
#define M_B_A (0xF << SH_B_A)
#define M_B_B (0xF << SH_B_B)
#define M_STDIN (1 << SH_STDIN)
#define M_BMODE (1 << SH_BMODE)

#define M_W_ALL (M_W_A | M_W_B)
#define M_L_ALL (M_L_A | M_L_B)
#define M_B_ALL (M_B_A | M_B_B)

// Helper to determine the actual usable CPU count, respecting taskset (affinity)
// and container/HPC fractional cgroup quotas.
static uint64_t get_logical_cores() {
  uint64_t affinity_cores = 0;
  cpu_set_t cpuset;
  CPU_ZERO(&cpuset);

  // 1. Check CPU Affinity Mask (Catches Slurm taskset & cpuset confinement)
  if (sched_getaffinity(0, sizeof(cpu_set_t), &cpuset) == 0) {
    affinity_cores = CPU_COUNT(&cpuset);
  }
  if (affinity_cores == 0) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    affinity_cores = (n > 0) ? (uint64_t)n : 1;
  }

  uint64_t quota_cores = (uint64_t)-1; // Default: Unlimited
  char buf[128];

  // 2. Check cgroups v2 (cpu.max)
  int fd = open("/sys/fs/cgroup/cpu.max", O_RDONLY);
  if (fd >= 0) {
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n > 0) {
      buf[n] = '\0';
      if (strncmp(buf, "max", 3) != 0) {
        long long quota = 0, period = 0;
        if (sscanf(buf, "%lld %lld", &quota, &period) == 2 && period > 0 && quota > 0) {
          quota_cores = (quota + period - 1) / period; // Ceiling division
        }
      }
    }
  } else {
    // 3. Fallback to cgroups v1 (cpu.cfs_quota_us)
    fd = open("/sys/fs/cgroup/cpu/cpu.cfs_quota_us", O_RDONLY);
    if (fd >= 0) {
      ssize_t n = read(fd, buf, sizeof(buf) - 1);
      close(fd);
      if (n > 0) {
        buf[n] = '\0';
        long long quota = atoll(buf);
        if (quota > 0) {
          int pfd = open("/sys/fs/cgroup/cpu/cpu.cfs_period_us", O_RDONLY);
          if (pfd >= 0) {
            n = read(pfd, buf, sizeof(buf) - 1);
            close(pfd);
            if (n > 0) {
              buf[n] = '\0';
              long long period = atoll(buf);
              if (period > 0) {
                quota_cores = (quota + period - 1) / period; // Ceiling division
              }
            }
          }
        }
      }
    }
  }

  // The actual limit is the stricter of the two (Affinity vs. Quota)
  uint64_t final_cores = (quota_cores < affinity_cores) ? quota_cores : affinity_cores;
  return (final_cores > 0) ? final_cores : 1;
}

static uint64_t get_v_def(const char *type, bool stdin_mode) {
  if (!strcmp(type, "workers"))
    return get_logical_cores();
  if (!strcmp(type, "lines"))
    return 4096;
  if (!strcmp(type, "bytes")) {
    uint64_t l2 = get_cache_bytes();
    if (stdin_mode)
      return (l2 < (1ULL << 19)) ? l2 : (1ULL << 19);
    uint64_t arg = get_arg_max_bytes();
    return (l2 < arg) ? l2 : arg;
  }
  return 1;
}

static uint64_t get_v_max(const char *type, bool stdin_mode) {
  if (!strcmp(type, "workers"))
    return get_logical_cores() * 2;
  if (!strcmp(type, "lines"))
    return 65536;
  if (!strcmp(type, "bytes")) {
    if (stdin_mode) {
      uint64_t l2 = get_cache_bytes();
      return (l2 < (1ULL << 20)) ? l2 : (1ULL << 20);
    } else
      return get_arg_max_bytes();
  }
  return 1;
}

static uint32_t cfg_state = 0;
static uint64_t user_vals[6] = {0};

static void apply_config(char type, char sub, const char *arg) {
  uint32_t set_mask = 0;
  int val_code = S_USER;
  uint64_t u_val = 0;

  if (strcmp(arg, "x") == 0) {
    if (type == 1) {
      set_mask |= M_BMODE;
    }
  } else {
    if (arg[0] == '\0')
      val_code = S_DEF;
    else if (strcmp(arg, "0") == 0)
      val_code = S_DEF;
    else if (strcmp(arg, "-0") == 0)
      val_code = S_MIN;
    else if (strcmp(arg, "+0") == 0)
      val_code = S_MAX;
    else if (strcmp(arg, "-1") == 0)
      val_code = S_MAX;
    else {
      val_code = S_USER;
      u_val = (uint64_t)atoll(arg);
      if (u_val < 1)
        u_val = 1;
    }

    if (type == 1) {
      cfg_state &= ~M_BMODE;
      cfg_state &= ~M_B_ALL;
    }
    if (type == 2) {
      cfg_state |= M_BMODE;
      cfg_state |= M_STDIN;
      cfg_state &= ~M_L_ALL;
    }

#define APPLY_SLOT(idx_u, sh)                                                  \
  do {                                                                         \
    if (val_code == S_USER) {                                                  \
      user_vals[idx_u] = u_val;                                                \
      set_mask |= (S_USER << sh);                                              \
    } else {                                                                   \
      set_mask |= (val_code << sh);                                            \
    }                                                                          \
  } while (0)

    if (type == 0) {
      if (sub == 0 || sub == 1) {
        cfg_state &= ~M_W_A;
        APPLY_SLOT(0, SH_W_A);
      }
      if (sub == 0 || sub == 2) {
        cfg_state &= ~M_W_B;
        APPLY_SLOT(1, SH_W_B);
      }
    }
    if (type == 1) {
      if (sub == 0 || sub == 1) {
        cfg_state &= ~M_L_A;
        APPLY_SLOT(2, SH_L_A);
      }
      if (sub == 0 || sub == 2) {
        cfg_state &= ~M_L_B;
        APPLY_SLOT(3, SH_L_B);
      }
    }
    if (type == 2) {
      if (sub == 0 || sub == 1) {
        cfg_state &= ~M_B_A;
        APPLY_SLOT(4, SH_B_A);
      }
      if (sub == 0 || sub == 2) {
        cfg_state &= ~M_B_B;
        APPLY_SLOT(5, SH_B_B);
      }
    }
  }
  cfg_state |= set_mask;
}

// ==============================================================================
// 3. LIFECYCLE (Init & Destroy)
// ==============================================================================

static int ring_init_main(int argc, char **argv) {
  const char *dbg_env = get_string_value("FORKRUN_DEBUG");
  if (dbg_env && (strcmp(dbg_env, "1") == 0 || strcmp(dbg_env, "true") == 0)) {
    g_debug = 1;
    fprintf(stderr, "forkrun[DEBUG] Enabled\n");
  } else
    g_debug = 0;

  /* Track 3: NUMA-blind DPL (see g_numa_blind).  Assigned (not OR-ed)
   * so every init epoch starts from the caller's explicit request;
   * forked children inherit the value. */
  {
    const char *blind_env = get_string_value("FORKRUN_NUMA_BLIND");
    /* Substrate stub fallback (R5-05): get_string_value is a NULL
     * stub in the Python substrate, so in-process blind arming via
     * setenv was silently inert -- g_numa_blind stayed 0 and
     * indexers/scanners/workers remained pinned in Python blind
     * runs (half-blind). Mirrors fr_dist_report_path's fallback. */
    if (!blind_env) blind_env = getenv("FORKRUN_NUMA_BLIND");
    g_numa_blind = (blind_env && strcmp(blind_env, "1") == 0) ? 1 : 0;
  }

  global_num_nodes = 0;
  g_explicit_pinning = 0; // NEW
  for (int i = 1; i < argc; i++) {
    if (strncmp(argv[i], "--numa-map=", 11) == 0) {
      g_explicit_pinning = 1; // NEW
      global_num_nodes = 1;
      for (const char *c = argv[i] + 11; *c; c++)
        if (*c == ',')
          global_num_nodes++;

      if (g_logical_to_phys_map)
        free(g_logical_to_phys_map);
      g_logical_to_phys_map = malloc(global_num_nodes * sizeof(uint32_t));
      if (!g_logical_to_phys_map)
        return EXECUTION_FAILURE;
      const char *p = argv[i] + 11;
      for (uint32_t j = 0; j < global_num_nodes; j++) {
        g_logical_to_phys_map[j] = (uint32_t)strtoul(p, (char **)&p, 10);
        if (*p == ',')
          p++;
      }
    }
  }

  if (global_num_nodes == 0 || g_logical_to_phys_map == NULL) {
    global_num_nodes = 1;
    if (g_logical_to_phys_map)
      free(g_logical_to_phys_map);
    g_logical_to_phys_map = malloc(sizeof(uint32_t));
    if (!g_logical_to_phys_map)
      return EXECUTION_FAILURE;
    g_logical_to_phys_map[0] = 0;
  }

    // C3-fix: meta_ring in-flight bound. 512 logical nodes leaves safe headroom.
  if (global_num_nodes > FR_MAX_LOGICAL_NODES) {
    builtin_error("forkrun: --nodes=@N above %u is not supported (meta_ring capacity); got %u", (unsigned)FR_MAX_LOGICAL_NODES, global_num_nodes);
    if (g_logical_to_phys_map) {
      free(g_logical_to_phys_map);
      g_logical_to_phys_map = NULL;
    }
    return EXECUTION_FAILURE;
  }

  char node_buf[32];
  snprintf(node_buf, sizeof(node_buf), "%u", global_num_nodes);
  bind_variable("FORKRUN_NUM_NODES", node_buf, 0);

  if (g_state != NULL) {
    if (global_num_nodes != allocated_num_nodes && global_num_nodes != 0) {
      builtin_error(
          "forkrun: cannot change --nodes without calling ring_destroy first");
      return EXECUTION_FAILURE;
    }
    atomic_store_relaxed(&g_state->ingest_publish_idx, 0);
    /* Stale-attestation hygiene (review-4): a reused segment must
     * never carry a previous run's launch record. */
    atomic_store_relaxed(&g_state->dpl_launch_token, 0);
    atomic_store_relaxed(&g_state->dpl_launch_zero_copy, 0);
    atomic_store_relaxed(&g_state->dpl_launch_src_base, 0);
    atomic_store_relaxed(&g_state->dpl_launch_degraded, 0);
    /* R5-09: clear every attestation word on the reuse path so no
     * stale field survives into a token==0 observation. */
    atomic_store_relaxed(&g_state->dpl_launch_infd, 0);
    atomic_store_relaxed(&g_state->dpl_launch_outfd, 0);
    atomic_store_relaxed(&g_state->dpl_launch_global_nodes, 0);
    atomic_store_relaxed(&g_state->dpl_launch_q, 0);
    atomic_store_relaxed(&g_state->dpl_launch_mode_code, 0);
    for (int _w = 0; _w < 8; _w++) atomic_store_relaxed(&g_state->dpl_launch_selected_mask[_w], 0);
    atomic_store_relaxed(&g_state->ingest_eof_idx, ~(uint64_t)0);
    g_state->abort_reason = 0;
    g_state->is_resume_mode = 0;
    g_state->resume_seq = 0;
    g_state->resume_horizon = 0;
    g_state->resume_stdout_bytes = 0;
    g_state->fallow_horizon_bytes = 0;
    g_state->resume_jagged_count = 0;
    g_state->poisoned_count = 0;
    g_state->limit_cutoff_major = 0;
    memset(g_worker_deadlines, 0, sizeof(g_worker_deadlines));

    // PHYSICS FIX: Comprehensively drain all eventfds to prevent false EOFs
    // and spurious wakeups from previous invocations.
    // (R5-13 adjudication: this init-boundary drain is the SOLE OWNER
    // resetting its own eventfds between runs -- no waiter is live.
    // It is not a waiter drain; EOF_PROTOCOL Sec.2's never-read rule
    // binds waiters during a run, which is why the DPL wait paths no
    // longer drain evfd_ingest_eof.)
    uint64_t _drain;
    while (sys_read(evfd_ingest_eof, &_drain, 8) > 0) {
    }
    while (sys_read(evfd_ingest_data, &_drain, 8) > 0) {
    }
    while (sys_read(evfd_chunk_done, &_drain, 8) > 0) {
    }

    for (uint32_t n = 0; n < global_num_nodes; n++) {
      if (evfd_eof_arr && evfd_eof_arr[n] >= 0)
        while (sys_read(evfd_eof_arr[n], &_drain, 8) > 0) {
        }
      if (evfd_data_arr && evfd_data_arr[n] >= 0)
        while (sys_read(evfd_data_arr[n], &_drain, 8) > 0) {
        }
      if (evfd_indexer_arr && evfd_indexer_arr[n] >= 0)
        while (sys_read(evfd_indexer_arr[n], &_drain, 8) > 0) {
        }
      if (evfd_meta_arr && evfd_meta_arr[n] >= 0)
        while (sys_read(evfd_meta_arr[n], &_drain, 8) > 0) {
        }

      atomic_store_relaxed(&state[n].chunk_queue_head, 0);
      atomic_store_relaxed(&state[n].chunk_ready_head, 0);
      atomic_store_relaxed(&state[n].chunk_queue_tail, 0);
      atomic_store_relaxed(&state[n].indexer_major, 0);
      atomic_store_relaxed(&state[n].scan_claim_major, 0);
      atomic_store_relaxed(&state[n].read_idx, 0);
      atomic_store_relaxed(&state[n].write_idx, 0);
      atomic_store_relaxed(&state[n].ingest_complete, 0);
      atomic_store_relaxed(&state[n].total_lines_consumed, 0);
      atomic_store_relaxed(&state[n].global_scanned, 0);
      atomic_store_relaxed(&state[n].min_idx, 0);
      atomic_store_relaxed(&state[n].fallow_active, 0);
      atomic_store_relaxed(&state[n].emergency_abort, 0);
      atomic_store_relaxed(&state[n].escrow_pending, 0);
      atomic_store_relaxed(&state[n].tail_idx, 0);
      atomic_store_relaxed(&state[n].scanner_finished, 0);
      atomic_store_relaxed(&state[n].stats_chunks_assigned, 0);
      atomic_store_relaxed(&state[n].stats_chunks_processed, 0);
      atomic_store_relaxed(&state[n].stats_chunks_i_stole, 0);
      atomic_store_relaxed(&state[n].stats_chunks_stolen_from_me, 0);

      // Reset waiters to prevent spurious initial early flushes
      atomic_store_relaxed(&state[n].active_waiters, 0);
      atomic_store_relaxed(&state[n].indexer_waiters, 0);
      atomic_store_relaxed(&state[n].meta_waiters, 0);

      // Reset PID Controller / Flow State
      atomic_store_relaxed(&state[n].active_workers, 0); // Rely on Bash 'ring_worker inc'
      atomic_store_relaxed(&state[n].current_batch_size, 0);
      atomic_store_relaxed(&state[n].uma_ingest_offset, 0);
      atomic_store_relaxed(&state[n].total_lines_scanned, 0);

      state[n].offset_ring[0] = 0;
      if (fd_escrow_r && fd_escrow_r[n] >= 0) {
        char dump[1024];
        while (sys_read(fd_escrow_r[n], dump, sizeof(dump)) > 0) {
        }
      }
    }
  } else {
    allocated_num_nodes = global_num_nodes;

  // --- PHYSICS FIX: Force g_state size to pad out to a 4K boundary ---
  long pg_sz = sysconf(_SC_PAGESIZE);
  uint64_t align_sz = (pg_sz > 0) ? (uint64_t)pg_sz : 4096ULL;

  size_t global_size = (sizeof(struct GlobalState) + align_sz - 1) & ~(align_sz - 1);

  size_t total_size =
      global_size + (sizeof(struct SharedState) * global_num_nodes);
  total_size = (total_size + align_sz - 1) & ~(align_sz - 1);

  void *p = mmap(NULL, total_size, PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) {
    builtin_error("mmap: %s", strerror(errno));
    return EXECUTION_FAILURE;
  }
  // PHYSICS: This is a MAP_SHARED anonymous mapping, so the kernel backs it with
  // shmem. Hint MADV_HUGEPAGE so it can be promoted to Shmem Transparent Huge
  // Pages when /sys/kernel/mm/transparent_hugepage/shmem_enabled == 'advise'
  // (best-effort; failure here is harmless and intentionally ignored).
  madvise(p, total_size, MADV_HUGEPAGE);
  check_thp_shmem_config();

  g_state = (struct GlobalState *)p;
  // Step exactly 'global_size' bytes forward so state stays 4096-aligned
  state = (struct SharedState *)((char *)p + global_size);
  atomic_store_relaxed(&g_state->ingest_eof_idx, ~(uint64_t)0);
  g_state->limit_cutoff_major = 0;
  }

  // Config register: 0xBBLLWW where BB=bytes, LL=lines, WW=workers
  // Each pair is (upper nibble = max policy, lower nibble = start policy)
  // Nibble codes: 0=disabled 1=literal-1 2=default-max 3=hard-max 8=user-val
  cfg_state =
      0x202121; // DEFAULT: bytes=off/def, lines=1..4096, workers=1..$nproc
  int stdin_explicit = -1;
  const char *out_array_name = NULL;
  uint64_t parsed_limit = 0;
  int64_t parsed_timeout = -1;
  uint8_t parsed_exact_lines = 0;
  uint8_t parsed_delim = '\n';
  uint32_t parsed_halt_count = 0;
  uint32_t parsed_halt_pct = 0;

  for (int i = 1; i < argc; i++) {
    const char *arg = argv[i];
    if (strncmp(arg, "--workers=", 10) == 0)
      apply_config(0, 0, arg + 10);
    else if (strncmp(arg, "--workers0=", 11) == 0)
      apply_config(0, 1, arg + 11);
    else if (strncmp(arg, "--workers-max=", 14) == 0)
      apply_config(0, 2, arg + 14);
    else if (strncmp(arg, "--lines=", 8) == 0)
      apply_config(1, 0, arg + 8);
    else if (strncmp(arg, "--lines0=", 9) == 0)
      apply_config(1, 1, arg + 9);
    else if (strncmp(arg, "--lines-max=", 12) == 0)
      apply_config(1, 2, arg + 12);
    else if (strncmp(arg, "--bytes=", 8) == 0)
      apply_config(2, 0, arg + 8);
    else if (strncmp(arg, "--bytes0=", 9) == 0)
      apply_config(2, 1, arg + 9);
    else if (strncmp(arg, "--bytes-max=", 12) == 0)
      apply_config(2, 2, arg + 12);
    else if (strncmp(arg, "--limit=", 8) == 0)
      parsed_limit = (uint64_t)atoll(arg + 8);
    else if (strncmp(arg, "--timeout=", 10) == 0)
      parsed_timeout = atoll(arg + 10);
    else if (strncmp(arg, "--greedy", 8) == 0)
      parsed_timeout = 0;
    else if (strncmp(arg, "--exact-lines", 13) == 0)
      parsed_exact_lines = 1;
    else if (strncmp(arg, "--out=", 6) == 0)
      out_array_name = arg + 6;
    else if (strncmp(arg, "--stdin", 7) == 0)
      stdin_explicit = 1;
    else if (strncmp(arg, "--no-stdin", 10) == 0)
      stdin_explicit = 0;
    else if (strncmp(arg, "--delim=", 8) == 0)
      parsed_delim = (uint8_t)arg[8];
    else if (strncmp(arg, "--halt=", 7) == 0) {
      const char *val = arg + 7;
      const char *num_ptr = val;

      // Handle GNU Parallel syntax: "now,fail=10", "soon,fail=10", "fail=10", or just "10"
      const char *fail_ptr = strstr(val, "fail=");
      if (fail_ptr) num_ptr = fail_ptr + 5;
      else if (strncmp(val, "now,", 4) == 0) num_ptr = val + 4;
      else if (strncmp(val, "soon,", 5) == 0) num_ptr = val + 5;

      if (strchr(num_ptr, '%')) {
        parsed_halt_pct = atoi(num_ptr);
      } else {
        parsed_halt_count = atoi(num_ptr);
      }
    }
    else if (strncmp(arg, "--nodes=", 8) != 0 &&
             strncmp(arg, "--numa-map=", 11) != 0 && arg[0] != '-')
      out_array_name = arg;
  }

  if (stdin_explicit != -1) {
    if (stdin_explicit)
      cfg_state |= M_STDIN;
    else
      cfg_state &= ~M_STDIN;
  } else {
    if (cfg_state & M_BMODE)
      cfg_state |= M_STDIN;
    else
      cfg_state &= ~M_STDIN;
  }

  bool stdin_mode = (cfg_state & M_STDIN);
  bool byte_mode = (cfg_state & M_BMODE);

  uint64_t vals[6], defs[6], maxs[6];
  defs[0] = get_v_def("workers", false);
  maxs[0] = get_v_max("workers", false);
  defs[1] = defs[0];
  maxs[1] = maxs[0];
  defs[2] = get_v_def("lines", false);
  maxs[2] = get_v_max("lines", false);
  defs[3] = defs[2];
  maxs[3] = maxs[2];
  defs[4] = get_v_def("bytes", stdin_mode);
  maxs[4] = get_v_max("bytes", stdin_mode);
  defs[5] = defs[4];
  maxs[5] = maxs[4];

  for (int i = 0; i < 6; i++) {
    int code = (cfg_state >> (i * 4)) & 0xF;
    if (code == S_USER)
      vals[i] = user_vals[i];
    else if (code == S_MIN)
      vals[i] = 1;
    else if (code == S_DEF)
      vals[i] = defs[i];
    else if (code == S_MAX)
      vals[i] = maxs[i];
    else if (code == S_DIS)
      vals[i] = 0;
    else
      vals[i] = 1;
  }

  if (vals[0] > maxs[0])
    vals[0] = maxs[0];
  if (vals[1] > maxs[1])
    vals[1] = maxs[1];
  if (vals[0] > vals[1])
    vals[0] = vals[1];
  if (vals[0] == 0)
    vals[0] = 1;
  if (vals[2] > maxs[2])
    vals[2] = maxs[2];
  if (vals[3] > maxs[3])
    vals[3] = maxs[3];
  if (vals[2] > vals[3])
    vals[2] = vals[3];
  if (vals[4] > maxs[4])
    vals[4] = maxs[4];
  if (vals[5] > maxs[5])
    vals[5] = maxs[5];
  if (vals[4] > vals[5])
    vals[4] = vals[5];

  // Hard-max sentinel (-1/+0): ceiling must allow >= 2 workers per node,
  // even under --nodes=@N oversubscription beyond core count.
  {
    int wb_code = (cfg_state >> SH_W_B) & 0xF;
    if (global_num_nodes > 1 && wb_code == S_MAX &&
        vals[1] < (uint64_t)(2 * global_num_nodes))
      vals[1] = 2 * global_num_nodes;
  }

  for (uint32_t n = 0; n < global_num_nodes; n++) {
    uint64_t w_start_balanced = vals[0] / global_num_nodes;
    if (w_start_balanced < 1)
      w_start_balanced = 1;
    uint64_t w_max_balanced = vals[1] / global_num_nodes;
    if (w_max_balanced < 1)
      w_max_balanced = 1;

    state[n].cfg_w_start = w_start_balanced;
    state[n].cfg_w_max = w_max_balanced;
    state[n].mode_byte = byte_mode ? 1 : 0;
    state[n].numa_enabled = (global_num_nodes > 1) ? 1 : 0;
    state[n].exact_lines = parsed_exact_lines;
    state[n].cfg_delim = parsed_delim;
    state[n].cfg_halt_count = parsed_halt_count;
    state[n].cfg_halt_pct = parsed_halt_pct;
    state[n].cfg_limit = parsed_limit;
    state[n].cfg_timeout_us = parsed_timeout;
    atomic_store_relaxed(&state[n].chunk_buffer_limit, 4); // Default to 3 chunks active (limit = 4)

    if (byte_mode) {
      state[n].cfg_batch_start = vals[4];
      state[n].cfg_batch_max = (vals[5] > MAX_BATCH_LINES) ? MAX_BATCH_LINES : vals[5];
      state[n].cfg_chunk_bytes = vals[5];
      state[n].cfg_line_max = vals[5];
    } else {
      state[n].cfg_batch_start = vals[2];
      state[n].cfg_batch_max = (vals[3] > MAX_BATCH_LINES) ? MAX_BATCH_LINES : vals[3];
      int bb_code = (cfg_state >> SH_B_B) & 0xF;
      if (bb_code != S_DIS)
        state[n].cfg_line_max = vals[5];
      else
        state[n].cfg_line_max = maxs[4];
    }

    state[n].fixed_workers = (state[n].cfg_w_start == state[n].cfg_w_max);
    state[n].fixed_batch = (state[n].cfg_batch_start == state[n].cfg_batch_max);
    // memset already zeroed escrow_pending; explicit store for documentation.
    atomic_store_relaxed(&state[n].escrow_pending, 0);

    // Dynamic Topology-Aware Steal Thresholds from ACPI SRAT Table
    uint32_t phys_n = g_logical_to_phys_map ? g_logical_to_phys_map[n] : 0;
    char dist_path[256];
    snprintf(dist_path, sizeof(dist_path),
             "/sys/devices/system/node/node%u/distance", phys_n);
    int dist_fd = open(dist_path, O_RDONLY);
    char dist_buf[4096] = {0};
    if (dist_fd >= 0) {
      sys_read(dist_fd, dist_buf, sizeof(dist_buf) - 1);
      close(dist_fd);
    }

    for (uint32_t i = 0; i < global_num_nodes; i++) {
      uint32_t phys_i = g_logical_to_phys_map ? g_logical_to_phys_map[i] : 0;
      int dist = (n == i) ? 10 : 20;

      if (dist_buf[0] != '\0') {
        const char *p = dist_buf;
        for (uint32_t skip = 0; skip < phys_i && *p; skip++) {
          while (*p && !isspace((unsigned char)*p))
            p++;
          while (*p && isspace((unsigned char)*p))
            p++;
        }
        if (*p && isdigit((unsigned char)*p))
          dist = atoi(p);
      }

      // Physics Formula: 1 + (dist / 10)
      int thresh = 1 + (dist / 10);

      if (thresh < 2)
        thresh = 2;
      state[n].steal_threshold[i] = (uint8_t)thresh;
      state[n].base_steal_threshold[i] = (uint8_t)thresh; // Lock baseline
    }
  }

  if (evfd_data_arr == NULL) {
  evfd_data_arr = calloc(global_num_nodes, sizeof(int));
  evfd_eof_arr = calloc(global_num_nodes, sizeof(int));
  evfd_indexer_arr = calloc(global_num_nodes, sizeof(int));
  evfd_meta_arr = calloc(global_num_nodes, sizeof(int));
  fd_escrow_r = calloc(global_num_nodes, sizeof(int));
  fd_escrow_w = calloc(global_num_nodes, sizeof(int));

  if (!evfd_data_arr || !evfd_eof_arr || !evfd_indexer_arr || !evfd_meta_arr ||
      !fd_escrow_r || !fd_escrow_w) {
    builtin_error("forkrun: malloc failed during ring_init");
    return EXECUTION_FAILURE;
  }

  for (uint32_t i = 0; i < global_num_nodes; i++) {
    evfd_data_arr[i] = -1;
    evfd_eof_arr[i] = -1;
    evfd_indexer_arr[i] = -1;
    evfd_meta_arr[i] = -1;
    fd_escrow_r[i] = -1;
    fd_escrow_w[i] = -1;
  }

  for (uint32_t n = 0; n < global_num_nodes; n++) {
    evfd_data_arr[n] = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK | EFD_SEMAPHORE);
    evfd_eof_arr[n] = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    evfd_indexer_arr[n] =
        eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK | EFD_SEMAPHORE);
    evfd_meta_arr[n] = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK | EFD_SEMAPHORE);

    if (evfd_data_arr[n] < 0 || evfd_eof_arr[n] < 0 ||
        evfd_indexer_arr[n] < 0 || evfd_meta_arr[n] < 0) {
        builtin_error("forkrun: eventfd creation failed (FD limit reached?)");
        ring_destroy_main(0, NULL);
        return EXECUTION_FAILURE;
    }

    int pfd[2];
    if (pipe(pfd) == 0) {
      fcntl(pfd[0], F_SETFL, O_NONBLOCK);
      fcntl(pfd[1], F_SETFL, O_NONBLOCK);
      fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
      fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
      fcntl(pfd[1], F_SETPIPE_SZ, 1048576);
      fd_escrow_r[n] = pfd[0];
      fd_escrow_w[n] = pfd[1];
    } else {
      /* W-REL5-D (D8): never run escrow-less silently (the first worker
       * death would return a bare FATAL with no diagnostic). Match the
       * eventfd failure above: loud error + teardown + init failure. */
      builtin_error("forkrun: escrow pipe creation failed (FD limit reached?)");
      ring_destroy_main(0, NULL);
      return EXECUTION_FAILURE;
    }

    // (Indexer death pipes are bash-owned — see the fd_escrow declaration
    // comment above. The engine creates no pipe here.)
  }

  evfd_ingest_data = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  evfd_ingest_eof = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  evfd_chunk_done = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK | EFD_SEMAPHORE);

  if (evfd_ingest_data < 0 || evfd_ingest_eof < 0 || evfd_chunk_done < 0) {
      builtin_error("forkrun: eventfd creation failed");
      ring_destroy_main(0, NULL);
      return EXECUTION_FAILURE;
  }
  }

  evfd_data = evfd_data_arr[0];
  fd_escrow[0] = fd_escrow_r[0];
  fd_escrow[1] = fd_escrow_w[0];

  char buf[32];
  snprintf(buf, sizeof(buf), "%d", evfd_data_arr[0]);
  bind_variable("EVFD_RING_DATA", buf, 0);
  snprintf(buf, sizeof(buf), "%d", evfd_ingest_data);
  bind_variable("EVFD_RING_INGEST_DATA", buf, 0);
  snprintf(buf, sizeof(buf), "%d", evfd_ingest_eof);
  bind_variable("EVFD_RING_INGEST_EOF", buf, 0);

  if (out_array_name) {
    SHELL_VAR *v = find_variable(out_array_name);
    if (v && !array_p(v)) {
      unbind_variable(out_array_name);
      v = NULL;
    }
    if (!v)
      v = make_new_array_variable((char *)out_array_name);
    if (!v) {
      ring_destroy_main(0, NULL);
      return EXECUTION_FAILURE;
    }

    // Calculate true total max workers across all nodes to prevent out-of-bounds
    uint64_t actual_total_w_max = 0;
    for (uint32_t n = 0; n < global_num_nodes; n++) {
        uint64_t w_max_balanced = vals[1] / global_num_nodes;
        if (w_max_balanced < 1) w_max_balanced = 1;
        actual_total_w_max += w_max_balanced;
    }

    int *created_fds = malloc(sizeof(int) * actual_total_w_max);
    if (!created_fds) {
      ring_destroy_main(0, NULL);
      return EXECUTION_FAILURE;
    }
    int created_cnt = 0;
    int failure = 0;
    for (uint64_t i = 0; i < actual_total_w_max; i++) {
      int fd = xcreate_anon_file("forkrun_out", true);
      if (fd >= 0) {
        created_fds[created_cnt++] = fd;
        char val[32];
        snprintf(val, sizeof(val), "%d", fd);
        bind_array_element(v, i, val, 0);
      } else {
        failure = 1;
        break;
      }
    }
    if (failure) {
      for (int k = 0; k < created_cnt; k++)
        close(created_fds[k]);
      free(created_fds);
      ring_destroy_main(0, NULL);
      return EXECUTION_FAILURE;
    }
    free(created_fds);
  }

  int probe_fd[2];
  int pipe_cap = 65536;
#if defined(O_CLOEXEC)
  if (pipe2(probe_fd, O_CLOEXEC) == 0) {
#else
  if (pipe(probe_fd) == 0) {
    fcntl(probe_fd[0], F_SETFD, FD_CLOEXEC);
    fcntl(probe_fd[1], F_SETFD, FD_CLOEXEC);
#endif
    int ret = fcntl(probe_fd[1], F_SETPIPE_SZ, 1048576);
    if (ret >= 0)
      pipe_cap = ret;
    else {
      ret = fcntl(probe_fd[1], F_GETPIPE_SZ);
      if (ret > 0)
        pipe_cap = ret;
    }
    close(probe_fd[0]);
    close(probe_fd[1]);
  }

  char var_buf[64];
  snprintf(var_buf, sizeof(var_buf), "%d", pipe_cap);
  bind_variable("RING_PIPE_CAPACITY", var_buf, 0);
  snprintf(var_buf, sizeof(var_buf), "%lu", state[0].cfg_line_max);
  bind_variable("RING_BYTES_MAX", var_buf, 0);

  return EXECUTION_SUCCESS;
}

static int ring_destroy_main(int argc, char **argv) {
  (void)argc;
  (void)argv;
  memset(g_worker_deadlines, 0, sizeof(g_worker_deadlines));
  if (g_state) {
    long pg_sz = sysconf(_SC_PAGESIZE);
    uint64_t align_sz = (pg_sz > 0) ? (uint64_t)pg_sz : 4096ULL;
    size_t global_size = (sizeof(struct GlobalState) + align_sz - 1) & ~(align_sz - 1);
    size_t total_size =
        global_size + (sizeof(struct SharedState) * allocated_num_nodes);
    total_size = (total_size + align_sz - 1) & ~(align_sz - 1);
    munmap(g_state, total_size);
    g_state = NULL;
    state = NULL;
  }
  if (evfd_data_arr) {
    for (uint32_t n = 0; n < allocated_num_nodes; n++) {
      if (evfd_data_arr[n] >= 0)
        close(evfd_data_arr[n]);
      if (evfd_eof_arr && evfd_eof_arr[n] >= 0)
        close(evfd_eof_arr[n]);
      if (evfd_indexer_arr && evfd_indexer_arr[n] >= 0)
        close(evfd_indexer_arr[n]);
      if (evfd_meta_arr && evfd_meta_arr[n] >= 0)
        close(evfd_meta_arr[n]);
      if (fd_escrow_r && fd_escrow_r[n] >= 0)
        close(fd_escrow_r[n]);
      if (fd_escrow_w && fd_escrow_w[n] >= 0)
        close(fd_escrow_w[n]);
    }
    free(evfd_data_arr);
    evfd_data_arr = NULL;
    if (evfd_eof_arr) {
      free(evfd_eof_arr);
      evfd_eof_arr = NULL;
    }
    if (evfd_indexer_arr) {
      free(evfd_indexer_arr);
      evfd_indexer_arr = NULL;
    }
    if (evfd_meta_arr) {
      free(evfd_meta_arr);
      evfd_meta_arr = NULL;
    }
    free(fd_escrow_r);
    fd_escrow_r = NULL;
    free(fd_escrow_w);
    fd_escrow_w = NULL;
  }
  if (g_logical_to_phys_map) {
    free(g_logical_to_phys_map);
    g_logical_to_phys_map = NULL;
  }
  if (evfd_ingest_data >= 0) {
    close(evfd_ingest_data);
    evfd_ingest_data = -1;
  }
  if (evfd_ingest_eof >= 0) {
    close(evfd_ingest_eof);
    evfd_ingest_eof = -1;
  }
  if (evfd_chunk_done >= 0) {
    close(evfd_chunk_done);
    evfd_chunk_done = -1;
  }
  unbind_variable("EVFD_RING_DATA");
  unbind_variable("EVFD_RING_INGEST_DATA");
  unbind_variable("EVFD_RING_INGEST_EOF");
  return EXECUTION_SUCCESS;
}

// ==============================================================================
// 4. NUMA INGEST
// ==============================================================================

// NUMA Ingest (Born-local): Reads data from stdin and splices it into a shared
// memfd. It applies `set_mempolicy(MPOL_BIND)` to physically place the data
// pages on a specific NUMA node *before* any worker touches them, thus
// enforcing "Conservation of Locality" and preventing cross-socket memory
// traffic. The target node is selected based on indexer backpressure (self
// load-balancing).

static int ring_numa_ingest_main(int argc, char **argv) {
  if (argc < 4)
    return EXECUTION_FAILURE;
  /* OPT-IN distributed pwrite_lazy NUMA ingest; default unchanged */
  {
    const char *fr_mode = (argc >= 5 && argv[4] && argv[4][0]) ? argv[4] : get_string_value("FORKRUN_NUMA_INGEST");
    if (fr_mode && strcmp(fr_mode, "distributed-pwrite-lazy") == 0)
      return ring_numa_ingest_distributed_pwrite_lazy_main(argc, argv);
  }
  int infd = atoi(argv[1]);
  int outfd = atoi(argv[2]);
  int num_nodes = atoi(argv[3]);
  if (num_nodes < 1)
    num_nodes = 1;
  // W-REL3/R17: clamp to the array bound, not 1024 — target_node
  // indexes state[]/evfd arrays sized for FR_MAX_LOGICAL_NODES.
  if (num_nodes > FR_MAX_LOGICAL_NODES)
    num_nodes = FR_MAX_LOGICAL_NODES;

  uint64_t chunk_size = 2 * 1024 * 1024ULL;

  // PHYSICS FIX: Small File NUMA Starvation Prevention
  // If the input is a regular file, scale the chunk size down to ensure every
  // NUMA socket receives at least 2 chunks during initial distribution.
  struct stat st;
  if (fstat(infd, &st) == 0) {
      if (S_ISFIFO(st.st_mode)) {
          fcntl(infd, F_SETPIPE_SZ, 1048576); // Expand pipe to 1MB
      } else if (S_ISREG(st.st_mode) && st.st_size > 0) {
          uint64_t ideal = (uint64_t)st.st_size / (uint64_t)(num_nodes * 2);
          if (ideal < chunk_size) {
              uint64_t p2 = 1ULL << fast_log2(ideal);
              chunk_size = (p2 < 4096) ? 4096 : p2;
          }
      }
  }

  if (state[0].mode_byte) {
    uint64_t L = state[0].cfg_batch_start;
    if (L > 0) {
      uint64_t mult = (chunk_size + L - 1) / L;
      chunk_size = mult * L;
    }
  }
  uint64_t min_batch_sz = (state[0].mode_byte && state[0].cfg_batch_start > 0) ? state[0].cfg_batch_start : 1;
  if (chunk_size > (FR_MINOR_MASK * min_batch_sz)) {
    chunk_size = FR_MINOR_MASK * min_batch_sz;
  }

  // --- OOM Protection Initialization ---
  uint64_t oom_threshold = 134217728;
  long threshold_div = 128;
  const char *s_div = get_string_value("RING_INGEST_DIVISOR");
  if (s_div) {
    long v = atol(s_div);
    if (v > 0)
      threshold_div = v;
  }
  oom_threshold = get_effective_total_memory() / (uint64_t)threshold_div;
  uint64_t total_moved = 0;
  uint64_t next_check = 16 * 1024 * 1024;
  // -------------------------------------

  uint64_t current_offset = 0;
  uint64_t current_major = 0;
  int last_target = -1;
  bool limit_reached_exit = false;

  // PHYSICS FIX: Geometric Accumulation Ramp
  uint64_t accum_target = (65536 > chunk_size) ? chunk_size : 65536; // Start at 64 KB floor (or chunk_size if smaller)
  uint32_t accum_count = 0;
  uint64_t bytes_to_current_node = 0;

  unsigned long test_mask = 1UL;
  bool numa_enabled =
      (syscall(__NR_set_mempolicy, MPOL_BIND, &test_mask, 64) == 0);
  if (numa_enabled)
    syscall(__NR_set_mempolicy, MPOL_DEFAULT, NULL, 0);
  const char *disable_mp = get_string_value("FORKRUN_DISABLE_MEMPOLY");
  if (disable_mp && strcmp(disable_mp, "1") == 0) {
    numa_enabled = false;
  }

#define BITS_PER_LONG (sizeof(unsigned long) * 8)
  uint32_t max_phys_id = 0;
  if (g_logical_to_phys_map) {
    for (int i = 0; i < num_nodes; i++)
      if (g_logical_to_phys_map[i] > max_phys_id)
        max_phys_id = g_logical_to_phys_map[i];
  }
  int mask_words = (max_phys_id / BITS_PER_LONG) + 1;
  unsigned long *nodemask = malloc(mask_words * sizeof(unsigned long));
  if (!nodemask)
    return EXECUTION_FAILURE;

  enum {
    TM_UNKNOWN = 0,
    TM_COPY_FILE_RANGE,
    TM_SENDFILE,
    TM_READ_WRITE
  } transfer_method = TM_UNKNOWN;
  char *bounce_buf = NULL;
  uint64_t one = 1;

  for (int i = 0; i < num_nodes * 2; i++) {
    sys_write(evfd_chunk_done, &one, 8);
  }
  bool probe_transferred = false;

#define NUMA_CHECK_SCANNERS_DONE() do { \
  if (atomic_load_relaxed(&state[0].emergency_abort)) { \
    limit_reached_exit = true; \
    goto ingest_done; \
  } \
  if (state[0].cfg_limit > 0) { \
    bool _all_done = true; \
    for (int _i = 0; _i < num_nodes; _i++) { \
      if (!atomic_load_acquire(&state[_i].scanner_finished)) { \
        _all_done = false; \
        break; \
      } \
    } \
    if (_all_done) { \
      limit_reached_exit = true; \
      goto ingest_done; \
    } \
    /* NEW: -n cutoff escape — the limit_cutoff_major is globally set,
       monotonic, and published-before-handoff (v3.5.0 ordering rule).
       Once set, the scanners past the cutoff run their skip path and
       finish WITHOUT consuming further input; ingest waiting for them
       while still feeding chunks creates a feed/finish standoff when
       the last pre-cutoff scanner's skip chain hasn't drained ingest's
       published tail. If ingest has already published AT or PAST the
       cutoff major, no future chunk can matter: exit now. */ \
    uint64_t _co = atomic_load_acquire(&g_state->limit_cutoff_major); \
    if (_co > 0 && current_major >= _co) { \
      limit_reached_exit = true; \
      goto ingest_done; \
    } \
  } \
} while(0)

  uint64_t last_global_stolen = 0;
  uint32_t current_buffer_limit = 4; // 3 chunks ahead
  uint32_t I_meter = 50;

  while (1) {
    NUMA_CHECK_SCANNERS_DONE();
    check_memory_pressure(&total_moved, &next_check, oom_threshold);

    bool need_new_target = false;
    if (last_target == -1) {
        need_new_target = true;
    } else if (bytes_to_current_node >= accum_target) {
        need_new_target = true;
    } else if (bytes_to_current_node >= 65536) {
        // Starvation Backpressure: if any OTHER node is empty, switch early
        for (int i = 0; i < num_nodes; i++) {
            if (i == last_target) continue;
            uint64_t h = atomic_load_relaxed(&state[i].chunk_queue_head);
            uint64_t t = atomic_load_relaxed(&state[i].chunk_queue_tail);
            if (h == t) {
                need_new_target = true;
                break;
            }
        }
    }

    int target_node = last_target;
    if (need_new_target) {
        int min_backlog = INT_MAX;
        for (int i = 0; i < num_nodes; i++) {
          int check = (last_target + 1 + i) % num_nodes;
          uint64_t h = atomic_load_relaxed(&state[check].chunk_queue_head);
          uint64_t t = atomic_load_relaxed(&state[check].chunk_queue_tail);
          int bl = (int)(h - t);
          if (bl < min_backlog) {
            min_backlog = bl;
            target_node = check;
          }
        }

        if (last_target != -1) {
            accum_count++;
            // Geometric Double: After N chunks, double the accumulation target
            if (accum_count >= (uint32_t)num_nodes) {
                accum_target *= 2;
                if (accum_target > chunk_size) accum_target = chunk_size;
                accum_count = 0;
            }
        }
        bytes_to_current_node = 0;
    }

    // DYNAMIC LIMIT GATING
    while (1) {
      uint64_t h = atomic_load_relaxed(&state[target_node].chunk_queue_head);
      uint64_t t = atomic_load_acquire(&state[target_node].chunk_queue_tail);
      if ((int64_t)(h - t) < current_buffer_limit)
        break;

      NUMA_CHECK_SCANNERS_DONE();

      struct pollfd pfd = {.fd = evfd_chunk_done, .events = POLLIN};
      if (poll(&pfd, 1, 10) > 0) {
        uint64_t v;
        sys_read(evfd_chunk_done, &v, 8);
      }
    }

    /* F-NUMA1: meta-ring lifetime bound. The queue caps above bound
     * per-node UNCLAIMED depth, but a node stalled with
     * claimed-but-unread chunks lets the global publish frontier lap
     * it by a full META_RING_SIZE: its ChunkMeta slot (same slot mod
     * 4096) is then recycled before it is read, and batches get
     * stamped with a future major (dup keys + gap at the victim
     * major → the C orderer drops the tail: silent partial output,
     * exit 0). Pin the frontier to < META_RING_SIZE/2 past the
     * oldest unread chunk on any node with unfinished work (head >
     * ready: published but indexer-unconsumed). The pin is
     * min(indexer_major, scan_claim_major): the indexer alone is
     * not sufficient, because it can race thousands of chunks ahead
     * of its shield-stalled scanner (observed: nine consecutive
     * +4096-stale first-reads on a node whose indexer had moved on;
     * scanner progress is published at every successful claim).
     * Both markers are conservative (stale reads stall more, never
     * less). Nodes with empty queues don't pin; EOF bypasses via the
     * break paths below, so this cannot deadlock a draining
     * pipeline. Scanner mid-chunk re-reads are covered separately by
     * the per-chunk meta snapshot (snapshot-once at claim, never
     * re-dereference meta-> for the same chunk). */
    while (1) {
      uint64_t oldest = current_major;
      bool pinned = false;
      for (int i = 0; i < num_nodes; i++) {
        /* F-NUMA1: qualify on ANY unfinished work — indexer-unread
         * (head > ready) OR scanner-unclaimed (head > tail). The
         * second clause is load-bearing: a node whose indexer
         * drained fully (head == ready) but whose scanner stalled
         * pre-claim holds unclaimed tickets whose metas still need
         * protection; head == ready alone would wrongly exclude it
         * (observed: thief stole such a ticket 4096 generations
         * later and read recycled meta). Drained nodes
         * (head <= min(ready, tail)) never pin. Liveness: a stuck
         * node's queue is drained by thieves (stealing advances
         * tail), which unpins it — backpressure, not deadlock. */
        uint64_t h = atomic_load_relaxed(&state[i].chunk_queue_head);
        uint64_t r = atomic_load_acquire(&state[i].chunk_ready_head);
        uint64_t t = atomic_load_relaxed(&state[i].chunk_queue_tail);
        uint64_t done = (r < t) ? r : t;
        if (h > done) {
          uint64_t m = atomic_load_relaxed(&state[i].indexer_major);
          uint64_t s = atomic_load_relaxed(&state[i].scan_claim_major);
          uint64_t pin = (m < s) ? m : s;
          if (!pinned || pin < oldest) {
            oldest = pin;
            pinned = true;
          }
        }
      }
      if (!pinned || current_major < oldest + (META_RING_SIZE / 2))
        break;

      NUMA_CHECK_SCANNERS_DONE();

      struct pollfd pfd = {.fd = evfd_chunk_done, .events = POLLIN};
      if (poll(&pfd, 1, 10) > 0) {
        uint64_t v;
        sys_read(evfd_chunk_done, &v, 8);
      }
    }

    // INFINITE EVENT-DRIVEN INGEST GATE
    struct pollfd pfds_gate[2] = {
        {.fd = infd, .events = POLLIN},
        {.fd = evfd_chunk_done, .events = POLLIN}
    };
    int p_res = poll(pfds_gate, 2, 10);
    if (p_res < 0) {
        if (errno != EINTR && errno != EAGAIN) {
            pull_fire_alarm_reason(2);
            break;
        }
        continue;
    }

    if (pfds_gate[1].revents & POLLIN) {
        uint64_t dummy;
        sys_read(evfd_chunk_done, &dummy, 8);
    }

    NUMA_CHECK_SCANNERS_DONE();

    if (!(pfds_gate[0].revents & (POLLIN | POLLHUP | POLLERR))) {
        continue;
    }

    // PHYSICS FIX: Only execute heavy NUMA lock syscalls if the target actually changed
    if (target_node != last_target && numa_enabled && num_nodes > 1) {
        uint32_t target_phys =
            g_logical_to_phys_map ? g_logical_to_phys_map[target_node] : 0;
        if (target_phys < mask_words * BITS_PER_LONG) {
          memset(nodemask, 0, mask_words * sizeof(unsigned long));
          nodemask[target_phys / BITS_PER_LONG] |=
              (1UL << (target_phys % BITS_PER_LONG));
          syscall(__NR_set_mempolicy, MPOL_BIND, nodemask,
                  mask_words * BITS_PER_LONG);
        }
    }

    ssize_t n = -1;

    if (transfer_method == TM_UNKNOWN) {
      if (numa_enabled && num_nodes > 1) {
        transfer_method = TM_READ_WRITE;
      } else {
        loff_t in_off = lseek(infd, 0, SEEK_CUR);
        if (in_off != (loff_t)-1) {
          n = copy_file_range(infd, NULL, outfd, NULL, chunk_size, 0);
          if (n >= 0) {
            transfer_method = TM_COPY_FILE_RANGE;
            probe_transferred = true;
          } else {
            n = sendfile(outfd, infd, NULL, chunk_size);
            if (n >= 0) {
              transfer_method = TM_SENDFILE;
              probe_transferred = true;
            }
          }
        }
        if (n < 0) {
          transfer_method = TM_READ_WRITE;
        }
      }
      if (transfer_method == TM_READ_WRITE && !bounce_buf) {
        bounce_buf = mmap(NULL, chunk_size, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (bounce_buf == MAP_FAILED) {
          bounce_buf = NULL; // Prevent invalid munmap in ingest_done
          free(nodemask);
          nodemask = NULL;   // A4.8: Prevent double-free in ingest_done
          builtin_error("forkrun: mmap failed for ingest bounce buffer (OOM)");
          limit_reached_exit = true;
          goto ingest_done;
        }
      }
    }

    if (transfer_method != TM_UNKNOWN && !probe_transferred) {
      switch (transfer_method) {
      case TM_COPY_FILE_RANGE:
        n = copy_file_range(infd, NULL, outfd, NULL, chunk_size, 0);
        break;
      case TM_SENDFILE:
        n = sendfile(outfd, infd, NULL, chunk_size);
        break;
      case TM_READ_WRITE: {
        ssize_t r = read(infd, bounce_buf, chunk_size);
        if (r < 0) {
          if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
             n = -1;
             break;
          }
          n = -1;
          break;
        }
        if (r == 0) {
          n = 0;
          break;
        }

        size_t written = 0;
        bool inner_fatal = false;
        while (written < (size_t)r) {
          ssize_t w = write(outfd, bounce_buf + written, r - written);
          if (w <= 0) {
            if (w < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
              if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfds_out[2] = {
                    {.fd = outfd, .events = POLLOUT},
                    {.fd = evfd_chunk_done, .events = POLLIN}
                };
                int p_out_res = poll(pfds_out, 2, 10);
                if (p_out_res < 0) {
                    if (errno == EINTR || errno == EAGAIN) continue;
                    if (errno == ENOMEM) {
                        usleep(10000); // Wait for memory, do NOT break loop
                        continue;
                    }
                    inner_fatal = true; // Hard unrecoverable error
                    pull_fire_alarm_reason(2);
                    break;
                }
                if (p_out_res > 0 && (pfds_out[1].revents & POLLIN)) {
                  uint64_t dummy;
                  sys_read(evfd_chunk_done, &dummy, 8);
                  NUMA_CHECK_SCANNERS_DONE();
                }
              } else {
                usleep(10);
              }
              continue;
            }
            if (w < 0 && (errno == ENOSPC || errno == ENOMEM)) {
              usleep(10000); // Wait for fallow
              continue;
            }
            inner_fatal = true;
            pull_fire_alarm_reason(2);
            break;
          }
          written += w;
        }

        if (inner_fatal) {
            n = -1;
            errno = EIO; // Override errno so the outer loop doesn't mistakenly retry and overwrite bounce_buf
        } else {
            n = r;
        }
      } break;
      default:
        break;
      }
    }
    probe_transferred = false; // A1: Reset one-shot flag so subsequent chunks run switch cleanly

    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
      if (errno == ENOSPC || errno == ENOMEM) {
        usleep(10000); // Catch ENOSPC on sendfile/copy_file_range
        continue;
      }
      pull_fire_alarm_reason(2);
      break; // Safe hard exit
    }
    if (n == 0)
      break;

    struct ChunkMeta *meta =
        &g_state->meta_ring[current_major & META_RING_MASK];
    meta->raw_offset = current_offset;
    meta->raw_length = n;
    meta->target_node = target_node;
    meta->major_id = current_major;
    atomic_store_relaxed(&meta->actual_end, 0);
    atomic_store_relaxed(&meta->cum_lines, 0); // v3.5: Initialize cum_lines flag

    struct SharedState *t_state = &state[target_node];
    uint64_t q_idx = atomic_load_relaxed(&t_state->chunk_queue_head);
    t_state->chunk_queue[q_idx & META_RING_MASK] = current_major;

    __atomic_store_n(&t_state->chunk_queue_head, q_idx + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_state->ingest_publish_idx, current_major + 1,
                     __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    __atomic_fetch_add(&t_state->stats_chunks_assigned, 1, __ATOMIC_RELAXED);

    uint64_t w = atomic_load_relaxed(&t_state->indexer_waiters);
    if (w > 0) {
      sys_write(evfd_indexer_arr[target_node], &w, 8);
    }

    last_target = target_node;
    current_offset += n;
    current_major++;
    total_moved += n;
    bytes_to_current_node += n;

    // TELEMETRY & AUTO-TUNING (Per-chunk evaluation)
    if (!state[0].mode_byte) {
        uint64_t current_global_stolen = 0;
        for (int i = 0; i < num_nodes; i++) {
            current_global_stolen += atomic_load_relaxed(&state[i].stats_chunks_i_stole);
        }

        // S is 1 if any node stole a chunk since the last loop, 0 otherwise.
        uint64_t S = (current_global_stolen > last_global_stolen) ? 1 : 0;
        uint64_t Si = current_global_stolen - last_global_stolen - S;
        last_global_stolen = current_global_stolen;

        // =========================================================================
        // 1. CALCULATE DYNAMIC BOUNDARIES & STEP RESOLUTION (4 -> 16 BASELINE)
        // =========================================================================
        uint64_t total_batches = 0;
        uint64_t total_workers = 0;
        for (uint32_t i = 0; i < (uint32_t)num_nodes; i++) {
            total_batches += atomic_load_relaxed(&state[i].write_idx);
            total_workers += atomic_load_relaxed(&state[i].active_workers);
        }

        uint64_t avg_worker_cnt = total_workers / num_nodes;
        if (avg_worker_cnt < 1) avg_worker_cnt = 1;

        uint32_t min_buf = 4; // Baseline floor

        if (total_batches > 0) {
            uint64_t num = current_offset * avg_worker_cnt;
            uint64_t den = chunk_size * total_batches * 2;
            if (den > 0) {
                uint64_t dyn_min = num / den;
                if (dyn_min < 4) dyn_min = 4;
                min_buf = (uint32_t)dyn_min;
            }
        }

        uint32_t step = min_buf / 8;
        if (step < 1) step = 1;

        uint32_t bound_a = 4 * min_buf;
        uint32_t bound_b = min_buf + (12 * step);
        uint32_t max_buf = (bound_a < bound_b) ? bound_a : bound_b;
        if (max_buf > 128) max_buf = 128; // Safely absorb smaller 64KB metadata entries
        uint32_t global_max = (META_RING_SIZE / 2) / (num_nodes > 0 ? (uint32_t)num_nodes : 1);
        if (global_max < 4) global_max = 4;
        if (max_buf > global_max) max_buf = global_max;
        if (min_buf > global_max) min_buf = global_max;

        // Instantaneous safety clamp to keep current_buffer_limit in-bounds during transition
        if (current_buffer_limit < min_buf) {
            current_buffer_limit = min_buf;
            atomic_store_relaxed(&state[0].chunk_buffer_limit, current_buffer_limit);
        } else if (current_buffer_limit > max_buf) {
            current_buffer_limit = max_buf;
            atomic_store_relaxed(&state[0].chunk_buffer_limit, current_buffer_limit);
        }
        if (current_buffer_limit > global_max) {
            current_buffer_limit = global_max;
            atomic_store_relaxed(&state[0].chunk_buffer_limit, current_buffer_limit);
        }

        // Dynamic Stealing Threshold Scaling (Born-Local Preservation)
        uint32_t scale_factor = (min_buf > 4) ? min_buf : 4;
        for (uint32_t n = 0; n < (uint32_t)num_nodes; n++) {
            for (uint32_t i = 0; i < (uint32_t)num_nodes; i++) {
                uint32_t base = state[n].base_steal_threshold[i];
                // Dynamic formula: (max(4, min_buf) * base_threshold) / 4
                uint32_t dynamic_thresh = (scale_factor * base) / 4;
                if (dynamic_thresh < 1) dynamic_thresh = 1;
                if (dynamic_thresh > 255) dynamic_thresh = 255; // CRITICAL FIX: Prevent uint8_t wrap-around
                // Store with relaxed release semantics
                __atomic_store_n(&state[n].steal_threshold[i], (uint8_t)dynamic_thresh, __ATOMIC_RELAXED);
            }
        }

        // =========================================================================
        // 2. DYNAMICALLY ALIGNED IIR FILTER UPDATES (INVARIANTS PRESERVED)
        // =========================================================================
        if (current_buffer_limit >= max_buf) {
            // Dynamic Ceiling: Steady state max is strictly 75. Physically impossible to exceed 75.
            I_meter = ((I_meter * 31) + (75 * S)) >> 5;
        } else {
            // Dynamic Floor: If at floor, inject 15 to lock steady state min to 15. Physically impossible to drop below 15.
            uint64_t add0 = (current_buffer_limit <= min_buf) ? 15 : 0;

            uint64_t Si_clamped = (Si > 10) ? 10 : Si;
            uint64_t add1 = (1ULL << (Si_clamped + 1)) - 1;

            I_meter = ((I_meter * 31) + add0 * (1 - S) + S * (1000ULL + ((1000ULL * add1) >> Si_clamped))) >> 5;
        }

        // PHYSICS FIX: Is the buffer actually the bottleneck?
        // Check if the node we just wrote to is actually at/near the current buffer capacity.
        uint64_t current_tail = atomic_load_relaxed(&state[last_target].chunk_queue_tail);
        uint64_t current_depth = (current_major) - current_tail; // current_major was just incremented

        // We consider it "saturated" if the queue depth is at least (limit - 1)
        bool is_buffer_saturated = (current_depth >= current_buffer_limit - 1);

        // =========================================================================
        // 3. APPLY ADJUSTMENTS
        // =========================================================================
        if (I_meter < 15 && current_buffer_limit > min_buf) {
            if (current_buffer_limit >= min_buf + step) {
                current_buffer_limit -= step;
            } else {
                current_buffer_limit = min_buf;
            }
            atomic_store_relaxed(&state[0].chunk_buffer_limit, current_buffer_limit);
            I_meter = 50; // Reset
        } else if (I_meter > 75 && current_buffer_limit < max_buf && is_buffer_saturated) {
            if (current_buffer_limit + step <= max_buf) {
                current_buffer_limit += step;
            } else {
                current_buffer_limit = max_buf;
            }
            atomic_store_relaxed(&state[0].chunk_buffer_limit, current_buffer_limit);
            I_meter = 50; // Reset
        }
    }
  }

ingest_done:
  if (bounce_buf)
    munmap(bounce_buf, chunk_size);
  if (numa_enabled)
    syscall(__NR_set_mempolicy, MPOL_DEFAULT, NULL, 0);
  free(nodemask);
#undef NUMA_CHECK_SCANNERS_DONE

  if (limit_reached_exit) {
    __atomic_store_n(&g_state->ingest_eof_idx, current_major, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint64_t v = 999999;
    sys_write(evfd_ingest_eof, &v, 8);
    return EXECUTION_SUCCESS;
  }

  int target_node_eof = last_target == -1 ? 0 : (last_target + 1) % num_nodes;
  while (1) {
    uint64_t h = atomic_load_relaxed(&state[target_node_eof].chunk_queue_head);
    uint64_t t = atomic_load_acquire(&state[target_node_eof].chunk_queue_tail);
    if ((int64_t)(h - t) < 4)
      break;
    struct pollfd pfd = {.fd = evfd_chunk_done, .events = POLLIN};
    if (poll(&pfd, 1, 10) > 0) {
      uint64_t v;
      sys_read(evfd_chunk_done, &v, 8);
    }
    // Add emergency check to ensure we don't stall in flush at EOF if SIGPIPE happened
    if (atomic_load_relaxed(&state[0].emergency_abort)) break;
  }

  struct ChunkMeta *meta_eof = &g_state->meta_ring[current_major & META_RING_MASK];
  meta_eof->raw_offset = current_offset;
  meta_eof->raw_length = 0;
  meta_eof->target_node = target_node_eof;
  meta_eof->major_id = current_major;
  atomic_store_relaxed(&meta_eof->actual_end, 0);
  atomic_store_relaxed(&meta_eof->cum_lines, 0); // v3.5: Initialize cum_lines flag

  struct SharedState *t_state_eof = &state[target_node_eof];
  uint64_t q_idx_eof = atomic_load_relaxed(&t_state_eof->chunk_queue_head);
  t_state_eof->chunk_queue[q_idx_eof & META_RING_MASK] = current_major;

  __atomic_store_n(&t_state_eof->chunk_queue_head, q_idx_eof + 1, __ATOMIC_RELEASE);
  __atomic_store_n(&g_state->ingest_publish_idx, current_major + 1,
                   __ATOMIC_RELEASE);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);

  __atomic_fetch_add(&t_state_eof->stats_chunks_assigned, 1, __ATOMIC_RELAXED);

  uint64_t w_eof = atomic_load_relaxed(&t_state_eof->indexer_waiters);
  if (w_eof > 0) {
    uint64_t v = w_eof;
    sys_write(evfd_indexer_arr[target_node_eof], &v, 8);
  }
  current_major++;

  __atomic_store_n(&g_state->ingest_eof_idx, current_major, __ATOMIC_RELEASE);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  uint64_t v_eof = 999999;
  sys_write(evfd_ingest_eof, &v_eof, 8);
  return EXECUTION_SUCCESS;
}


// NUMA Indexer: One indexer is pinned to each NUMA socket. It reads the raw
// chunks written by ingest and coordinates the metadata boundary alignments
// (major/minor IDs). It acts as the bridge between the single global memfd and
// the per-socket lock-free rings.
static int ring_indexer_numa_main(int argc, char **argv) {
  if (argc < 3)
    return EXECUTION_FAILURE;
  int memfd = atoi(argv[1]);
  int my_node_id = atoi(argv[2]);

  int phys_node = g_logical_to_phys_map ? g_logical_to_phys_map[my_node_id] : 0;
  if (!g_numa_blind && pin_to_numa_node(phys_node) != 0 && g_debug) {
    fprintf(stderr,
            "forkrun [DEBUG] Failed to pin indexer %d to phys node %d\n",
            my_node_id, phys_node);
  }

  struct SharedState *t_state = &state[my_node_id];
  uint64_t my_idx = 0;
  char tail_buf[65536];
  int spin = 0;
  bool byte_mode = t_state->mode_byte;
  bool exact_lines_l = t_state->exact_lines; // v3.5: -L transfers actual_end ownership to scanner

  while (1) {
    if (atomic_load_relaxed(&state[0].emergency_abort)) {
      return EXECUTION_FAILURE;
    }
    while (atomic_load_acquire(&t_state->chunk_queue_head) <= my_idx) {
      if (atomic_load_acquire(&g_state->ingest_eof_idx) != ~(uint64_t)0) {
        if (atomic_load_acquire(&t_state->chunk_queue_head) <= my_idx)
          return EXECUTION_SUCCESS;
      }
      if (spin < 100) {
        cpu_relax();
        spin++;
        continue;
      }

      __atomic_fetch_add(&t_state->indexer_waiters, 1, __ATOMIC_SEQ_CST);
      if (atomic_load_acquire(&t_state->chunk_queue_head) > my_idx) {
        __atomic_fetch_sub(&t_state->indexer_waiters, 1, __ATOMIC_SEQ_CST);
        break;
      }
      struct pollfd pfds[2] = {
          {.fd = evfd_indexer_arr[my_node_id], .events = POLLIN},
          {.fd = evfd_ingest_eof, .events = POLLIN}};
      /* W-REL6-4.1: bounded (ARCHITECTURE.md CROSS-PROCESS WAIT
       * ESCAPE) -- the loop re-checks head + abort every round. */
      poll(pfds, 2, 100);

      if (atomic_load_relaxed(&state[0].emergency_abort)) {
        __atomic_fetch_sub(&t_state->indexer_waiters, 1, __ATOMIC_SEQ_CST);
        return EXECUTION_FAILURE;
      }

      bool data_fired = (pfds[0].revents & POLLIN) != 0;
      bool eof_fired = (pfds[1].revents & POLLIN) != 0;

      // RULE: 1. Check local work. consume & loop
      if (data_fired) {
        uint64_t v;
        sys_read(evfd_indexer_arr[my_node_id], &v, 8);
      }
      // RULE: 3. EOF evfd. Handled by outer loop Condition 1 check.
      else if (eof_fired) {
          // Do nothing. Outer loop checks g_state->ingest_eof_idx != ~(uint64_t)0
      }
      __atomic_fetch_sub(&t_state->indexer_waiters, 1, __ATOMIC_SEQ_CST);
      spin = 0;
    }
    spin = 0;

    uint64_t major_id = t_state->chunk_queue[my_idx & META_RING_MASK];
    struct ChunkMeta *meta = &g_state->meta_ring[major_id & META_RING_MASK];
    /* F-NUMA1: per-chunk meta snapshot (same doctrine as the scanner
     * snapshot below). The backward search loop re-reads the range
     * per 64KB window; a mid-search slot recycle would otherwise
     * search a future chunk's bytes. Snapshot once at the gated
     * point (queue entry observed), use locals thereafter. WRITES
     * (actual_end publish) still go through meta (own slot,
     * indexer-pinned while unread — see the ingest lifetime bound);
     * prev-chunk reads stay as-is (documented note at the bound). */
    uint64_t snap_raw_start = meta->raw_offset;
    uint64_t snap_raw_len = meta->raw_length;
    uint64_t chunk_end = snap_raw_start + snap_raw_len;
    uint64_t actual_end = chunk_end;

    // PHYSICS FIX: Bypass delimiter search in byte mode!
    // v3.5.0: -L also skips the SEARCH — but only -L skips the PUBLICATION.
    // Byte mode still needs the indexer to publish actual_end (= raw chunk
    // end, no search): the scanner's byte-mode path consumes it. Ownership
    // truth table: normal = search+publish (indexer); byte = publish only
    // (indexer); -L = neither (scanner publishes in the handoff chain).
    if (!byte_mode && !exact_lines_l) {
      uint64_t search_end = chunk_end;
      while (search_end > snap_raw_start) {
        uint64_t window_size =
            (search_end - snap_raw_start > sizeof(tail_buf))
                ? sizeof(tail_buf)
                : (search_end - snap_raw_start);
        uint64_t window_start = search_end - window_size;
        ssize_t n;
        do {
          n = pread(memfd, tail_buf, window_size, window_start);
        } while (n < 0 && errno == EINTR);
        if (n > 0) {
          char *nl = memrchr(tail_buf, t_state->cfg_delim, n);
          if (nl) {
            actual_end = window_start + (nl - tail_buf) + 1;
            break;
          }
        } else if (n < 0 && errno == EAGAIN)
          continue;
        else
          break;
        search_end = window_start;
      }
      if (search_end <= snap_raw_start) {
        if (snap_raw_len == 0) {
          // Genuine EOF sentinel (see the ingest-side EOF meta): raw_offset
          // here IS the true end-of-stream byte offset, so this really is the
          // final boundary -- emit it as-is so any trailing unterminated data
          // still gets flushed as the last record.
          actual_end = snap_raw_start;
        } else {
          // A real chunk (raw_length > 0) searched its entire window and found
          // no delimiter at all -- a single logical line spans at least this
          // whole chunk. Do NOT default to this chunk's own start offset: the
          // consumer would then treat [prev_boundary, this_chunk_start) as a
          // complete, delimiter-bounded batch, silently slicing a still-open
          // line into fragments. Instead, propagate the last REAL resolved
          // boundary forward so the consumer's existing
          // "actual_start >= actual_end" skip path defers this chunk (and any
          // further no-delimiter chunks) until a real delimiter, or true EOF,
          // is eventually found.
          if (major_id == 0) {
            actual_end = 0;
          } else {
            struct ChunkMeta *prev_meta =
                &g_state->meta_ring[(major_id - 1) & META_RING_MASK];
            uint64_t prev_act_end;
            /* W-REL6-4.15: predecessor descriptor snapshot (INVARIANTS
             * §17) -- acquire, once. tnode indexes state[]/evfd arrays
             * in the wait below; a plain re-read risks a stale slot. */
            uint32_t tnode =
                __atomic_load_n(&prev_meta->target_node, __ATOMIC_ACQUIRE);
            WAIT_FOR_META_READY(prev_act_end, prev_meta, tnode,
                                 return EXECUTION_FAILURE);
            actual_end = prev_act_end & ~FLAG_META_READY;
          }
        }
      }
    }

    // 1. Mark meta ready — byte mode publishes the un-searched raw end;
    //    -L mode does not publish here at all (scanner owns actual_end).
    if (!exact_lines_l)
      atomic_store_release(&meta->actual_end, actual_end | FLAG_META_READY);
    // 2. Put it on the Scanner's Ready Shelf
    __atomic_store_n(&t_state->chunk_ready_head, my_idx + 1, __ATOMIC_RELEASE);

    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    // 3. Exact Ticket Dispensing (Wakes all waiting scanners)
    uint32_t mw = atomic_load_relaxed(&t_state->meta_waiters);
    if (mw > 0) {
      uint64_t v = mw;
      sys_write(evfd_meta_arr[my_node_id], &v, 8);
    }
    /* F-NUMA1: publish consumed-through major for the ingest
     * meta-lifetime bound (see ring_numa_ingest_main). Relaxed is
     * sufficient: ingest uses it only as a conservative progress
     * hint (a stale read stalls more, never less). major_id is the
     * chunk just fully indexed above. */
    atomic_store_relaxed(&t_state->indexer_major, major_id);
    my_idx++;
  }
}

// ==============================================================================
// 5. UNIFIED SCANNER LOOP
// ==============================================================================
#define UNIFIED_ADAPTIVE_COMMIT(force)                                         \
  do {                                                                         \
    if (local_scan_idx > local_write_idx) {                                    \
      uint64_t W_curr = atomic_load_relaxed(&local_state->active_workers);     \
      if (W_curr < 1)                                                          \
        W_curr = 1;                                                            \
      if (force || atomic_load_relaxed(&local_state->active_waiters) > 0) {    \
        atomic_store_release(&local_state->write_idx, local_scan_idx);         \
        local_write_idx = local_scan_idx;                                      \
        __atomic_thread_fence(__ATOMIC_SEQ_CST);                               \
        uint32_t aw = atomic_load_acquire(&local_state->active_waiters);       \
        if (aw > 0) {                                                          \
          uint64_t v = aw;                                                     \
          sys_write(evfd_data_arr[is_numa ? my_node_id : 0], &v, 8);           \
        }                                                                      \
      } else {                                                                 \
        uint64_t r_idx = atomic_load_relaxed(&local_state->read_idx);          \
        uint64_t pending =                                                     \
            (local_scan_idx > r_idx) ? (local_scan_idx - r_idx) : 0;           \
        uint64_t current_buffer = local_scan_idx - local_write_idx;            \
        uint64_t target_buffer = 0;                                            \
        if (pending >= 10 * W_curr)                                            \
          target_buffer = (W_curr << 2);                                       \
        else if (pending > (W_curr << 1)) {                                    \
          uint64_t linear = pending >> 1;                                      \
          uint64_t intermediate =                                              \
              (linear < current_buffer) ? linear : current_buffer;             \
          if (intermediate > W_curr)                                           \
            target_buffer = intermediate - W_curr;                             \
        }                                                                      \
        uint64_t target_w = (local_scan_idx > target_buffer)                   \
                                ? (local_scan_idx - target_buffer)             \
                                : 0;                                           \
        if (target_w > local_write_idx) {                                      \
          atomic_store_release(&local_state->write_idx, target_w);             \
          local_write_idx = target_w;                                          \
          __atomic_thread_fence(__ATOMIC_SEQ_CST);                             \
          uint32_t aw = atomic_load_acquire(&local_state->active_waiters);     \
          if (aw > 0) {                                                        \
            uint64_t v = aw;                                                   \
            sys_write(evfd_data_arr[is_numa ? my_node_id : 0], &v, 8);         \
          }                                                                    \
        }                                                                      \
      }                                                                        \
    }                                                                          \
    if (force) {                                                               \
      uint32_t aw = atomic_load_acquire(&local_state->active_waiters);         \
      if (aw > 0 &&                                                            \
          local_write_idx > atomic_load_relaxed(&local_state->read_idx)) {     \
        uint64_t v = aw;                                                       \
        sys_write(evfd_data_arr[is_numa ? my_node_id : 0], &v, 8);             \
      }                                                                        \
    }                                                                          \
  } while (0)

/*
 * WRAP-AROUND SHIELD LOGIC:
 * Calculates physical wrap-around distance. Yield the scanner if:
 * 1. Slot-based wrap-around shield boundary is hit (applies to BOTH UMA and NUMA)
 * 2. Chunk-based memory shield boundary is hit (applies ONLY to NUMA)
 */
#define UNIFIED_SCANNER_FLUSH(_lines, _is_last, _maj_id, _minor_val,           \
                              _batch_end_offset, _out_skipped)                 \
  do {                                                                         \
    _out_skipped = false;                                                      \
    uint64_t _eff_end = (_batch_end_offset);                                   \
    if (__builtin_expect(is_resume, 0)) {                                      \
        if (batch_start < rs_horizon) {                                        \
            if (_eff_end <= rs_horizon) {                                      \
                _out_skipped = true;                                           \
            } else {                                                           \
                batch_start = rs_horizon;                                      \
            }                                                                  \
        }                                                                      \
        if (!_out_skipped && batch_start >= rs_horizon) {                      \
            uint64_t _s_byte = batch_start;                                    \
            for (uint32_t _i = 0; _i < rs_jagged_count; _i++) {                \
                uint64_t _js = rs_jagged[_i].s;                                \
                uint64_t _je = rs_jagged[_i].e;                                \
                if (_s_byte >= _js && _s_byte < _je) {                         \
                    if (_eff_end <= _je) {                                     \
                        _out_skipped = true; break;                            \
                    } else {                                                   \
                        batch_start = _je;                                     \
                        _s_byte = _je;                                         \
                    }                                                          \
                } else if (_s_byte < _js && _eff_end > _js) {                 \
                    _eff_end = _js;                                            \
                    break;                                                     \
                }                                                              \
            }                                                                  \
        }                                                                      \
        if (_out_skipped) break;                                               \
    }                                                                          \
    while (1) {                                                                \
      if (atomic_load_relaxed(&state[0].emergency_abort)) goto unified_scanner_eof; \
      uint64_t limit;                                                          \
      uint64_t uma_max_ahead = W_max_val * 64;                                 \
      if (uma_max_ahead < 1024)                                                \
        uma_max_ahead = 1024;                                                  \
      if (!is_numa && atomic_load_relaxed(&local_state->fallow_active)) {      \
        uint64_t r = atomic_load_acquire(&local_state->read_idx);              \
        uint64_t m = atomic_load_acquire(&local_state->min_idx);               \
        limit = (r > m + uma_max_ahead) ? r - uma_max_ahead : m;               \
      } else {                                                                 \
        limit = atomic_load_acquire(&local_state->read_idx);                   \
      }                                                                        \
      uint64_t max_ahead = is_numa ? (RING_SIZE / 2) : uma_max_ahead;          \
                                                                               \
      bool limit_lines = (local_scan_idx > limit) &&                           \
                         ((local_scan_idx - limit) >= max_ahead);              \
                                                                               \
      uint32_t dyn_limit = atomic_load_relaxed(&state[0].chunk_buffer_limit);  \
      if (dyn_limit < 4) dyn_limit = 4;                                        \
      if (dyn_limit > 16) dyn_limit = 16;                                      \
      uint32_t scanner_shield = dyn_limit - 1;                                 \
                                                                               \
      bool limit_chunks = is_numa && (cb_head >= scanner_shield) &&            \
                      (limit < chunk_bounds[(cb_head - scanner_shield) & 15]); \
                                                                               \
      if (!limit_lines && !limit_chunks)                                       \
        break;                                                                 \
      if (atomic_load_relaxed(&local_state->active_workers) == 0)              \
        break;                                                                 \
      UNIFIED_ADAPTIVE_COMMIT(true);                                           \
      if (fd_spawn >= 0 && W < W_max_val) {                                    \
        uint64_t _r_idx = atomic_load_relaxed(&local_state->read_idx);         \
        uint64_t backlog =                                                     \
            (local_scan_idx > _r_idx) ? local_scan_idx - _r_idx : 0;           \
        uint64_t W_target = (backlog > W_max_val) ? W_max_val : backlog;       \
        if (W_target > W) {                                                    \
          uint64_t needed = W_target - W;                                      \
          char sbuf[64];                                                       \
          int slen;                                                            \
          if (is_numa)                                                         \
            slen =                                                             \
                snprintf(sbuf, sizeof(sbuf), "%d:%lu\n", my_node_id, needed);  \
          else                                                                 \
            slen = snprintf(sbuf, sizeof(sbuf), "%lu\n", needed);              \
          if (slen > 0)                                                        \
            robust_pipe_write(fd_spawn, sbuf, slen);                           \
          W += needed;                                                         \
        }                                                                      \
      }                                                                        \
      usleep(100);                                                             \
    }                                                                          \
    uint64_t pk = (uint64_t)batch_start;                                       \
    if (is_numa) {                                                             \
      local_state->offset_ring[local_scan_idx & RING_MASK] = pk;               \
      local_state->end_ring[local_scan_idx & RING_MASK] = _eff_end;            \
      local_state->major_ring[local_scan_idx & RING_MASK] = (_maj_id);         \
      local_state->minor_ring[local_scan_idx & RING_MASK] =                    \
          (_minor_val) | ((_is_last) ? FLAG_MAJOR_EOF : 0);                    \
      local_state->lines_ring[local_scan_idx & RING_MASK] = (uint32_t)(_lines);\
    } else {                                                                   \
      local_state->offset_ring[local_scan_idx & RING_MASK] = pk;               \
      local_state->end_ring[local_scan_idx & RING_MASK] = _eff_end;            \
      local_state->major_ring[local_scan_idx & RING_MASK] = 0;                 \
      /* C2-fix: stamp the global slot index into minor_ring on UMA --
       * W-REL6-4.7: LOW 32 BITS only (minor_ring is uint32_t; the old
       * "FULL" wording was wrong). Sufficient for the slot-identity
       * check below: identity compares (major, minor) jointly and a
       * 32-bit wrap needs 4G batches past a dead ticket. */                \
      local_state->minor_ring[local_scan_idx & RING_MASK] =                    \
          (uint32_t)(local_scan_idx & 0xFFFFFFFFu);                            \
      local_state->lines_ring[local_scan_idx & RING_MASK] = (uint32_t)(_lines);\
    }                                                                          \
    local_scan_idx++;                                                          \
    UNIFIED_ADAPTIVE_COMMIT(false);                                            \
  } while (0)

// v3.3: ADAPTIVE_FLOW_CONTROL still runs the phase==1 geometric ramp for L and
// worker spawning, but only when the pre-flight scan didn't complete (e.g.
// byte_mode, exact_lines, or fixed_batch). In the common case phase is already
// 2 when the scanner loop starts so this macro reduces to the PID steady-state
// block only. ring_pow2 recording is removed — workers always claim 1 slot.
#define ADAPTIVE_FLOW_CONTROL(state_ptr, is_stalled, _node_id_arg)             \
  do {                                                                         \
    batch_counter++;                                                           \
    batches_since_calc++;                                                      \
    uint64_t _tc = W * 4;                                                      \
    if (_tc < 4)                                                               \
      _tc = 4;                                                                 \
    if (!fixed_batch && !byte_mode) {                                          \
      if (phase == 0) {                                                        \
        if (batch_counter >= _tc) {                                            \
          phase = 1;                                                           \
          batch_counter = 0;                                                   \
        }                                                                      \
      } else if (phase == 1) {                                                 \
        if (is_stalled)                                                        \
          phase = 2;                                                           \
        else if (batch_counter >= _tc) {                                       \
          L *= 2;                                                              \
          if (L >= Lmax) {                                                     \
            L = Lmax;                                                          \
            phase = 2;                                                         \
          }                                                                    \
          if (W < W_max_val && !fixed_workers) {                               \
            uint64_t _l_log = fast_log2(L);                                    \
            uint64_t _den = X_const * (L2 + _l_log);                           \
            if (_den == 0)                                                     \
              _den = 1;                                                        \
            uint64_t _n_spawn = (6 * (W_max_val - W) * L2) / _den;             \
            if (_n_spawn < 1)                                                  \
              _n_spawn = 1;                                                    \
            if (_n_spawn > (W_max_val - W))                                    \
              _n_spawn = W_max_val - W;                                        \
            if (fd_spawn >= 0) {                                               \
              char _sbuf[64];                                                  \
              int _slen;                                                       \
              if ((int)(_node_id_arg) >= 0)                                    \
                _slen = snprintf(_sbuf, sizeof(_sbuf), "%d:%lu\n",             \
                                 (int)(_node_id_arg), _n_spawn);               \
              else                                                             \
                _slen = snprintf(_sbuf, sizeof(_sbuf), "%lu\n", _n_spawn);     \
              if (_slen > 0)                                                   \
                robust_pipe_write(fd_spawn, _sbuf, _slen);                     \
              W += _n_spawn;                                                   \
            }                                                                  \
          }                                                                    \
          batch_counter = 0;                                                   \
        }                                                                      \
      }                                                                        \
    }                                                                          \
    uint64_t _now_us = get_us_time();                                          \
    if (_now_us - last_calc_us > 5000 || batches_since_calc >= W) {            \
      uint64_t _d_in = local_write_idx - last_calc_write;                      \
      uint64_t _r_con =                                                        \
          atomic_load_relaxed(&(state_ptr)->total_lines_consumed);             \
      uint64_t _d_out = _r_con - last_calc_read;                               \
      last_calc_write = local_write_idx;                                       \
      last_calc_read = _r_con;                                                 \
      last_calc_us = _now_us;                                                  \
      batches_since_calc = 0;                                                  \
      if (!fixed_workers && W < W_max_val) {                                   \
        uint64_t _backlog =                                                    \
            local_scan_idx - atomic_load_relaxed(&(state_ptr)->read_idx);      \
        bool _no_starve =                                                      \
            (atomic_load_relaxed(&(state_ptr)->active_waiters) == 0);          \
        bool _spawn = false;                                                   \
        if (fixed_batch || byte_mode) {                                        \
          if ((_backlog > W || byte_mode) && _no_starve)                       \
            _spawn = true;                                                     \
        } else {                                                               \
          if (_d_out > 0) {                                                    \
            uint64_t _rate = _d_out / W;                                       \
            if (_rate == 0)                                                    \
              _rate = 1;                                                       \
            if ((_d_in / _rate) > W)                                           \
              _spawn = true;                                                   \
          } else if (_backlog > (W * 4) && _no_starve) {                       \
            _spawn = true;                                                     \
          }                                                                    \
        }                                                                      \
        if (_spawn && phase != 1) {                                            \
          uint64_t _grow = fixed_batch ? 1 : ((W + 1) / 2);                    \
          if (byte_mode)                                                       \
            _grow = W_max_val - W;                                             \
          if (W + _grow > W_max_val)                                           \
            _grow = W_max_val - W;                                             \
          if (_grow > 0 && fd_spawn >= 0) {                                    \
            char _sbuf[64];                                                    \
            int _slen;                                                         \
            if ((int)(_node_id_arg) >= 0)                                      \
              _slen = snprintf(_sbuf, sizeof(_sbuf), "%d:%lu\n",               \
                               (int)(_node_id_arg), _grow);                    \
            else                                                               \
              _slen = snprintf(_sbuf, sizeof(_sbuf), "%lu\n", _grow);          \
            if (_slen > 0)                                                     \
              robust_pipe_write(fd_spawn, _sbuf, _slen);                       \
            W += _grow;                                                        \
          }                                                                    \
        }                                                                      \
      }                                                                        \
      if (!fixed_batch && !byte_mode && phase == 2) {                          \
        int64_t _pending_slots =                                               \
            (int64_t)local_write_idx -                                         \
            (int64_t)atomic_load_relaxed(&(state_ptr)->read_idx);              \
        if (_pending_slots < 0)                                                \
          _pending_slots = 0;                                                  \
        int64_t _bl = _pending_slots * (int64_t)L;                             \
        uint64_t _l_target = (uint64_t)_bl / W;                                \
        if (_l_target > Lmax)                                                  \
          _l_target = Lmax;                                                    \
        if (_l_target < 1)                                                     \
          _l_target = 1;                                                       \
        if (_l_target > L) {                                                   \
          L = _l_target;                                                       \
        } else if (_l_target < L &&                                            \
                   starve_meter >= (W + DAMPING_OFFSET - 3) &&                 \
                   stall_meter >= (W + DAMPING_OFFSET - 3)) {                  \
          L = (L + _l_target) / 2;                                             \
          if (L < 1)                                                           \
            L = 1;                                                             \
          starve_meter = 0;                                                    \
          stall_meter = 0;                                                     \
        }                                                                      \
      }                                                                        \
    }                                                                          \
  } while (0)

// The Core Unified Scanner Function: This is the "PID-controlled source" of the
// river. It uses SIMD instructions to find record delimiters at memory
// bandwidth. It employs a 3-phase flow controller (Warmup -> Geometric Ramp ->
// PID Steady-state) to dynamically adapt the batch size based on input stall
// rate and worker starvation. It handles both legacy flat pipelines (UMA) and
// deep NUMA topologies.
static inline __attribute__((always_inline)) int
core_scanner_loop(int fd_or_memfd, int my_node_id, int fd_spawn, int num_nodes, const bool is_numa) {
  struct SharedState *local_state = is_numa ? &state[my_node_id] : &state[0];

  uint64_t L = local_state->cfg_batch_start;
  uint64_t Lmax = local_state->cfg_batch_max;
  uint64_t W = local_state->cfg_w_start;
  uint64_t W_max_val = local_state->cfg_w_max;
  /* F-NUMA1: per-chunk meta snapshot staging (NUMA only; UMA paths
   * leave these zero and never read them). Assigned at each NUMA
   * chunk claim (claim+ready point); all downstream uses of the
   * chunk descriptor in the same iteration read these, never meta->
   * again — a mid-scan meta-slot recycle must not restamp batches.
   * Function scope (not per-iteration): the byte/line tail paths
   * below run outside the claim block. */
  uint64_t snap_major = 0;
  uint64_t snap_raw_start = 0;
  uint64_t snap_raw_len = 0;
  uint32_t snap_target = 0;
  uint64_t BytesMax = local_state->cfg_line_max;
  int64_t timeout_us = local_state->cfg_timeout_us;
  bool byte_mode = local_state->mode_byte;
  bool fixed_batch = local_state->fixed_batch;
  bool fixed_workers = local_state->fixed_workers;
  bool exact_lines = local_state->exact_lines;
  char delim = (char)local_state->cfg_delim;

  uint64_t W2 = fast_log2(W_max_val);
  uint64_t L2 = fast_log2(Lmax);
  uint64_t X_const = fast_log2(W2 + L2) * W2;
  if (X_const == 0)
    X_const = 1;

  uint64_t local_scan_idx = 0;
  uint64_t local_write_idx = 0;

  size_t chunk_sz = get_optimal_chunk_size();

  // PHYSICS FIX: Align flat-mode buffer exactly to byte sizes to prevent internal shifting.
  if (byte_mode && L > 0) {
    uint64_t mult = (chunk_sz + L - 1) / L;
    chunk_sz = mult * L;
  }

  // PHYSICS FIX: mmap completely sidesteps bash_malloc intercepts!
  char *buf = mmap(NULL, chunk_sz, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (buf == MAP_FAILED)
    return EXECUTION_FAILURE;

  char *p = buf, *end = buf;

  /* F-PY-UMA1: deterministic coordinate base. The old SEEK_CUR query
   * trusted the fork-shared file offset, which races under sequential
   * in-process runs (sporadic head-loss with torn seams: the first
   * published window started mid-line). Every caller starts at byte
   * 0 (materialized callers lseek to 0 first; streaming helpers fork
   * pre-spill; NUMA already hardcodes 0), so re-establish 0
   * explicitly instead of querying. */
  if (!is_numa)
    lseek(fd_or_memfd, 0, SEEK_SET);
  uint64_t buf_base_offset = 0;
  uint64_t batch_start = buf_base_offset;

  int phase = 0;
  uint64_t batch_counter = 0;
  uint64_t last_calc_us = get_us_time();
  uint64_t last_calc_write = 0;
  uint64_t last_calc_read = 0;
  uint64_t starve_meter = 0;
  uint64_t stall_meter = 0;
  uint64_t batches_since_calc = 0;

  uint64_t total_scanned = 0;
  uint64_t first_wait_ts = 0;
  uint64_t limit_items = local_state->cfg_limit;

  
  // C1-fix: snapshot the resume state ONCE per scanner invocation
  bool is_resume = (g_state && g_state->is_resume_mode);
  uint64_t rs_horizon = 0;
  uint32_t rs_jagged_count = 0;
  struct IntervalNode rs_jagged[1024];

uint64_t chunk_bounds[16] = {0};
  uint32_t cb_head = 0;

  // v3.5: Cumulative chain state for deterministic -n
  uint64_t prev_cum_lines = 0;
  uint64_t chunk_lines_scanned = 0;

  atomic_store_relaxed(&local_state->write_idx, 0);
  atomic_store_relaxed(&local_state->read_idx, 0);
  if (!is_numa)
    atomic_store_relaxed(&local_state->tail_idx, 0);

  // ---- NEW: Pin scanner ----
  if (g_logical_to_phys_map && !g_numa_blind) {
    int _pin_rc = 0;
    if (is_numa && (uint32_t)my_node_id < global_num_nodes) {
      _pin_rc = pin_to_numa_node(g_logical_to_phys_map[my_node_id]);
    } else if (!is_numa && g_explicit_pinning) {
      _pin_rc = pin_to_numa_node(g_logical_to_phys_map[0]);
    }
    /* W-REL6-4.2: finish the pinning-failure arm (was unchecked).
     * Log once under g_debug, mirroring the indexer site. */
    if (_pin_rc != 0 && g_debug) {
      static int _pin_warn_once = 0;
      if (!_pin_warn_once) {
        _pin_warn_once = 1;
        fprintf(stderr,
                "forkrun [DEBUG] Failed to pin scanner %d\n",
                my_node_id);
      }
    }
  }
  // --------------------------

  if (fd_spawn >= 0 && W > 0) {
    char sbuf[64];
    int slen;
    if (is_numa)
      slen = snprintf(sbuf, sizeof(sbuf), "%d:%lu\n", my_node_id, W);
    else
      slen = snprintf(sbuf, sizeof(sbuf), "%lu\n", W);
    if (slen > 0)
      robust_pipe_write(fd_spawn, sbuf, slen);
  }

  bool experienced_stall = false;
  uint64_t pending_lines = 0;

  // -----------------------------------------------------------------

  if (is_resume) {
      // SEQLOCK READ PROTOCOL — the LOAD-BEARING half of the fence PAIR
      // (writer side: TRACK_COMPLETED_BATCH in ring_order; reader side: here
      // and ring_dump_resume).
      //
      //   seq1 = load_acquire(seq)     closes window (b)
      //   RELAXED data loads           horizon / stdout_bytes / jagged / count
      //   fence(ACQUIRE)  <- REQUIRED  closes window (c)
      //   seq2 = load_acquire(seq)
      //   retry while (seq1 != seq2 || seq1 & 1)
      //
      // Two windows exist in a seqlock reader, and they close differently:
      //   (b) data loads hoisting ABOVE seq1 — closed by seq1's acquire, which
      //       pins *subsequent* operations.
      //   (c) seq2 hoisting ABOVE the data loads — NOT closed by any acquire
      //       load: acquire semantics are one-directional (they order later
      //       operations, never the acquire load itself). Both the compiler
      //       (LLVM does perform this) and hardware (on aarch64 an earlier
      //       `ldr` waiting on a cache miss can be satisfied after a later
      //       `ldar`) may reorder it.
      //   Without the fence, a legal execution is: seq1 = v; the data loads
      //   observe a later, partially-visible generation; seq2 = v (satisfied
      //   from the older coherence state); seq1 == seq2 and even -> a TORN
      //   SNAPSHOT IS ACCEPTED. Consequence here is high: torn jagged
      //   intervals mean wrong skip ranges, i.e. silent loss/duplication on
      //   resume. Narrow window, high consequence.
      // The explicit ACQUIRE fence before seq2 is what closes (c): on aarch64
      // it emits `dmb ishld` (the kernel's smp_rmb in read_seqretry); on x86
      // it is a compiler barrier only, which is all TSO needs.
      // DO NOT drop the fence; do not weaken the seq loads to RELAXED.
      // NOTE: qemu-aarch64 cannot validate this (it does not faithfully model
      // weak reordering) — this is static-review-correct plus functional-green,
      // not empirically proven until real ARM hardware runs it.
      uint32_t seq1, seq2;
      uint32_t cnt = 0;
      do {
          seq1 = __atomic_load_n(&g_state->resume_seq, __ATOMIC_ACQUIRE);
          rs_horizon = __atomic_load_n(&g_state->resume_horizon, __ATOMIC_RELAXED);
          cnt = __atomic_load_n(&g_state->resume_jagged_count, __ATOMIC_RELAXED);
          if (cnt > 1024) cnt = 1024;
          for (uint32_t i = 0; i < cnt; i++) {
              rs_jagged[i].s = __atomic_load_n(&g_state->resume_jagged[i].s, __ATOMIC_RELAXED);
              rs_jagged[i].e = __atomic_load_n(&g_state->resume_jagged[i].e, __ATOMIC_RELAXED);
          }
          /* LoadLoad: pin the RELAXED data loads above this fence (window c,
           * see the reader-pair comment above). Load-bearing — do not delete. */
          __atomic_thread_fence(__ATOMIC_ACQUIRE);
          seq2 = __atomic_load_n(&g_state->resume_seq, __ATOMIC_ACQUIRE);
      } while (seq1 != seq2 || (seq1 & 1));
      rs_jagged_count = cnt;
      qsort(rs_jagged, rs_jagged_count, sizeof(struct IntervalNode), cmp_interval);
  }

  // PHASE 1 (v3.3): PRE-FLIGHT POPCOUNT — Latency Hiding
  // -----------------------------------------------------------------
  // During the Bash fork latency (workers spinning up), do a pure
  // delimiter popcount at AVX2 speed to learn the total line count.
  // This lets us compute the optimal L = total_lines / W before we
  // write a single ring slot, eliminating the geometric ramp-up
  // entirely and letting workers always claim exactly 1 batch.
  //
  // We also simulate the original control-theory spawning formula so
  // that Bash receives fd_spawn requests at the same smoothly-
  // decelerating rate as before — no fork storms.
  //
  // Fallback: skip if exact_lines, byte_mode, or fixed_batch are set,
  // or if the first worker arrives before we finish scanning.
  if (!exact_lines && !byte_mode && !fixed_batch) {
    uint64_t pre_lines      = 0;
    uint64_t pre_offset     = buf_base_offset;
    uint64_t target_pre     = W_max_val * Lmax;

    // Physical byte ceiling: stop scanning once we have covered enough bytes
    // to fill W_max batches at the byte-based maximum batch size.  Two limits
    // are considered and the tighter one wins:
    //   • ARG_MAX / max_bytes limit  →  BytesMax * W_max_val
    //   • NUMA chunk-size limit      →  chunk_sz  * W_max_val  (NUMA only)
    // Initialise to UINT64_MAX so the check is a no-op when neither applies.
    uint64_t target_pre_bytes = ~(uint64_t)0;
    if (BytesMax > 0) {
        target_pre_bytes = BytesMax * W_max_val;
    }
    if (is_numa) {
        uint64_t numa_byte_max = chunk_sz * W_max_val;
        if (numa_byte_max < target_pre_bytes) {
            target_pre_bytes = numa_byte_max;
        }
    }

    uint64_t sim_W          = W;
    uint64_t sim_L          = (L > 0) ? L : 1;
    uint64_t sim_lines_base = 0; // lines_accum at start of current L level
    bool hit_real_eof       = false;

    while (pre_lines < target_pre && (pre_offset - buf_base_offset) < target_pre_bytes) {
        // EMERGENCY BYPASS FIX: Prevent infinite hang if downstream pipe breaks
        if (atomic_load_relaxed(&state[0].emergency_abort)) {
            goto unified_scanner_eof;
        }

      // BAIL: first worker arrived — stop scanning and let the ring fill
      if (atomic_load_relaxed(&local_state->active_waiters) > 0)
        break;

      // PHYSICS FIX: Correct EOF detection for NUMA vs UMA topologies
      bool ingest_done;
      if (is_numa) {
          ingest_done = (atomic_load_acquire(&g_state->ingest_eof_idx) != ~(uint64_t)0);
      } else {
          ingest_done = atomic_load_acquire(&local_state->ingest_complete);
      }

      ssize_t n;
      do {
        n = pread(fd_or_memfd, buf, chunk_sz, (off_t)pre_offset);
      } while (n < 0 && errno == EINTR);

      if (n < 0) {
        break; // Hard error (e.g. EIO, EBADF) — abort pre-flight safely
      } else if (n > 0) {
        pre_lines   += fast_count_delim(buf, buf + (size_t)n, delim);
        pre_offset  += (uint64_t)n;

        // Simulate the geometric spawn curve using the exact same formula
        // as ADAPTIVE_FLOW_CONTROL phase==1, translated from batches to lines.
        while (sim_W < W_max_val && sim_L < Lmax && !fixed_workers) {
          uint64_t _tc          = sim_W * 4;
          if (_tc < 4) _tc      = 4;
          uint64_t lines_needed = _tc * sim_L;

          if (pre_lines - sim_lines_base >= lines_needed) {
            sim_lines_base += lines_needed;
            sim_L          *= 2;
            if (sim_L >= Lmax)
              sim_L = Lmax;

            // Exact reuse of original spawn formula
            uint64_t _l_log  = fast_log2(sim_L);
            uint64_t _den    = X_const * (L2 + _l_log);
            if (_den == 0) _den = 1;
            uint64_t _n_spawn = (6 * (W_max_val - sim_W) * L2) / _den;
            if (_n_spawn < 1)              _n_spawn = 1;
            if (_n_spawn > W_max_val - sim_W) _n_spawn = W_max_val - sim_W;

            if (fd_spawn >= 0) {
              char _sbuf[64];
              int  _slen;
              if (is_numa)
                _slen = snprintf(_sbuf, sizeof(_sbuf), "%d:%lu\n",
                                 my_node_id, _n_spawn);
              else
                _slen = snprintf(_sbuf, sizeof(_sbuf), "%lu\n", _n_spawn);
              if (_slen > 0)
                robust_pipe_write(fd_spawn, _sbuf, _slen);
            }
            sim_W += _n_spawn;
          } else {
            break; // not enough lines yet for the next geometric step
          }
        }
      } else if (n == 0 && ingest_done) {
        hit_real_eof = true;
        break; // reached real EOF — pre_lines is the exact total line count
      } else {
        /* W-PREFLIGHT: pread returning 0 with ingest NOT done means
         * "wait for more", never EOF. Spin-sleeping here cost ~10k
         * wakes in 5 s on a slow producer where Bash slept 78 times,
         * because ring_copy_main signals evfd_ingest_data when each
         * chunk lands and this branch never waited on it.
         *
         * Block on that eventfd instead. Two details make this a pure
         * latency fix rather than a semantic change:
         *
         *  - The timeout is BOUNDED on purpose. One of the three exit
         *    conditions (the first worker spawning) is detected by
         *    re-reading active_waiters at the top of this loop. An
         *    unbounded poll would stop us ever noticing that, so we
         *    force a re-loop and re-check on a short bound (2 ms -- see
         *    below for why not 50). Where the eventfd does fire the bound
         *    is only a fallback and wakeups stay event-driven, so the
         *    ~10k-wakeups-per-5s spin this replaced is gone either way.
         *    50 ms measured as a flat ~65 ms of fixed per-run cost
         *    instead, which is not free at all.
         *
         *  - The counter is DRAINED. An eventfd left readable makes the
         *    next poll return at once, which would rebuild the spin one
         *    level up. The main ramp drains it the same way (5333).
         *
         * Semantics are unchanged: we still only ever wait for more
         * input, and only ingest_done ends the pre-flight. The exactness
         * of pre_lines is unaffected -- it still counts real bytes.
         */
        struct pollfd _pfds[2];
        int _nfd = 0;
        if (evfd_ingest_data >= 0)
          _pfds[_nfd].fd = evfd_ingest_data, _pfds[_nfd].events = POLLIN, _pfds[_nfd].revents = 0, _nfd++;
        if (evfd_ingest_eof >= 0)
          _pfds[_nfd].fd = evfd_ingest_eof,  _pfds[_nfd].events = POLLIN, _pfds[_nfd].revents = 0, _nfd++;
        if (_nfd > 0) {
          /* 2 ms, not 50. Measured on a file input the eventfd does NOT
           * wake this poll, so the timeout is what returns and the bound
           * IS the latency: 50 ms cost a fixed 75 ms of wall clock on the
           * 5M light cell (+18%), 70 ms medium, 60 ms heavy. The absolute
           * cost was flat across payloads spanning 0.41 s to 4.70 s,
           * which is what identified it as fixed overhead rather than
           * anything proportional. At 2 ms all three return to the
           * pre-c55a2714 baseline. Tighter is the safe direction for both
           * reasons the bound exists: it notices the "first worker
           * spawned" exit condition sooner, and where the eventfd does
           * fire the timeout is only a fallback.
           *
           * Why a small bound is SAFE here -- measured, not assumed. The
           * pre-flight is bounded, not open-ended: it ends at EOF, at
           * target_pre == W_max * Lmax lines counted, or when a worker
           * arrives and starves. Instrumented (window = scanner entry to
           * post-pre-flight) against a deliberately slowed pipe producer:
           *
           *   producer      window        pre_lines/target  waiters  case
           *   fast 5M file   3.8-6.5 ms   39361/28672         0      A
           *   1.2 s/MB, 6MB 2005-2014 ms  19678/28672         1      B
           *
           * Both branches work as designed. Fast: reaches target_pre,
           * CASE A computes the optimal L = pre_lines/W and skips the
           * geometric ramp -- the entire point of the pre-flight. Slow:
           * STALL_FORK_AFTER (run.py) forks a worker, it starves on an
           * empty ring (waiters=1), CASE B resumes the ramp from sim_L=4.
           *
           * The 2005 ms row is also why this bound is 2 ms and not 50: a
           * 2 ms poll over a window that can reach the stall timeout is
           * cheap, whereas 50 ms was paying a fixed ~65 ms on EVERY run,
           * fast producer included. A spin-then-sleep ramp (Shape 4) was
           * tried here on the theory that the window could be seconds; it
           * measured identical in wall time and ~7% HIGHER in voluntary
           * context switches (11084 vs 10372), so it was reverted.
           *
           * This contradicts c55a2714's "~10k wakes in 5 s on a slow
           * producer": ~10k wakes at usleep(100) is ~1 s of spinning, and
           * nothing makes this window that long except STALL_FORK_AFTER
           * itself, which is a fork-timing constant, not a wait. */
          poll(_pfds, _nfd, 2);
          if (evfd_ingest_data >= 0) {
            uint64_t _drain = 0;
            while (sys_read(evfd_ingest_data, &_drain, 8) > 0) { }
          }
          /* R5-13: evfd_ingest_eof is NEVER drained (EOF_PROTOCOL Sec.2:
           * write-once terminal broadcast, non-semaphore). The old
           * drain here wiped the global blast for every other waiter
           * (indexers/scanners) in this pre-flight poll loop. State
           * rechecks below already observe ingest_eof_idx/abort. */
        } else {
          usleep(100); /* no eventfds (pre-init): keep the old behaviour */
        }
      }
    }

    // Transition (v3.3): Commit simulation results to live execution state.
    W = (sim_W > 0) ? sim_W : 1;

    if (pre_lines >= target_pre || hit_real_eof) {
      // CASE A: Pre-flight completed OR reached real EOF of a small/medium file.
      // In both cases pre_lines is an exact (or sufficient) total line count,
      // so we can compute the globally optimal L and jump straight to PID.
      if (pre_lines > 0 && W > 0) {
        uint64_t optimal_L = pre_lines / W;
        L = (optimal_L > 0) ? (1ULL << fast_log2(optimal_L)) : 1;
      } else {
        L = 1;
      }
      phase = 2; // skip geometric ramp-up entirely
    } else {
      // CASE B: Pre-flight was cut short before the line target was reached.
      // This happens either because a worker arrived early, or because we hit
      // the physical byte/chunk ceiling (target_pre_bytes) before accumulating
      // W_max*Lmax lines — i.e. the data is wide-lined and each batch is
      // already byte-limited rather than line-limited.
      // In both cases we don't have enough line-count data to compute the
      // globally optimal L, so hot-swap sim_L (the batch size the simulation
      // had reached) into the live scanner state and resume the geometric
      // doubling phase from there.
      // ADAPTIVE_FLOW_CONTROL will continue doubling L → Lmax at the same
      // exponential rate as a normal ramp-up, while workers remain on the
      // claim_count=1 fast path, completely oblivious to the phase.
      L = sim_L;
      phase = 1; // resume geometric ramp-up from the simulation's checkpoint
    }

    if (L > Lmax) L = Lmax;
    if (L < 1)    L = 1;
    /* W-PREFLIGHT-TRACE: env-gated, so it costs nothing in normal runs.
     * Reports which of the two cases the pre-flight landed in and the
     * batch size it committed to. CASE A (pre_lines >= target_pre or
     * real EOF) skips the geometric ramp entirely and uses
     * pre_lines/W; CASE B means the pre-flight was cut short because a
     * worker arrived first, and falls back to the small-size ramp. */
    if (getenv("FR_PREFLIGHT_TRACE"))
      fprintf(stderr,
              "PREFLIGHT case=%s pre_lines=%llu W=%llu target_pre=%llu "
              "eof=%d waiter=%llu L=%llu\n",
              (pre_lines >= target_pre || hit_real_eof) ? "A" : "B",
              (unsigned long long)pre_lines, (unsigned long long)W,
              (unsigned long long)target_pre, (int)hit_real_eof,
              (unsigned long long)W, (unsigned long long)L);
  }
  // -----------------------------------------------------------------

  int status = 0;
  bool force_refill = false;

  while (1) {
    // EMERGENCY BYPASS: If someone pulled the fire alarm, kill the Scanner instantly.
    if (atomic_load_relaxed(&state[0].emergency_abort)) {
        goto unified_scanner_eof;
    }

    uint64_t chunk_end = ~(uint64_t)0;
    uint64_t current_p_offset;
    struct ChunkMeta *meta = NULL;
    uint32_t minor_idx = 0;
    bool chunk_eof_flushed = false;
    bool limit_reached = false;

    if (is_numa) {
      int steal_target = my_node_id;
      struct SharedState *t_state = &state[my_node_id];

      uint64_t my_tail = atomic_load_relaxed(&t_state->chunk_queue_tail);
      uint64_t my_head = atomic_load_acquire(&t_state->chunk_ready_head);
      bool global_eof =
          (atomic_load_acquire(&g_state->ingest_eof_idx) != ~(uint64_t)0);

      if (my_tail >= my_head) {
        bool workers_starved = (atomic_load_relaxed(&local_state->read_idx) ==
                                atomic_load_relaxed(&local_state->write_idx));
        bool local_exhausted =
            (my_tail >= atomic_load_acquire(&t_state->chunk_queue_head));

        bool extreme_starvation =
            (global_eof && local_exhausted && workers_starved);

        int max_bl = 0, best_ready_bl = 0, ready_target = -1,
            fallback_target = -1;
        bool any_valid_backlog = false;

        for (int i = 0; i < num_nodes; i++) {
          if (i == my_node_id)
            continue;

          uint64_t h = atomic_load_acquire(&state[i].chunk_ready_head);
          uint64_t t = atomic_load_relaxed(&state[i].chunk_queue_tail);

          if (h > t) {
            int bl = (int)(h - t);
            int required_bl =
                extreme_starvation ? 1 : local_state->steal_threshold[i];

            if (bl >= required_bl) {
              any_valid_backlog = true;
              if (bl > max_bl) {
                max_bl = bl;
                fallback_target = i;
              }

              bool ready = true;
              if (atomic_load_acquire(&state[i].write_idx) == 0)
                ready = false;
              if (ready && bl > best_ready_bl) {
                best_ready_bl = bl;
                ready_target = i;
              }
            }
          }
        }

        if (!any_valid_backlog) {
          // --- PHYSICS FIX: Instant NUMA Tear-down ---
          if (global_eof && local_exhausted) {
            goto unified_scanner_eof;
          }
        } else {
          if (ready_target != -1)
            steal_target = ready_target;
          else if (fallback_target != -1)
            steal_target = fallback_target;
        }

        // FIXED NUMA LATENCY BUBBLE: Don't claim an empty local queue
        // If completely starved, yield to the OS to prevent 100% CPU spinning.
        if (steal_target == my_node_id) {
          int _starve_spin = 0;
          int max_spin = global_eof ? 10 : 1000;
          // Spin briefly to handle micro-stalls without OS context-switching
          while (atomic_load_acquire(&t_state->chunk_ready_head) <= my_tail &&
                 _starve_spin < max_spin) {
            cpu_relax();
            _starve_spin++;
          }

          // If STILL starved after spinning, yield the CPU
          if (atomic_load_acquire(&t_state->chunk_ready_head) <= my_tail) {
            __atomic_fetch_add(&t_state->meta_waiters, 1, __ATOMIC_SEQ_CST);

            // Double check to prevent race conditions before sleeping
            if (atomic_load_acquire(&t_state->chunk_ready_head) <= my_tail) {
              struct pollfd pfds[2] = {
                  {.fd = evfd_meta_arr[my_node_id], .events = POLLIN},
                  {.fd = evfd_ingest_eof, .events = POLLIN}};
              /* W-REL6-4.1: bounded (ARCHITECTURE.md CROSS-PROCESS
               * WAIT ESCAPE) -- outer loop re-checks ready + abort. */
              poll(pfds, 2, 100);
              if (atomic_load_relaxed(&state[0].emergency_abort)) {
                  __atomic_fetch_sub(&t_state->meta_waiters, 1, __ATOMIC_SEQ_CST);
                  goto unified_scanner_eof;
              }
              if (pfds[0].revents & POLLIN) {
                uint64_t v;
                sys_read(evfd_meta_arr[my_node_id], &v, 8);
              }
            }
            __atomic_fetch_sub(&t_state->meta_waiters, 1, __ATOMIC_SEQ_CST);
          }
          continue;
        }

        t_state = &state[steal_target];
      }

      uint64_t claim_idx =
          __atomic_fetch_add(&t_state->chunk_queue_tail, 1, __ATOMIC_SEQ_CST);

      /* F-NUMA1 TEMPORARY (revert): claim timestamp for the
       * claim-to-snapshot latency probe (see below). */
      uint64_t _claim_t_us = 0;
      {
        struct timespec _cts;
        clock_gettime(CLOCK_MONOTONIC, &_cts);
        _claim_t_us = (uint64_t)_cts.tv_sec * 1000000ULL +
            (uint64_t)_cts.tv_nsec / 1000ULL;
      }

      uint64_t _one = 1;
      sys_write(evfd_chunk_done, &_one, 8);

      int meta_spin = 0;
      int max_meta_spin = global_eof ? 10 : 10000;
      while (atomic_load_acquire(&t_state->chunk_ready_head) <= claim_idx) {
        if (atomic_load_acquire(&g_state->ingest_eof_idx) != ~(uint64_t)0) {
          if (atomic_load_acquire(&t_state->chunk_queue_head) <= claim_idx)
            break;
        }

        if (atomic_load_acquire(&t_state->chunk_queue_head) <= claim_idx) {
          experienced_stall = true;
        }

        if (meta_spin < max_meta_spin) {
          cpu_relax();
          meta_spin++;
        } else {
          __atomic_fetch_add(&t_state->meta_waiters, 1, __ATOMIC_SEQ_CST);
          if (atomic_load_acquire(&t_state->chunk_ready_head) > claim_idx) {
            __atomic_fetch_sub(&t_state->meta_waiters, 1, __ATOMIC_SEQ_CST);
            break;
          }
          struct pollfd pfds[2] = {
              {.fd = evfd_meta_arr[steal_target], .events = POLLIN},
              {.fd = evfd_ingest_eof, .events = POLLIN}};
          /* W-REL6-4.1: bounded (ARCHITECTURE.md CROSS-PROCESS WAIT
           * ESCAPE) -- loop re-checks claim + abort every round. */
          poll(pfds, 2, 100);
          if (atomic_load_relaxed(&state[0].emergency_abort)) {
              __atomic_fetch_sub(&t_state->meta_waiters, 1, __ATOMIC_SEQ_CST);
              goto unified_scanner_eof;
          }
          if (pfds[0].revents & POLLIN) {
            uint64_t v;
            sys_read(evfd_meta_arr[steal_target], &v, 8);
          }
          __atomic_fetch_sub(&t_state->meta_waiters, 1, __ATOMIC_SEQ_CST);
          meta_spin = 0;
        }
      }

      if (atomic_load_acquire(&t_state->chunk_ready_head) <= claim_idx) {
        /* F15: this claim over-ran the victim's published chunks. Exiting
         * here is safe ONLY for a scanner over-claiming its OWN queue (the
         * exit condition implies everything published there is claimed by
         * someone). A THIEF's own queue was last seen empty and may have
         * received chunks since (indexer lag; ingest's min-backlog routing
         * feeds empty nodes) — exiting now orphans them. Re-check our own
         * queue instead; termination routes through the Instant NUMA
         * Tear-down path (global_eof && own publish-head exhausted), which
         * converges at global EOF. The own-scanner over-claim case reaches
         * the identical clean exit, so this change is strictly safe. */
        continue;
      }

      // PHYSICS FIX: Double-entry chunk accounting.
      __atomic_fetch_add(&state[my_node_id].stats_chunks_processed, 1,
                         __ATOMIC_RELAXED);
      if (steal_target != my_node_id) {
        __atomic_fetch_add(&state[my_node_id].stats_chunks_i_stole, 1,
                           __ATOMIC_RELAXED);
        __atomic_fetch_add(&state[steal_target].stats_chunks_stolen_from_me, 1,
                           __ATOMIC_RELAXED);
      }

      uint64_t current_major = t_state->chunk_queue[claim_idx & META_RING_MASK];
      meta = &g_state->meta_ring[current_major & META_RING_MASK];

      /* F-NUMA1: per-chunk meta snapshot. Every read of this chunk's
       * descriptor below uses these locals, never meta-> again for
       * the same chunk: a mid-scan recycle of the meta slot (same
       * slot mod META_RING_SIZE, now bounded by the ingest lifetime
       * bound but still possible across long shield stalls) would
       * otherwise stamp later batches with a future major (dup keys
       * + gap → silent orderer tail-drop). The snapshot instant is
       * the claim+ready point, when the slot is provably this
       * chunk's (indexer published ready for exactly this claim).
       * WRITES (actual_end/cum_lines publish) still go through meta
       * (own slot, indexer-pinned while unread — see the ingest
       * lifetime bound). */
      snap_major = meta->major_id;
      snap_raw_start = meta->raw_offset;
      snap_raw_len = meta->raw_length;
      snap_target = meta->target_node;

      /* F-NUMA1: publish scanner progress for the ingest
       * meta-lifetime bound (see ring_numa_ingest_main). Every
       * successful claim publishes here (with the snapshot above);
       * abandon paths never reach this point, leaving a
       * conservative stale-low pin. Relaxed store (progress hint). */
      atomic_store_relaxed(&state[my_node_id].scan_claim_major,
                           current_major);

      /* F-NUMA1 tripwire (env-gated, zero cost when off): log queue
       * vs meta major mismatches at claim time (first-read
       * staleness). The lifetime bound above should make this
       * unreachable; any firing is a loud diagnostic with node,
       * claim, and both majors. The env flag is cached per process
       * (one getenv for the run's lifetime, not per chunk).
       * TEMPORARY EXTENSION (revert): also log claim-to-snapshot
       * latency to distinguish scheduler-delayed readers (seconds)
       * from model errors (microseconds). */
      {
        static int _mm_diag = -1;
        if (_mm_diag < 0) {
          const char *_cd = getenv("FORKRUN_DIAG_NUMA1");
          _mm_diag = (_cd && _cd[0] == '1') ? 1 : 0;
        }
        if (_mm_diag) {
          struct timespec _ts;
          clock_gettime(CLOCK_MONOTONIC, &_ts);
          uint64_t _now_us = (uint64_t)_ts.tv_sec * 1000000ULL +
              (uint64_t)_ts.tv_nsec / 1000ULL;
          uint64_t _wait_us = (_now_us >= _claim_t_us) ?
              (_now_us - _claim_t_us) : 0;
          if (current_major != snap_major || _wait_us > 100000) {
            fprintf(stderr,
                    "forkrun [DIAG-NUMA1] MISMATCH node=%d steal=%d "
                    "claim=%" PRIu64 " queue-major=%" PRIu64
                    " meta-major=%" PRIu64 " claim-to-snap-us=%" PRIu64
                    "\n",
                    my_node_id, (steal_target != my_node_id) ? 1 : 0,
                    claim_idx, current_major, snap_major, _wait_us);
          }
        }
      }

      // ====================================================================
      // v3.5.0: -L (exact lines) NUMA PATH — the Scanner-Handoff Chain.
      //
      // The indexer is bypassed and the SCANNER owns both actual_end and
      // cum_lines for its chunk. Scanning is serialized by the cum_lines
      // chain (scan gate) — exactly what exact batch boundaries require,
      // since a boundary is a global-sequence property decidable only by
      // the scanner whose turn it is.
      //
      // UNIFIED HANDOFF — there is no case-1/case-2 split. Every scanner
      // traverses its ENTIRE own raw chunk exactly once (delimiter owner-
      // ship is exclusive: a line is counted by the scanner whose raw chunk
      // contains its terminating delimiter). The handoff is uniform:
      //   actual_end = start of the open batch (wherever it began — possibly
      //                in an earlier chunk), = actual_start if none is open
      //   cum_lines  = cumulative delimiter count through this chunk
      // The successor begins at its OWN raw_start seeded with
      // pending = cum_lines mod L. No scanner ever re-traverses a
      // predecessor's bytes — the open batch's earlier bytes are read only
      // by the WORKER that executes it (the -L cross-socket tax).
      //
      // INVARIANT (EOF-hang class): every chunk-exit path — normal end,
      // skip-past-cutoff, EOF sentinel — publishes BOTH values. Never wait
      // for data a scanner that exited will not produce.
      // ====================================================================
      if (is_numa && exact_lines && !byte_mode) {
        uint64_t raw_start = snap_raw_start;
        uint64_t raw_end = raw_start + snap_raw_len;

        // ---- (1) GATE: predecessor handoff, with cutoff escape ----
        uint64_t prev_cum = 0;
        uint64_t handoff_start = 0;
        bool past_cutoff = false;

        if (limit_items > 0) {
          uint64_t cutoff = atomic_load_acquire(&g_state->limit_cutoff_major);
          if (cutoff > 0 && (current_major + 1) > cutoff)
            past_cutoff = true;
        }

        if (!past_cutoff && current_major > 0) {
          struct ChunkMeta *pm =
              &g_state->meta_ring[(current_major - 1) & META_RING_MASK];
          /* W-REL6-4.15: predecessor descriptor snapshot (INVARIANTS
           * §17) -- acquire, once; pnode indexes waiter/evfd arrays
           * in the gate loop below. */
          uint32_t pnode =
              __atomic_load_n(&pm->target_node, __ATOMIC_ACQUIRE);
          int gate_spin = 0;
          int gate_budget = (global_num_nodes > (uint32_t)get_logical_cores()) ? 1000 : 10000;
          while (1) {
            uint64_t ae = atomic_load_acquire(&pm->actual_end);
            uint64_t cl = atomic_load_acquire(&pm->cum_lines);
            if ((ae & FLAG_META_READY) && (cl & FLAG_CUM_READY)) {
              handoff_start = ae & ~FLAG_META_READY;
              prev_cum = cl & ~FLAG_CUM_READY;
              break;
            }
            if (limit_items > 0) {
              uint64_t cutoff =
                  atomic_load_acquire(&g_state->limit_cutoff_major);
              if (cutoff > 0 && (current_major + 1) > cutoff) {
                past_cutoff = true;
                break;
              }
            }
            if (atomic_load_relaxed(&state[0].emergency_abort))
              goto unified_scanner_eof;
            if (gate_spin < gate_budget) {
              for (int _b = 0; _b < 16; _b++) cpu_relax();
              gate_spin += 16;
              int _del = (gate_spin < 3000) ? gate_spin : 3000;
              for (volatile int _d = 0; _d < _del; _d++) cpu_relax();
            } else {
              __atomic_fetch_add(&state[pnode].meta_waiters, 1,
                                 __ATOMIC_SEQ_CST);
              ae = atomic_load_acquire(&pm->actual_end);
              cl = atomic_load_acquire(&pm->cum_lines);
              bool resolved = (ae & FLAG_META_READY) && (cl & FLAG_CUM_READY);
              bool escaped = false;
              if (!resolved && limit_items > 0) {
                uint64_t cutoff =
                    atomic_load_acquire(&g_state->limit_cutoff_major);
                escaped = (cutoff > 0 && (current_major + 1) > cutoff);
              }
              if (!resolved && !escaped &&
                  !atomic_load_relaxed(&state[0].emergency_abort)) {
                struct pollfd gfds[2] = {
                    {.fd = evfd_meta_arr[pnode], .events = POLLIN},
                    {.fd = evfd_ingest_eof, .events = POLLIN}};
                poll(gfds, 2, 100); // bounded: cutoff/abort must be re-checked
                if (gfds[0].revents & POLLIN) {
                  uint64_t gv;
                  sys_read(evfd_meta_arr[pnode], &gv, 8);
                }
              }
              __atomic_fetch_sub(&state[pnode].meta_waiters, 1,
                                 __ATOMIC_SEQ_CST);
              if (resolved) {
                handoff_start = ae & ~FLAG_META_READY;
                prev_cum = cl & ~FLAG_CUM_READY;
                break;
              }
              if (escaped) {
                past_cutoff = true;
                break;
              }
              gate_spin = 0;
            }
          }
        }

        // Belt-and-suspenders: predecessor already at/over the limit.
        if (!past_cutoff && limit_items > 0 && prev_cum >= limit_items)
          past_cutoff = true;

        if (g_debug)
          fprintf(stderr,
                  "forkrun[DEBUG] -L GATE: node=%d major=%lu handoff=%lu "
                  "prev_cum=%lu pending=%lu past_cutoff=%d\n",
                  my_node_id, current_major, handoff_start, prev_cum,
                  prev_cum % L, (int)past_cutoff);

        // ---- (2) SKIP PATH (past cutoff): carry sentinel forward ----
        if (past_cutoff) {
          if (limit_items > 0)
            prev_cum = limit_items; // sentinel: at/past the limit
          batch_start = raw_start;
          bool _skipped = false;
          UNIFIED_SCANNER_FLUSH(0, true, snap_major, 0, raw_start, _skipped);
          if (!_skipped) {
            chunk_bounds[cb_head & 15] = local_scan_idx;
            cb_head++;
          }
          atomic_store_release(&meta->actual_end,
                               raw_start | FLAG_META_READY);
          atomic_store_release(&meta->cum_lines, prev_cum | FLAG_CUM_READY);
          __atomic_thread_fence(__ATOMIC_SEQ_CST);
          uint32_t mw = atomic_load_relaxed(
              &state[snap_target].meta_waiters);
          if (mw > 0) {
            uint64_t v = mw;
            sys_write(evfd_meta_arr[snap_target], &v, 8);
          }
          UNIFIED_ADAPTIVE_COMMIT(true);
          continue;
        }

        // ---- (3) EOF SENTINEL CHUNK: flush the pending partial batch ----
        // raw_length == 0 iff this is the ingest EOF sentinel; its
        // raw_offset is the true end-of-stream byte offset.
        if (snap_raw_len == 0) {
          uint64_t eof_off = snap_raw_start;
          batch_start = handoff_start;
          bool _skipped = false;
          // Flush pending carried lines; zero-length sentinel (0) when none pending
          UNIFIED_SCANNER_FLUSH(prev_cum % L, true, snap_major, 0, eof_off, _skipped);
          if (!_skipped) {
            chunk_bounds[cb_head & 15] = local_scan_idx;
            cb_head++;
          }
          if (g_debug)
            fprintf(stderr,
                    "forkrun[DEBUG] -L EOF_TAIL: node=%d major=%lu "
                    "[%lu,%lu)\n",
                    my_node_id, current_major, handoff_start, eof_off);
          atomic_store_release(&meta->actual_end, eof_off | FLAG_META_READY);
          atomic_store_release(&meta->cum_lines, prev_cum | FLAG_CUM_READY);
          __atomic_thread_fence(__ATOMIC_SEQ_CST);
          uint32_t mw = atomic_load_relaxed(
              &state[snap_target].meta_waiters);
          if (mw > 0) {
            uint64_t v = mw;
            sys_write(evfd_meta_arr[snap_target], &v, 8);
          }
          UNIFIED_ADAPTIVE_COMMIT(true);
          continue;
        }

        // ---- (4) SCAN: count own-chunk delimiters, publish exact-L batches
        {
          uint64_t pending_carried = prev_cum % L;
          // Lines already sealed in complete batches. Every complete batch
          // is exactly L lines, so the sealed portion of prev_cum is its
          // multiple-of-L part — the open batch holds the remainder. This
          // is what makes the -n budget exact: carried pending lines live
          // in lines_in_batch and are absent from `sealed`, so they are
          // never double-counted.
          uint64_t sealed = prev_cum - pending_carried;

          uint64_t lines_in_batch = pending_carried;
          uint64_t counted = 0;   // delimiters found in THIS chunk
          uint64_t published = 0; // lines sealed into batches by this scanner
          uint32_t l_minor = 0;
          bool l_last_flushed = false;
          bool l_limit_hit = false;

          batch_start = handoff_start;
          buf_base_offset = raw_start;
          p = buf;
          end = buf;

          while (1) {
            if (p >= end) {
              if (buf_base_offset + (uint64_t)(end - buf) >= raw_end)
                break; // chunk exhausted — always scan to the very end
              if (atomic_load_relaxed(&state[0].emergency_abort))
                goto unified_scanner_eof;
              uint64_t read_start = buf_base_offset + (uint64_t)(end - buf);
              size_t to_read = chunk_sz;
              if (read_start + to_read > raw_end)
                to_read = raw_end - read_start;
              ssize_t n;
              do {
                n = pread(fd_or_memfd, buf, to_read, (off_t)read_start);
              } while (n < 0 && errno == EINTR);
              if (n <= 0)
                break; // defensive: treat as chunk end
              buf_base_offset = read_start;
              p = buf;
              end = buf + n;
            }

            {
              // F28: jump straight to the need-th delimiter (SIMD
              // skip-ahead where available) instead of one memchr per
              // line. need is clamped by the -n budget below, so a hit
              // completes at most one batch and crosses the limit at most
              // exactly. No BytesMax capping: exact lines cannot be
              // byte-capped (see the -L/-b override warning).
              uint64_t need = L - lines_in_batch;
              if (limit_items > 0) {
                uint64_t spent = sealed + published + lines_in_batch;
                uint64_t budget =
                    (spent >= limit_items) ? 0 : (limit_items - spent);
                if (budget == 0) {
                  // No budget left for even one more line: seal the open
                  // partial (if any) as the final limited batch, publish
                  // the cutoff BEFORE the handoff, and stop. The per-line
                  // path below can never observe this state (it breaks on
                  // the budget_hit flush), so this arm is reachable only
                  // defensively — and it must not emit a spurious 0-line
                  // batch.
                  if (lines_in_batch > 0) {
                    uint64_t _bnd =
                        buf_base_offset + (uint64_t)(p - buf);
                    bool _is_last = (_bnd >= raw_end);
                    bool _skipped = false;
                    UNIFIED_SCANNER_FLUSH(lines_in_batch, _is_last,
                                          snap_major, l_minor, _bnd,
                                          _skipped);
                    l_minor++;
                    if (_is_last && !_skipped) {
                      l_last_flushed = true;
                      chunk_bounds[cb_head & 15] = local_scan_idx;
                      cb_head++;
                    }
                    batch_start = _bnd;
                    published += lines_in_batch;
                    lines_in_batch = 0;
                  }
                  l_limit_hit = true;
                  atomic_store_release(&g_state->limit_cutoff_major,
                                       snap_major + 1);
                  break;
                }
                if (need > budget)
                  need = budget;
              }
              char *hit = scan_nth_delim(p, end, need, delim);
              if (!hit) {
                // Fewer than need delimiters in [p, end): no complete
                // batch (and no budget crossing) can form here.
                if (buf_base_offset + (uint64_t)(end - buf) >= raw_end) {
                  // Buffer already covers the chunk tail: count the
                  // stragglers once and transfer the open batch via the
                  // handoff below.
                  uint64_t tail =
                      fast_count_delim(p, end, delim);
                  counted += tail;
                  lines_in_batch += tail;
                  p = end;
                  break;
                }
                p = end; // trigger the pread refill above
                continue;
              }
              p = hit;
              counted += need;
              lines_in_batch += need;
            }

            // Batches complete at exactly L; the -n budget may clamp the
            // FINAL batch short. sealed+published+lines_in_batch is the
            // cumulative total sealed once this batch publishes; the F28
            // jump claims up to `need` lines at once (need <= L -
            // lines_in_batch, budget-clamped), so it reaches limit_items
            // exactly (no under/over-delivery).
            bool complete = (lines_in_batch >= L);
            bool budget_hit = false;
            if (limit_items > 0 &&
                (sealed + published + lines_in_batch) >= limit_items)
              budget_hit = true;

            if (complete || budget_hit) {
              uint64_t bnd = buf_base_offset + (uint64_t)(p - buf);
              bool is_last = (bnd >= raw_end);
              bool _skipped = false;
              UNIFIED_SCANNER_FLUSH(lines_in_batch, is_last, snap_major, l_minor, bnd, _skipped);
              l_minor++;
              if (is_last && !_skipped) {
                l_last_flushed = true;
                chunk_bounds[cb_head & 15] = local_scan_idx;
                cb_head++;
              }
              batch_start = bnd;
              published += lines_in_batch;
              lines_in_batch = 0;
              if (!_skipped) {
                atomic_store_relaxed(&local_state->current_batch_size, L);
                ADAPTIVE_FLOW_CONTROL(local_state, false, my_node_id);
              }
              if (budget_hit) {
                l_limit_hit = true;
                // Cutoff BEFORE handoff (same ordering rule as the -n path)
                atomic_store_release(&g_state->limit_cutoff_major,
                                     snap_major + 1);
                break;
              }
            }
          }

          total_scanned += counted;
          atomic_store_relaxed(&local_state->total_lines_scanned,
                               total_scanned);

          // Chunk ended with an open batch (or a skipped last batch):
          // zero-length sentinel advances the orderer's major; the open
          // batch transfers via actual_end = batch_start. This covers the
          // no-complete-batch case (actual_end = actual_start) and the
          // mid-next-batch case (actual_end = last batch boundary)
          // identically — the unified handoff.
          if (!l_last_flushed) {
            bool _skipped = false;
            UNIFIED_SCANNER_FLUSH(0, true, snap_major, l_minor, batch_start, _skipped);
            if (!_skipped) {
              chunk_bounds[cb_head & 15] = local_scan_idx;
              cb_head++;
            }
          }

          // Publish the handoff for scanner N+1: actual_end = start of the
          // open batch; cum_lines = cumulative count through this chunk.
          uint64_t my_cum = prev_cum + counted;
          atomic_store_release(&meta->actual_end,
                               batch_start | FLAG_META_READY);
          atomic_store_release(&meta->cum_lines, my_cum | FLAG_CUM_READY);
          __atomic_thread_fence(__ATOMIC_SEQ_CST);
          uint32_t mw = atomic_load_relaxed(
              &state[snap_target].meta_waiters);
          if (mw > 0) {
            uint64_t v = mw;
            sys_write(evfd_meta_arr[snap_target], &v, 8);
          }
          if (g_debug)
            fprintf(stderr,
                    "forkrun[DEBUG] -L CHUNK_END: node=%d major=%lu "
                    "counted=%lu cum=%lu actual_end=%lu\n",
                    my_node_id, current_major, counted, my_cum, batch_start);

          UNIFIED_ADAPTIVE_COMMIT(true);

          if (l_limit_hit)
            break; // limit crossed; cutoff is set for all successors
          continue;
        }
      }
      // ================= end v3.5.0 -L NUMA path ========================


      uint64_t act_end_flag = atomic_load_acquire(&meta->actual_end);
      uint64_t actual_end = act_end_flag & ~FLAG_META_READY;

      uint64_t actual_start = 0;
      if (current_major > 0) {
        struct ChunkMeta *prev_meta =
            &g_state->meta_ring[(current_major - 1) & META_RING_MASK];
        uint64_t prev_act_end;
        /* W-REL6-4.15: predecessor descriptor snapshot (INVARIANTS
         * §17) -- acquire, once; shared by both wait macros below. */
        uint32_t tnode =
            __atomic_load_n(&prev_meta->target_node, __ATOMIC_ACQUIRE);
        WAIT_FOR_META_READY(prev_act_end, prev_meta, tnode,
                             goto unified_scanner_eof);
        actual_start = prev_act_end & ~FLAG_META_READY;

        // v3.5: Cumulative Line Count Chain Gating
        // EOF-HANG FIX: never wait for a count a dead scanner will never
        // publish. If the cutoff is already set and this whole chunk is past
        // it, skip immediately; if not, the wait re-checks the cutoff every
        // iteration (the crossing scanner can set it while we're blocked).
        if (limit_items > 0 && !byte_mode) {
          bool past_cutoff = false;
          uint64_t cutoff = atomic_load_acquire(&g_state->limit_cutoff_major);
          if (cutoff > 0 && (current_major + 1) > cutoff) {
            past_cutoff = true;
          } else {
            uint64_t prev_cum_raw;
            WAIT_FOR_CUM_LINES_OR_CUTOFF(prev_cum_raw, prev_meta, tnode,
                                         current_major, past_cutoff,
                                         goto unified_scanner_eof);
            if (!past_cutoff)
              prev_cum_lines = prev_cum_raw & ~FLAG_CUM_READY;
          }

          if (past_cutoff) {
            // Our entire chunk is past the limit. Skip scanning!
            // Sentinel (>= limit) so any reader that misses the cutoff still
            // computes a zero budget and propagates the skip down the chain.
            prev_cum_lines = limit_items;
            batch_start = actual_start;
            current_p_offset = actual_start;

            bool _skipped = false;
            UNIFIED_SCANNER_FLUSH(0, true, snap_major, 0, actual_start, _skipped);
            if (!_skipped) {
              chunk_bounds[cb_head & 15] = local_scan_idx;
              cb_head++;
            }
            // Propagate cum_lines forward so subsequent chunks also skip cleanly
            atomic_store_release(&meta->cum_lines, prev_cum_lines | FLAG_CUM_READY);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            uint32_t mw = atomic_load_relaxed(&state[snap_target].meta_waiters);
            if (mw > 0) {
              uint64_t v = mw;
              sys_write(evfd_meta_arr[snap_target], &v, 8);
            }
            UNIFIED_ADAPTIVE_COMMIT(true);
            continue; // Move to next chunk
          }
        } else {
          prev_cum_lines = 0;
        }
      } else {
        prev_cum_lines = 0;
      }

      chunk_lines_scanned = 0;

      if (actual_start >= actual_end) {
        batch_start = actual_start;
        bool _skipped = false;
        UNIFIED_SCANNER_FLUSH(0, true, snap_major, 0, actual_start, _skipped);
        if (!_skipped) {
          chunk_bounds[cb_head & 15] = local_scan_idx;
          cb_head++;
        }
        if (limit_items > 0 && !byte_mode) {
          atomic_store_release(&meta->cum_lines, prev_cum_lines | FLAG_CUM_READY);
          __atomic_thread_fence(__ATOMIC_SEQ_CST);
          uint32_t mw = atomic_load_relaxed(&state[snap_target].meta_waiters);
          if (mw > 0) {
            uint64_t v = mw;
            sys_write(evfd_meta_arr[snap_target], &v, 8);
          }
        }
        if (!_skipped) UNIFIED_ADAPTIVE_COMMIT(true);
        continue;
      }

      // Check byte-mode limit
      if (byte_mode && limit_items > 0) {
        if (actual_start >= limit_items) {
          // Entire chunk past byte limit: emit empty sentinel and continue
          batch_start = actual_start;
          bool _skipped = false;
          UNIFIED_SCANNER_FLUSH(0, true, snap_major, 0, actual_start, _skipped);
          if (!_skipped) {
            chunk_bounds[cb_head & 15] = local_scan_idx;
            cb_head++;
          }
          UNIFIED_ADAPTIVE_COMMIT(true);
          continue;
        } else if (actual_end > limit_items) {
          actual_end = limit_items; // Clamp exact crossing byte
        }
      }

      chunk_end = actual_end;
      current_p_offset = actual_start;
      batch_start = current_p_offset;
      buf_base_offset = current_p_offset;
      p = buf;
      end = buf;

    } else {
      if (status == 1 && p >= end) {
        // UMA EOF with no trailing delimiter: the inner loop consumed
        // the buffer (p = end) but never found a delimiter, so
        // pending_lines stayed 0 and no flush was triggered.  If
        // batch_start < current position, there is unflushed data
        // spanning the entire stream (or the tail since the last
        // delimiter).  Force-flush it as a single batch, exactly as
        // the NUMA path does via its chunk_eof_flushed guard.
        if (!byte_mode) {
          uint64_t final_off = buf_base_offset + (uint64_t)(p - buf);
          if (batch_start < final_off) {
            bool _skipped = false;
            UNIFIED_SCANNER_FLUSH(1, false, 0, 0, final_off, _skipped);
            batch_start = final_off;
          }
        }
        break;
      }
      current_p_offset = buf_base_offset + (uint64_t)(p - buf);
    }

    bool current_stall = experienced_stall;
    experienced_stall = false;

    {
      uint64_t _xLim = W + DAMPING_OFFSET;
      if (current_stall ||
          (!is_numa && atomic_load_relaxed(&local_state->active_waiters) > 0))
        stall_meter = (stall_meter + _xLim) >> 1;
      else
        stall_meter >>= 1;

      if (atomic_load_relaxed(&local_state->active_waiters) > 0)
        starve_meter = (starve_meter + _xLim) >> 1;
      else
        starve_meter >>= 1;

      atomic_store_relaxed(&local_state->current_stall_meter, stall_meter);
      atomic_store_relaxed(&local_state->current_starve_meter, starve_meter);
    }

    while ((is_numa && current_p_offset < chunk_end) ||
           (!is_numa && (status != 1 || p < end))) {

      if (!is_numa && (p >= end || force_refill) && status != 1) {
        force_refill = false;
        uint64_t prev_avail = (p < end) ? (uint64_t)(end - p) : 0;
        current_p_offset = buf_base_offset + (uint64_t)(p - buf);

        // WORMHOLE FIX 4: UMA EOF Race Shield
        // Capture ingest_complete BEFORE pread. If it becomes complete
        // after pread returns 0, we must loop to verify no final bytes slipped in.
        bool was_complete = atomic_load_acquire(&local_state->ingest_complete);

        ssize_t n;
        do {
          if (atomic_load_relaxed(&state[0].emergency_abort)) goto unified_scanner_eof;
          n = pread(fd_or_memfd, buf, chunk_sz, (off_t)current_p_offset);
        } while (n < 0 && errno == EINTR);

        if (n > 0 && (uint64_t)n > prev_avail) {
          buf_base_offset = current_p_offset;
          p = buf;
          end = buf + n;
          status = 0;
          stall_meter >>= 1;
        } else {
          if (n > 0) {
            buf_base_offset = current_p_offset;
            p = buf;
            end = buf + n;
          }

          if (was_complete) {
            // It was complete BEFORE pread. 'n' is absolute truth.
            if (n == 0 || (n > 0 && (uint64_t)n <= prev_avail))
                status = 1;
          } else {
            // Check if it became complete in the background
            if (!atomic_load_acquire(&local_state->ingest_complete)) {
              struct pollfd pfds[2] = {{.fd = evfd_ingest_data, .events = POLLIN},
                                       {.fd = evfd_ingest_eof, .events = POLLIN}};
              if (poll(pfds, 2, 0) > 0) {
                if (pfds[1].revents & POLLIN)
                  atomic_store_release(&local_state->ingest_complete, 1);
              }
            }

            if (atomic_load_acquire(&local_state->ingest_complete)) {
              // It became complete AFTER our pread. We cannot trust 'n'.
              // We must loop around and pread one last time.
              force_refill = true;
              continue;
            } else {
              // Still not complete. Go into wait routine.
              status = 0;
              bool starving =
                  (atomic_load_relaxed(&local_state->active_waiters) > 0);
              UNIFIED_ADAPTIVE_COMMIT(starving);

              int poll_timeout = 100;
              if (starving && timeout_us >= 0) {
                if (first_wait_ts == 0)
                  first_wait_ts = get_us_time();
                uint64_t now = get_us_time();
                if (timeout_us == 0 ||
                    (now - first_wait_ts >= (uint64_t)timeout_us))
                  poll_timeout = 0;
                else {
                  uint64_t rem = (timeout_us - (now - first_wait_ts)) / 1000;
                  poll_timeout = (rem > 100) ? 100 : (int)rem;
                }
              } else
                first_wait_ts = 0;

              struct pollfd pfds[2] = {{.fd = evfd_ingest_data, .events = POLLIN},
                                       {.fd = evfd_ingest_eof, .events = POLLIN}};
              if (poll(pfds, 2, poll_timeout) > 0) {
                // EMERGENCY BYPASS
                if (atomic_load_relaxed(&state[0].emergency_abort)) {
                    goto unified_scanner_eof;
                }
                bool data_fired = (pfds[0].revents & POLLIN) != 0;
                bool eof_fired = (pfds[1].revents & POLLIN) != 0;

                // RULE: 1. check if local work evfd was non-zero. consume & loop
                if (data_fired) {
                  uint64_t v;
                  sys_read(evfd_ingest_data, &v, 8);
                }
                // RULE: 3. check EOF evfd ONLY if work evfd is zero
                else if (eof_fired) {
                  atomic_store_release(&local_state->ingest_complete, 1);
                }
              }
              current_stall = true;
              stall_meter = (stall_meter + (W + DAMPING_OFFSET)) >> 1;
              if (p < end)
                force_refill = true;
              continue;
            }
          }
        }
      }

      bool flush = false;
      bool force_flush_bytes = false; // WORMHOLE FIX 8

      if (byte_mode) {
        uint64_t avail =
            is_numa ? (chunk_end - current_p_offset) : (uint64_t)(end - p);
        uint64_t take = 0;

        if (limit_items > 0) {
          if (!is_numa && total_scanned >= limit_items) {
            status = 1;
            break;
          }
        }

        if (avail >= L) {
          take = L;
          flush = true;
          first_wait_ts = 0;
        } else if (avail > 0) {
          if ((!is_numa && status == 1) || is_numa) {
            take = avail;
            flush = true;
          } else if (atomic_load_relaxed(&local_state->active_waiters) > 0) {
            if (timeout_us == 0) {
              take = avail;
              flush = true;
            } else if (timeout_us > 0 && first_wait_ts > 0 &&
                       (get_us_time() - first_wait_ts >=
                        (uint64_t)timeout_us)) {
              take = avail;
              flush = true;
              first_wait_ts = 0;
            }
          }
        }

        if (flush && limit_items > 0) {
          if (!is_numa) {
            if (total_scanned + take >= limit_items) {
              take = limit_items - total_scanned;
              status = 1;
            }
          } else {
            // v3.5: NUMA byte-mode uses chunk clamping, not global_scanned
            // actual_end was already clamped to limit_items, and chunks past limit are skipped.
            // If we are at the limit boundary, clamp take and signal limit_reached.
            if (current_p_offset >= limit_items) {
              take = 0;
              flush = false;
              break;
            }
            if (current_p_offset + take > limit_items) {
              take = limit_items - current_p_offset;
              limit_reached = true;
            }
          }
        }

        if (flush) {
          current_p_offset =
              is_numa ? (current_p_offset + take)
                      : (buf_base_offset + (uint64_t)(p - buf) + take);
          if (!is_numa)
            pending_lines = 0;

          bool is_last = is_numa ? (current_p_offset >= chunk_end) : false;
          bool _skipped = false;
          UNIFIED_SCANNER_FLUSH(0, is_last, is_numa ? snap_major : 0, minor_idx, current_p_offset, _skipped);
          if (is_last)
            chunk_eof_flushed = true;
          if (is_numa) {
            minor_idx++;
            if (is_last && !_skipped) {
              chunk_bounds[cb_head & 15] = local_scan_idx;
              cb_head++;
            }
          }

          p += take;
          batch_start += is_numa ? take : current_p_offset - batch_start;
          total_scanned += take;
          pending_lines = 0;

          if (!_skipped) {
            int node_arg = is_numa ? my_node_id : -1;
            atomic_store_relaxed(&local_state->current_batch_size, take);
            ADAPTIVE_FLOW_CONTROL(local_state, current_stall, node_arg);
          }
        } else {
          if (!is_numa)
            force_refill = true;
        }
      } else {
        uint64_t scan_target = (L > pending_lines) ? (L - pending_lines) : 0;
        if (limit_items > 0) {
          if (!is_numa) {
            if (total_scanned >= limit_items) {
              status = 1;
              // NOTE: breaks with current_p_offset == batch_start (post-flush
              // invariant) — the tail flush below publishes an empty
              // [batch_start, batch_start) chunk-end marker. This is correct
              // but depends on the invariant. Do not recompute current_p_offset
              // here without preserving this property.
              break;
            }
            uint64_t rem = limit_items - total_scanned;
            if (scan_target > rem)
              scan_target = rem;
            if (rem == 0) {
              status = 1;
              scan_target = 0;
            }
          } else {
            // v3.5: NUMA line-mode uses cumulative chain, not global_scanned
            if (!byte_mode) {
              uint64_t current_consumed = prev_cum_lines + chunk_lines_scanned;
              if (current_consumed >= limit_items) {
                break;
              }
              uint64_t rem = limit_items - current_consumed;
              if (scan_target > rem)
                scan_target = rem;
            }
          }
        }
        if (scan_target == 0 && !limit_reached &&
            (!is_numa ? status != 1 : true))
          scan_target = 1;

        uint64_t lines_found = 0;

        char *safe_end = end;
        if (BytesMax > 0) {
          uint64_t max_overhead = (scan_target + 1) * 8;
          if (BytesMax <= max_overhead)
            safe_end = p;
          else {
            uint64_t max_payload = BytesMax - max_overhead;
            uint64_t current_payload =
                (buf_base_offset + (p - buf)) - batch_start;
            if (current_payload >= max_payload)
              safe_end = p;
            else if (max_payload - current_payload < (uint64_t)(end - p)) {
              safe_end = p + (max_payload - current_payload);
            }
          }
        }

        char *simd_res = try_simd_scan(p, safe_end, scan_target, delim);
        if (simd_res) {
          lines_found = scan_target;
          p = simd_res;
        } else {
          while (lines_found < scan_target) {
            if (atomic_load_relaxed(&state[0].emergency_abort)) goto unified_scanner_eof;
            if (p >= end) {
              if (is_numa) {
                uint64_t read_start = buf_base_offset + (p - buf);
                size_t to_read = chunk_sz;
                if (read_start + to_read > chunk_end)
                  to_read = chunk_end - read_start;
                if (to_read > 0) {
                  ssize_t n;
                  do {
                    if (atomic_load_relaxed(&state[0].emergency_abort)) goto unified_scanner_eof;
                    n = pread(fd_or_memfd, buf, to_read, read_start);
                  } while (n < 0 && errno == EINTR);
                  if (n > 0) {
                    buf_base_offset = read_start;
                    p = buf;
                    end = buf + n;
                  } else {
                    chunk_end = buf_base_offset + (end - buf);
                    break;
                  }
                } else
                  break;
              } else {
                break;
              }
            }

            char *nl = memchr(p, delim, end - p);
            if (nl) {
              if (BytesMax > 0 && lines_found > 0) {
                uint64_t line_end_offset =
                    buf_base_offset + (uint64_t)((nl + 1) - buf);
                uint64_t payload = line_end_offset - batch_start;
                uint64_t overhead = (lines_found + 1) * 8;
                if ((payload + overhead) > BytesMax) {
                  // WORMHOLE FIX 8: The BytesMax Continuation
                  // Do NOT set limit_reached (which triggers global EOF).
                  // Instead, force a flush so the scanner continues processing the rest of the chunk.
                  force_flush_bytes = true;
                  break;
                }
              }
              lines_found++;
              p = nl + 1;
            } else {
              if (is_numa) {
                uint64_t curr_pos = buf_base_offset + (end - buf);
                if (curr_pos >= chunk_end) {
                  lines_found++;
                  p = end;
                  break;
                } else
                  p = end;
              } else {
                // UMA: always advance p past the scanned buffer so that
                // current_p_offset tracks correctly across refills.
                // Without this, a delimiter-free stream causes the scanner
                // to re-read the same chunk_sz window forever and publish
                // only the final buffer at EOF (the "4 MB cutoff" bug).
                // lines_found is only incremented at true EOF so that
                // pending_lines stays 0 and force_refill keeps firing
                // until the ingest thread signals completion.
                if (status == 1 && p < end)
                  lines_found++;
                p = end;
                break;
              }
            }
          }
        }

        // v3.5: Deterministic -n Line Budget Clamping (replaces global_scanned race)
        if (is_numa && limit_items > 0 && !byte_mode && lines_found > 0) {
          uint64_t running_total = prev_cum_lines + chunk_lines_scanned + lines_found;

          if (running_total >= limit_items) {
            uint64_t allowed = limit_items - (prev_cum_lines + chunk_lines_scanned);
            if (allowed < lines_found) {
              // Rewind to the exact delimiter of the allowed-th line
              int64_t bs_rel = (int64_t)batch_start - (int64_t)buf_base_offset;
              if (bs_rel >= 0 && bs_rel <= (int64_t)(end - buf)) {
                char *rewind_p = buf + bs_rel;
                for (uint64_t _k = 0; _k < allowed; _k++) {
                  char *nl = memchr(rewind_p, delim, end - rewind_p);
                  if (nl) rewind_p = nl + 1;
                  else break;
                }
                p = rewind_p;
              } else {
                uint64_t cur_pos = batch_start;
                uint64_t found = 0;
                char tmp_buf[4096];
                while (found < allowed) {
                  ssize_t rn;
                  do {
                    rn = pread(fd_or_memfd, tmp_buf, sizeof(tmp_buf), (off_t)cur_pos);
                  } while (rn < 0 && errno == EINTR);
                  if (rn <= 0) break;
                  char *tp = tmp_buf;
                  char *te = tmp_buf + rn;
                  while (found < allowed && tp < te) {
                    char *nl = memchr(tp, delim, te - tp);
                    if (nl) { found++; tp = nl + 1; }
                    else { tp = te; }
                  }
                  cur_pos += (uint64_t)(tp - tmp_buf);
                  if (found >= allowed) break;
                }
                buf_base_offset = cur_pos;
                p = buf;
                end = buf;
              }
              lines_found = allowed;
            }
            limit_reached = true;

            // Publish 1-based cutoff signal BEFORE publishing cum_lines
            atomic_store_release(&g_state->limit_cutoff_major, snap_major + 1);
          }
          chunk_lines_scanned += lines_found;
        }

        pending_lines += lines_found;
        total_scanned += lines_found;
        atomic_store_relaxed(&local_state->total_lines_scanned, total_scanned);
        current_p_offset = buf_base_offset + (p - buf);

        if (!is_numa && limit_items > 0 && total_scanned >= limit_items)
          status = 1;

        if (pending_lines > 0) {
          if (pending_lines >= L || limit_reached || force_flush_bytes ||
              (is_numa && current_p_offset >= chunk_end) ||
              (!is_numa && status == 1)) {
            flush = true;
          } else if (starve_meter >= (W + DAMPING_OFFSET - 3)) {
            bool trigger = (stall_meter >= (W + DAMPING_OFFSET - 3));
            if (trigger && !exact_lines) {
              if (timeout_us == 0)
                flush = true;
              else if (timeout_us > 0) {
                if (first_wait_ts == 0)
                  first_wait_ts = get_us_time();
                if (get_us_time() - first_wait_ts >= (uint64_t)timeout_us)
                  flush = true;
              }
            }
          }
          if (flush)
            first_wait_ts = 0;
        } else if (!is_numa)
          force_refill = true;

        if (flush) {
          // WORMHOLE FIX 8: Ensure a force_flush_bytes doesn't accidentally trigger a FLAG_MAJOR_EOF chunk end
          bool is_last = is_numa
                             ? (current_p_offset >= chunk_end || limit_reached)
                             : false;
          bool _skipped = false;
          UNIFIED_SCANNER_FLUSH(pending_lines, is_last, is_numa ? snap_major : 0, minor_idx, current_p_offset, _skipped);
          if (is_last)
            chunk_eof_flushed = true;
          if (is_numa) {
            minor_idx++;
            if (is_last && !_skipped) {
              chunk_bounds[cb_head & 15] = local_scan_idx;
              cb_head++;
            }
          }
          batch_start = current_p_offset;
          pending_lines = 0;

          if (!_skipped) {
            int node_arg = is_numa ? my_node_id : -1;
            atomic_store_relaxed(&local_state->current_batch_size, L);
            ADAPTIVE_FLOW_CONTROL(local_state, current_stall, node_arg);
          }
        } else if (!is_numa)
          force_refill = true;
      }
      if (limit_reached)
        break;
    }

    if (is_numa && !chunk_eof_flushed) {
      bool _skipped = false;
      UNIFIED_SCANNER_FLUSH(pending_lines, true, snap_major, minor_idx, current_p_offset, _skipped);
      minor_idx++;
      if (!_skipped) {
        chunk_bounds[cb_head & 15] = local_scan_idx;
        cb_head++;
      }
      batch_start = current_p_offset;
      pending_lines = 0;
    }

    if (is_numa) {
      // v3.5: Use lagging write_idx to enable tail wind-down (like UMA)
      bool _starving = (atomic_load_relaxed(&local_state->active_waiters) > 0);
      UNIFIED_ADAPTIVE_COMMIT(_starving);

      // v3.5: Publish cumulative line count for this chunk
      if (limit_items > 0 && !byte_mode) {
        uint64_t my_cum_lines = prev_cum_lines + chunk_lines_scanned;
        atomic_store_release(&meta->cum_lines, my_cum_lines | FLAG_CUM_READY);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint32_t mw = atomic_load_relaxed(&state[snap_target].meta_waiters);
        if (mw > 0) {
          uint64_t v = mw;
          sys_write(evfd_meta_arr[snap_target], &v, 8);
        }
      }
    }

    if (limit_reached) break;
    // UMA still uses total_scanned for limit break
    if (!is_numa && limit_items > 0 && total_scanned >= limit_items) break;
  }

unified_scanner_eof:
  // =========================================================
  // 3. FINALIZATION (NUMA Finish vs UMA Tail Re-batching)
  // =========================================================

  if (fd_spawn >= 0) {
    uint64_t W_curr = atomic_load_relaxed(&local_state->active_workers);
    if (W_curr < W_max_val) {
      uint64_t r_idx = atomic_load_relaxed(&local_state->read_idx);
      uint64_t backlog = (local_scan_idx > r_idx) ? local_scan_idx - r_idx : 0;
      uint64_t W_target = (backlog > W_max_val) ? W_max_val : backlog;
      if (W_target > W_curr) {
        uint64_t needed = W_target - W_curr;
        if (needed > 0) {
          char sbuf[64];
          int slen;
          if (is_numa)
            slen = snprintf(sbuf, sizeof(sbuf), "%d:%lu\n", my_node_id, needed);
          else
            slen = snprintf(sbuf, sizeof(sbuf), "%lu\n", needed);
          if (slen > 0)
            robust_pipe_write(fd_spawn, sbuf, slen);
          W += needed;
        }
      }
    }
  }

  if (is_numa) {
    // v3.3.0+: No PUBLISH_BATCH_SIZE needed at EOF. Workers always claim exactly
    // 1 slot (single atomic_fetch_add); once write_idx stops advancing they
    // observe read_idx >= write_idx and proceed to the EOF condition check.
    atomic_store_release(&local_state->write_idx, local_scan_idx);
    atomic_store_release(&local_state->scanner_finished, 1);

    // RULE: Set EOF evfd ONLY after scanner is fully finished
    uint64_t blast = 999999;
    sys_write(evfd_eof_arr[my_node_id], &blast, 8);

    if (fd_spawn >= 0) { /* Sentinel write removed */ }
  } else {
    // --- PHYSICS FIX: Prevent UMA ghost batches violating exact limit ---
    bool limit_hit = (limit_items > 0 && total_scanned >= limit_items);

    if (!byte_mode && !exact_lines && !fixed_batch && !limit_hit && !atomic_load_relaxed(&state[0].emergency_abort)) {
      // v3.3.0 tail: Force-commit all locally-written ring slots before computing
      // L_tail, ensuring local_write_idx == local_scan_idx here so that only
      // pending_lines and the current read buffer need to be counted below.
      atomic_store_release(&local_state->write_idx, local_scan_idx);
      local_write_idx = local_scan_idx;
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
      uint32_t _aw_tail = atomic_load_acquire(&local_state->active_waiters);
      if (_aw_tail > 0) {
        uint64_t _v_tail = _aw_tail;
        sys_write(evfd_eof_arr[0], &_v_tail, 8);
      }

      // L_tail = lines pending in current batch (not yet in a ring slot)
      //        + lines remaining in the current read buffer (not yet scanned)
      // Lines in already-committed ring slots are counted separately by workers.
      uint64_t L_tail = pending_lines;
      char *p_scan = p;

      while (p_scan < end) {
        char *nl = memchr(p_scan, delim, end - p_scan);
        if (nl) {
          L_tail++;
          p_scan = nl + 1;
        } else {
          if (p_scan < end)
            L_tail++;
          break;
        }
      }
      // No uncommitted slots to count: force-commit above guarantees
      // local_write_idx == local_scan_idx before this point.

      uint64_t tail_start_offset =
          (local_scan_idx > local_write_idx)
              ? state[0].offset_ring[local_write_idx & RING_MASK]
              : batch_start;
      local_scan_idx = local_write_idx;
      int64_t buf_rel = (int64_t)tail_start_offset - (int64_t)buf_base_offset;
      if (buf_rel >= 0 && buf_rel < (int64_t)chunk_sz) {
        p = buf + buf_rel;
        batch_start = tail_start_offset;
      } else {
        buf_base_offset = tail_start_offset;
        batch_start = tail_start_offset;
        ssize_t n;
        do {
          n = pread(fd_or_memfd, buf, chunk_sz, (off_t)tail_start_offset);
        } while (n < 0 && errno == EINTR);
        p = buf;
        end = buf + (n > 0 ? n : 0);
      }
      uint64_t R = 1;
      if (L > 0) {
        uint64_t inner_log = fast_log2(2 + L);
        R = fast_log2(2 + inner_log);
      }
      if (R < 1)
        R = 1;
      uint64_t L_tail_done = 0;
      atomic_store_release(&state[0].tail_idx, local_write_idx);

      while (L_tail_done < L_tail) {
        uint64_t target =
            (L_tail > 0) ? (L * (L_tail - L_tail_done)) / L_tail : 0;
        uint64_t min_batch = L / R;
        if (min_batch < 1)
          min_batch = 1;
        if (target < min_batch)
          target = min_batch;
        if (target > L_tail - L_tail_done)
          target = L_tail - L_tail_done; // PHYSICS FIX: Prevent UMA ghost batches at EOF

        uint64_t lines_found = 0;
        while (lines_found < target && (lines_found + L_tail_done) < L_tail) {
          if (atomic_load_relaxed(&state[0].emergency_abort)) goto tail_abort;

          char *safe_end = end;
          if (BytesMax > 0) {
            uint64_t max_overhead = (target + 1) * 8;

            if (BytesMax <= max_overhead) {
              uint64_t max_possible_target = (BytesMax > 16) ? (BytesMax - 1) / 8 - 1 : 1;
              target = max_possible_target > 0 ? max_possible_target : 1;
              max_overhead = (target + 1) * 8;
            }

            if (BytesMax <= max_overhead) {
              target = 1;
              // Allow safe_end = end so memchr finds the next delimiter
            } else {
              uint64_t max_payload = BytesMax - max_overhead;
              uint64_t current_payload =
                  (buf_base_offset + (p - buf)) - batch_start;
              if (current_payload >= max_payload)
                safe_end = p;
              else if (max_payload - current_payload < (uint64_t)(end - p)) {
                safe_end = p + (max_payload - current_payload);
              }
            }
          }

          if (p >= safe_end) {
            if (p >= end) {
              uint64_t current_p_offset = buf_base_offset + (uint64_t)(p - buf);
              ssize_t n;
              do {
                n = pread(fd_or_memfd, buf, chunk_sz, (off_t)current_p_offset);
              } while (n < 0 && errno == EINTR);
              if (n > 0) {
                buf_base_offset = current_p_offset;
                p = buf;
                end = buf + n;
                continue; // Re-evaluate safe_end with the new buffer
              } else
                break;
            } else {
              // We reached safe_end before end of buffer. Force early flush.
              break;
            }
          }

          char *nl = memchr(p, delim, safe_end - p);
          if (nl) {
            lines_found++;
            p = nl + 1;
          } else {
            if (safe_end < end) {
              // We hit safe_end. Force early flush.
              break;
            }
            uint64_t current_p_offset = buf_base_offset + (uint64_t)(end - buf);
            ssize_t n;
            do {
              n = pread(fd_or_memfd, buf, chunk_sz, (off_t)current_p_offset);
            } while (n < 0 && errno == EINTR);
            if (n > 0) {
              buf_base_offset = current_p_offset;
              p = buf;
              end = buf + n;
            } else {
              p = end;
              break;
            }
          }
        }
        if (lines_found < target && (lines_found + L_tail_done) < L_tail) {
          if (p >= end) {
            uint64_t remainder = L_tail - L_tail_done - lines_found;
            lines_found += remainder;
          }
        }
        if (lines_found > 0) {
          uint64_t current_p_offset = buf_base_offset + (uint64_t)(p - buf);
          bool _skipped = false;
          UNIFIED_SCANNER_FLUSH(lines_found, false, 0, 0, current_p_offset, _skipped);
          batch_start = current_p_offset;
          L_tail_done += lines_found;
        } else
          break;
      }
    }

tail_abort:
    uint64_t final_sentinel = buf_base_offset + (uint64_t)(p - buf);
    local_state->offset_ring[local_scan_idx & RING_MASK] =
        (uint64_t)final_sentinel;
    local_state->end_ring[local_scan_idx & RING_MASK] =
        (uint64_t)final_sentinel;
    local_state->lines_ring[local_scan_idx & RING_MASK] = 0;
    local_scan_idx++;

    atomic_store_release(&local_state->write_idx, local_scan_idx);
    atomic_store_release(&local_state->scanner_finished, 1);

    // RULE: Blast wakeups universally to prevent lost wakeups at EOF
    uint64_t blast = 999999;
    sys_write(evfd_eof_arr[0], &blast, 8);

    if (fd_spawn >= 0) { /* Sentinel write removed */ }
  }

  munmap(buf, chunk_sz);
  return EXECUTION_SUCCESS;
}

// ==============================================================================
// 6. SCANNER WRAPPER ENTRY POINTS
// ==============================================================================

static int ring_scanner_main(int argc, char **argv) {
  if (argc < 2)
    return EXECUTION_FAILURE;
  int fd = atoi(argv[1]);
  int fd_spawn = (argc >= 3) ? atoi(argv[2]) : -1;
  // Call Unified Loop with is_numa = false
  return core_scanner_loop(fd, 0, fd_spawn, 1, false);
}

static int ring_numa_scanner_main(int argc, char **argv) {
  if (argc < 5)
    return EXECUTION_FAILURE;
  int memfd = atoi(argv[1]);
  int my_node_id = atoi(argv[2]);
  int fd_spawn = atoi(argv[3]);
  int num_nodes = atoi(argv[4]);
  // Call Unified Loop with is_numa = true
  return core_scanner_loop(memfd, my_node_id, fd_spawn, num_nodes, true);
}

// ==============================================================================
// 7. CONSUMERS (Claim, Ack, Order)
// ==============================================================================

// ------------------------------------------------------------------
// do_lockfree_claim: Pure side-effect-free batch claim helper.
// Populates `out` with batch metadata without touching any Bash
// variables. ring_claim_main is the only caller and handles all
// variable binding after the fact.
//
// Returns:
//   0               = success, `out` is populated
//   1               = no data available (non-blocking mode only)
//   2               = EOF — all data consumed, terminate worker
//   EXECUTION_FAILURE = emergency abort or fatal error
//
// Precondition: my_numa_node must be initialized by the caller.
// ------------------------------------------------------------------
static int do_lockfree_claim(struct WorkerBatchState *out, bool blocking) {
  if (!state || !g_state) return EXECUTION_FAILURE;
  if (atomic_load_relaxed(&state[0].emergency_abort))
    return EXECUTION_FAILURE;

  struct SharedState *local_state = &state[my_numa_node];

  uint64_t my_read_idx;
  uint32_t current_kills = 0;
  int spin = 0;

dlc_restart_loop:

  // Re-arm tl_drain_escrow if ring_escrow_put_main has deposited since we
  // last drained.  Costs one relaxed load (≤1 cycle, stays in local cache).
  // PHYSICS FIX: Test-and-Test-and-Set prevents RMW cache-line ping-pong.
  if (__builtin_expect(__atomic_load_n(&local_state->escrow_pending, __ATOMIC_ACQUIRE), 0)) {
    if (__atomic_exchange_n(&local_state->escrow_pending, 0, __ATOMIC_ACQ_REL))
        tl_drain_escrow = true;
}

  // Escrow continuous drain: vacuums the pipe completely before touching the
  // lock-free ring. tl_drain_escrow stays true as long as packets keep
  // arriving; only snaps false on EAGAIN (pipe empty). This enforces the
  // Priority Inversion invariant more aggressively than the old one-shot flag.
  if (tl_drain_escrow && fd_escrow_r && fd_escrow_r[my_numa_node] >= 0) {
    struct EscrowPacket ep;
    ssize_t er;
    do {
      er = read(fd_escrow_r[my_numa_node], &ep, sizeof(ep));
    } while (er < 0 && errno == EINTR);
    if (er == sizeof(ep)) {
      /* W-REL6-4.6: anti-recycle -- reject idx outside the live
       * window (stale/duplicate packet); fall through to the normal
       * claim loop below instead of executing it twice. */
      uint64_t _w = atomic_load_acquire(&local_state->write_idx);
      uint64_t _r = atomic_load_relaxed(&local_state->read_idx);
      if (!escrow_idx_live(ep.idx, _w, _r)) {
        fprintf(stderr,
                "forkrun [WARN]: stale escrow packet (idx=%llu, "
                "write=%llu, read=%llu) rejected\n",
                (unsigned long long)ep.idx,
                (unsigned long long)_w, (unsigned long long)_r);
      } else {
        my_read_idx   = ep.idx;
        current_kills = ep.num_kills;
        // Do NOT clear tl_drain_escrow here — keep draining until pipe is empty.
        goto dlc_evaluate_claim;
      }
    } else if (er < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      // Pipe fully drained. Snap back to zero-overhead fast path.
      tl_drain_escrow = false;
    } else if (er > 0) {
      fprintf(stderr, "forkrun [FATAL]: Escrow pipe framing corrupted (read %zd bytes, expected %zu)\n", er, sizeof(ep));
      pull_fire_alarm();
      return EXECUTION_FAILURE;
    }
  }

  while (1) {
    // 1. Ring check (Local Work)
    uint64_t w_snap = atomic_load_acquire(&local_state->write_idx);
    uint64_t r_curr = atomic_load_relaxed(&local_state->read_idx);

    if (r_curr < w_snap) {
      // v3.3: THE FAST PATH — always claim exactly 1 slot.
      // Pre-flight popcount ensures L is already optimal when the first worker
      // arrives, so no geometric ramp-up is needed here. Zero state machine,
      // zero TLS cursor, zero speculative splitting.
      my_read_idx = __atomic_fetch_add(&local_state->read_idx, 1,
                                       __ATOMIC_SEQ_CST);
      break;
    }

    // 2. Escrow check (Non-Local Work)
    if (fd_escrow_r && fd_escrow_r[my_numa_node] >= 0) {
      struct EscrowPacket ep;
      ssize_t er;
      do {
        er = read(fd_escrow_r[my_numa_node], &ep, sizeof(ep));
      } while (er < 0 && errno == EINTR);
      if (er == sizeof(ep)) {
        /* W-REL6-4.6: anti-recycle -- same live-window rule as the
         * fast path above; a rejected packet continues the loop
         * (normal claim / next packet / EOF) instead of breaking
         * with a recycled idx. */
        if (!escrow_idx_live(ep.idx, w_snap, r_curr)) {
          fprintf(stderr,
                  "forkrun [WARN]: stale escrow packet (idx=%llu, "
                  "write=%llu, read=%llu) rejected\n",
                  (unsigned long long)ep.idx,
                  (unsigned long long)w_snap,
                  (unsigned long long)r_curr);
          continue;
        }
        my_read_idx   = ep.idx;
        current_kills = ep.num_kills;
        break;
      } else if (er > 0) {
        fprintf(stderr, "forkrun [FATAL]: Escrow pipe framing corrupted (read %zd bytes, expected %zu)\n", er, sizeof(ep));
        pull_fire_alarm();
        return EXECUTION_FAILURE;
      }
    }

    // 3. Scanner finished check (The 3 Sequential Conditions for EOF)
    if (atomic_load_acquire(&local_state->scanner_finished)) {
      if (atomic_load_acquire(&local_state->read_idx) <
          atomic_load_acquire(&local_state->write_idx)) {
        continue;
      }
      if (fd_escrow_r && fd_escrow_r[my_numa_node] >= 0) {
        struct pollfd pfd = {.fd = fd_escrow_r[my_numa_node], .events = POLLIN};
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
          continue;
        }
      }
      // All 3 physical conditions met in order. Consensus achieved. Terminate.
      return 2;
    }

    // Non-blocking mode: return immediately if no data is available now.
    if (!blocking) return 1;

    // 4. Spin
    if (spin < 100) {
      cpu_relax();
      spin++;
      continue;
    }

    // 5. Poll (3-way simultaneous: local data evfd, escrow pipe, EOF evfd)
    __atomic_fetch_add(&local_state->active_waiters, 1, __ATOMIC_SEQ_CST);
    is_waiting_on_ring = true;

    struct pollfd pfds[3] = {
        {.fd = evfd_data_arr[my_numa_node], .events = POLLIN},
        {.fd = (fd_escrow_r && fd_escrow_r[my_numa_node] >= 0) ? fd_escrow_r[my_numa_node] : -1, .events = POLLIN},
        {.fd = evfd_eof_arr[my_numa_node], .events = POLLIN}
    };

    while (1) {
      if (atomic_load_acquire(&local_state->write_idx) >
          atomic_load_relaxed(&local_state->read_idx))
        break;

      if (atomic_load_acquire(&local_state->scanner_finished))
        break;

      /* W-REL6-4.1: bounded (ARCHITECTURE.md CROSS-PROCESS WAIT
       * ESCAPE) -- write_idx, scanner_finished and abort are
       * re-checked every round above. */
      poll(pfds, 3, 100);

      if (atomic_load_relaxed(&state[0].emergency_abort)) {
        cleanup_waiter_state();
        return EXECUTION_FAILURE;
      }

      bool data_fired   = (pfds[0].revents & POLLIN) != 0;
      bool escrow_fired = (pfds[1].fd >= 0 && (pfds[1].revents & POLLIN) != 0);
      bool eof_fired    = (pfds[2].revents & POLLIN) != 0;

      // Strict priority: data > escrow > EOF
      if (data_fired) {
        uint64_t v;
        sys_read(pfds[0].fd, &v, 8);
        continue;
      } else if (escrow_fired) {
        break; // outer loop section 2 will read the packet
      } else if (eof_fired && !data_fired && !escrow_fired) {
        break; // outer loop section 3 will confirm EOF
      }
    }

    cleanup_waiter_state();
    spin = 0;
  }

dlc_evaluate_claim:
  {
    uint64_t w_curr = atomic_load_acquire(&local_state->write_idx);
    if (my_read_idx >= w_curr) {
      // Overshot: the ring advanced past us (scanner hasn't filled this slot yet,
      // or we raced with EOF). Wait for the slot to be committed.
      if (atomic_load_acquire(&local_state->scanner_finished)) {
        // Scanner done and we overshot → nothing left for us.
        spin = 0;
        goto dlc_restart_loop;
      }
      // Scanner still running — wait for write_idx to cover our slot.
      __atomic_fetch_add(&local_state->active_waiters, 1, __ATOMIC_SEQ_CST);
      is_waiting_on_ring = true;
      while (1) {
        w_curr = atomic_load_acquire(&local_state->write_idx);
        if (w_curr > my_read_idx)
          break; // slot is ready
        if (atomic_load_acquire(&local_state->scanner_finished)) {
          w_curr = atomic_load_acquire(&local_state->write_idx);
          break;
        }
        struct pollfd pfds[2] = {
            {.fd = evfd_data_arr[my_numa_node],  .events = POLLIN},
            {.fd = evfd_eof_arr[my_numa_node],   .events = POLLIN}};
        /* W-REL6-4.1: bounded (ARCHITECTURE.md CROSS-PROCESS WAIT
         * ESCAPE) -- write_idx, scanner_finished and abort are
         * re-checked every round. */
        poll(pfds, 2, 100);
        if (atomic_load_relaxed(&state[0].emergency_abort)) {
          cleanup_waiter_state();
          return EXECUTION_FAILURE;
        }
        if (pfds[0].revents & POLLIN) {
          uint64_t v;
          sys_read(evfd_data_arr[my_numa_node], &v, 8);
        }
      }
      cleanup_waiter_state();
      if (my_read_idx >= w_curr) {
        // Still overshot after waiting — EOF consumed us
        spin = 0;
        goto dlc_restart_loop;
      }
    }
  }

  // Populate output struct
  uint64_t start = local_state->offset_ring[my_read_idx & RING_MASK];
  uint64_t end   = local_state->end_ring[my_read_idx & RING_MASK];

  __atomic_fetch_add(&local_state->total_lines_consumed, 1, __ATOMIC_SEQ_CST);

  out->batch_idx = my_read_idx;
  out->slots     = 1;
  out->lines     = local_state->lines_ring[my_read_idx & RING_MASK];
  out->num_kills = current_kills;
  out->poisoned  = 0; /* decided by the caller (needs the retry limit) */
  out->offset    = start;
  out->length    = end - start;

  if (local_state->numa_enabled) {
    out->major = local_state->major_ring[my_read_idx & RING_MASK];
    out->minor = local_state->minor_ring[my_read_idx & RING_MASK];
  } else {
    /* D2-fix: UMA mode — major is always 0; minor is the global slot index
       (stamped by UNIFIED_SCANNER_FLUSH), making v2's packed
       numa_batch_id globally unique per batch as the ABI documents. */
    out->major = 0;
    out->minor = local_state->minor_ring[my_read_idx & RING_MASK];
  }

  return 0;
}

// Workers Claiming Data (Water Wheels):
// The fast path is a single lock-free `atomic_fetch_add` to claim exactly 1
// slot (1 batch) of records. There are NO CAS retry loops on the fast path. If
// a worker process fails mid-execution, its active transaction is rolled back
// and re-deposited into an escrow pipe for other idle workers to steal. Escrow
// is an optimistic transaction recovery queue; forward progress is guaranteed
// by strictly monotonic indices.
//
// This function is now a thin wrapper: do_lockfree_claim handles all ring
// physics, and this function handles NUMA init, the SIGPIPE shield, and all
// Bash variable bindings.
/* W-PY29: Initialize output cursor at worker startup.
 * Called ONCE per worker (fresh or respawned) via ring_ack_init /
 * fr_py_ack_init (both already lseek). This is the ONLY place lseek
 * is called for the output cursor — per-batch publication reads the
 * cached value (syscall-free). fd < 0 or lseek failure (pipe) leaves
 * the cursor at 0; recovery's S_ISREG guard (not the cursor) is what
 * excludes pipes from truncation. */
static inline int worker_txn_init_output_cursor(int fd) {
    if (fd < 0) {
        worker_output_end = 0;
        return 0;
    }
    {
        off_t pos = lseek(fd, 0, SEEK_CUR);
        if (pos == (off_t)-1) {
            worker_output_end = 0;
            return -1;
        }
        worker_output_end = pos;
    }
    return 0;
}

/* W-PY29: IDLE → CLAIMING (before do_lockfree_claim).
 *
 * Marks the claim-without-publish window: a death here leaves a
 * ticket nobody can attribute, so recovery aborts/resumes rather
 * than guessing. Cost: 1 release store. */
static inline void worker_txn_begin_claim(int wid) {
    if (!g_state || wid < 0 || wid >= MAX_TXN_WORKERS) return;
    __atomic_store_n(&g_state->worker_txn[wid].state, TXN_CLAIMING,
                     __ATOMIC_RELEASE);
}

/* W-PY29: Publish transaction record — called at claim time.
 *
 * Writes the batch identity fields (relaxed) then state=TXN_CLAIMED
 * (release, written LAST so the parent's acquire read sees every
 * field). Cost: a few relaxed stores + 1 release store (~1ns
 * non-contended; the record is the worker's private cache line).
 *
 * output_start snapshots the TLS worker_output_end cursor (the
 * pre-batch end position — the file offset only moves forward on
 * append-only worker fds, so the cursor at claim time is exactly
 * where a rollback must cut). NO lseek here (W-PY29 invariant 10):
 * the cursor was initialized once at worker startup and advanced
 * after every complete emit. NOTE 0 is a LEGITIMATE position
 * (first batch on a fresh memfd rolls back to 0) — recovery's
 * S_ISREG/size guards (not the value) decide truncatability. */
static inline void worker_txn_publish(int wid,
                                      const struct WorkerBatchState *batch) {
    struct WorkerTxn *txn;

    if (!g_state || !batch || wid < 0 || wid >= MAX_TXN_WORKERS) return;
    txn = &g_state->worker_txn[wid];

    /* Fields first (relaxed — ordered by the release below). */
    txn->batch_idx = batch->batch_idx;
    txn->num_kills = batch->num_kills;
    txn->slots = batch->slots;
    txn->incarnation = (uint32_t)g_fr_config.ring_wincarn;
    txn->node = (uint32_t)(my_numa_node >= 0 ? my_numa_node : 0);
    txn->major = batch->major;
    txn->minor = batch->minor;
    txn->output_start = (uint64_t)worker_output_end;

    /* Publish LAST (release — makes all fields visible to the parent). */
    __atomic_store_n(&txn->state, TXN_CLAIMED, __ATOMIC_RELEASE);
}

/* W-PY29: CLAIMING → IDLE (claim failed — EOF, abort, no batch).
 * The only legal backward edge: no batch was acquired, so there is
 * nothing to recover. Cost: 1 release store. */
static inline void worker_txn_abort_claim(int wid) {
    if (!g_state || wid < 0 || wid >= MAX_TXN_WORKERS) return;
    __atomic_store_n(&g_state->worker_txn[wid].state, TXN_IDLE,
                     __ATOMIC_RELEASE);
}

/* W-PY29: CLAIMED → COMMITTING (before fallow/order writes).
 *
 * Marks the ack-complete/clear-store window: the order packet may
 * already be downstream while the clear store hasn't landed, so a
 * death here is ambiguous → recovery aborts/resumes (conservative,
 * never double-emits by re-executing a possibly-committed batch).
 *
 * Defensive invariant check — NOT a CAS, just a guard: catches
 * accidental future acks with no active transaction (double ack,
 * ack without claim) by refusing to move a non-CLAIMED record. */
static inline void worker_txn_begin_commit(int wid) {
    uint32_t cur;

    if (!g_state || wid < 0 || wid >= MAX_TXN_WORKERS) return;
    cur = __atomic_load_n(&g_state->worker_txn[wid].state,
                          __ATOMIC_RELAXED);
    if (cur != TXN_CLAIMED) return; /* No active transaction — hold. */
    __atomic_store_n(&g_state->worker_txn[wid].state, TXN_COMMITTING,
                     __ATOMIC_RELEASE);
}

/* W-PY29: COMMITTING → IDLE (after successful ack).
 *
 * Runs after every ack side effect (fallow/order packets) is on its
 * pipe, so a parent that observes TXN_IDLE knows the batch fully
 * committed. Cost: 1 release store. */
static inline void worker_txn_clear(int wid) {
    if (!g_state || wid < 0 || wid >= MAX_TXN_WORKERS) return;
    __atomic_store_n(&g_state->worker_txn[wid].state, TXN_IDLE,
                     __ATOMIC_RELEASE);
}

/* W-PY29: Advance the output cursor after a COMPLETE emit.
 *
 * bytes_written is the TOTAL emit size (framing + payload). Call
 * only after the complete record is durable — never during partial
 * emission (a mid-emit death must still roll back to the pre-batch
 * frontier). Cost: one TLS add. */
static inline void worker_txn_advance_output(int wid,
                                             uint64_t bytes_written) {
    (void)wid; /* Cursor is worker-local TLS; wid documents ownership. */
    worker_output_end += (off_t)bytes_written;
}

/* W-PY30: Final-attempt coredump policy.
 *
 * Coredumps are OFF by default on all workers (soft RLIMIT_CORE 0,
 * set at worker startup). They are enabled for exactly one batch
 * execution: the final allowed attempt of an escrowed batch — the
 * attempt whose failure poisons the batch. Forensics are therefore
 * captured exactly once per ultimately-poisoned batch that dies, and
 * never for any batch the auto-retry saves.
 *
 * Engine mapping of the retry counter: the escrow deposit already
 * incremented num_kills (deposit passes kills+1), so on an escrow
 * read with num_kills=k, this attempt's failure deposits k+1 and the
 * next read poisons iff k+1 >= limit. The final attempt is the
 * running attempt with k+1 == limit (k < limit, else it would have
 * been poison-skipped without running). limit<0 (infinite retries)
 * has no final attempt — never armed.
 *
 * Lifecycle: armed at claim (both claim wrappers, only when the
 * batch will actually run); disarmed at ack entry and at worker-side
 * escrow deposit (soft-fail continuation). A death during the armed
 * window dumps via normal OS crash handling; success/skip paths
 * disarm, so the enabled limit never leaks into later batches.
 * Only plain setrlimit on self — no new state, no IPC. Fresh and
 * poison-skip claims cost one branch (no syscall); only the final
 * attempt pays two syscalls (get+setrlimit) per claim. */
static __thread int txn_coredump_armed = 0;

/* Per-worker coredump defaults. Call ONCE at worker startup (fresh
 * or respawned), from both worker inits (ring_worker inc,
 * fr_py_worker_init — every worker path funnels through one).
 * Preserves the inherited HARD limit (raising hard needs privilege;
 * inherited hard is typically INFINITY — it is kept, never lowered,
 * so the arm below can always raise soft back up to it) and forces
 * soft to 0. Also pins coredump_filter to anon-private + ELF
 * headers + hugetlb-private (0x31): drops file-backed and
 * anon-shared arenas — the multi-GB ingress memfds — so a dump
 * that does fire stays small and fast. Best-effort throughout;
 * never fails startup. */
static inline void worker_coredump_startup(void) {
    struct rlimit rl;
    FILE *f;

    if (getrlimit(RLIMIT_CORE, &rl) == 0) {
        rl.rlim_cur = 0;
        setrlimit(RLIMIT_CORE, &rl);
    }
    txn_coredump_armed = 0;
    f = fopen("/proc/self/coredump_filter", "w");
    if (f) {
        /* NOTE: decimal on write, hex on read — 49 == 0x31. */
        fputs("49", f);
        fclose(f);
    }
}

/* Arm coredumps iff this claim is the final allowed attempt.
 * num_kills/poisoned come from the just-completed claim decision;
 * retry_limit is the worker-local config. */
static inline void worker_coredump_arm_if_final(uint32_t num_kills,
                                                uint32_t poisoned,
                                                int retry_limit) {
    struct rlimit rl;
    uint32_t threshold;

    if (poisoned || num_kills == 0 || retry_limit < 0) return;
    threshold = (retry_limit > 0) ? (uint32_t)retry_limit : 1;
    if (num_kills + 1 < threshold) return; /* not the final attempt */
    /* Final attempt: its failure poisons. Raise soft to hard —
     * always permitted (never exceeds the preserved hard limit). */
    if (getrlimit(RLIMIT_CORE, &rl) != 0) return;
    rl.rlim_cur = rl.rlim_max;
    if (setrlimit(RLIMIT_CORE, &rl) != 0) return;
    txn_coredump_armed = 1;
}

/* Disarm coredumps (batch execution over). No-op unless armed, so
 * the common path costs one TLS branch and no syscall. */
static inline void worker_coredump_disarm(void) {
    struct rlimit rl;

    if (!txn_coredump_armed) return;
    txn_coredump_armed = 0;
    if (getrlimit(RLIMIT_CORE, &rl) != 0) return;
    rl.rlim_cur = 0;
    setrlimit(RLIMIT_CORE, &rl);
}

static int ring_claim_main(int argc, char **argv) {
  if (!state || !g_state) return EXECUTION_FAILURE;
  const char *v_target = "REPLY";

  if (argc >= 2) {
    v_target = argv[1];
  }

  if (my_numa_node == -1) {
    /* W-STAGE1: node identity comes from the worker-local config filled at
     * ring_worker inc (lazy backstop here covers hand-rolled callers that
     * claim without inc; the JIT always incs first). Unset (-1) keeps the
     * historical auto-detect fallback. */
    if (!g_fr_config_filled)
        fr_config_fill_from_env();
    if (g_fr_config.ring_node_id >= 0) {
        my_numa_node = g_fr_config.ring_node_id;
    } else {
      int phys = auto_detect_numa_node();
      my_numa_node = 0;
      bool found = false;
      if (g_logical_to_phys_map) {
        for (uint32_t i = 0; i < global_num_nodes; i++) {
          if (g_logical_to_phys_map[i] == (uint32_t)phys) {
            my_numa_node = i;
            found = true;
            break;
          }
        }
      }
      if (!found && g_debug && global_num_nodes > 1) {
        fprintf(stderr,
                "forkrun[DEBUG] Worker on unmapped physical node %d, "
                "defaulting to logical 0\n",
                phys);
      }
    }
    if (my_numa_node >= (int)global_num_nodes)
      my_numa_node = 0;
  }

  // --- UNIVERSAL SIGPIPE / TEARDOWN SHIELD ---
  if (state) {
      // 1. Did someone else pull the fire alarm? (e.g., ring_order, or Fallow dying)
      if (atomic_load_relaxed(&state[0].emergency_abort)) {
          return EXECUTION_FAILURE;
      }

      // 2. Sentry duty: Check if stdout is broken (Crucial for -u realtime mode)
      // We only poll every 64 claims to ensure absolute zero overhead on the fast path.
      static __thread int claim_calls = 0;
      if ((claim_calls++ & 63) == 0) {
          struct pollfd pfd_stdout = {.fd = 1, .events = POLLOUT};
          if (poll(&pfd_stdout, 1, 0) > 0 && (pfd_stdout.revents & (POLLERR | POLLHUP))) {
              // Downstream consumer closed the pipe (e.g. `head -c 100`).
              // This is a clean exit, not an internal fault — reason 1.
              pull_fire_alarm_reason(1);
              return EXECUTION_FAILURE;
          }
      }
  }
  // -------------------------------------------

  struct WorkerBatchState batch;
  /* W-PY29: IDLE → CLAIMING before the ticket is issued (do_lockfree_claim
   * is untouched — the hook only brackets it). */
  worker_txn_begin_claim(g_fr_config.ring_wid);
  int rc = do_lockfree_claim(&batch, true);
  if (rc != 0) {
      /* EOF/abort: no batch acquired — CLAIMING → IDLE (only backward). */
      worker_txn_abort_claim(g_fr_config.ring_wid);
      return rc;
  }

  // --- Publish metadata to TLS globals ---
  worker_last_idx       = batch.batch_idx;
  worker_last_cnt       = batch.slots;
  worker_last_num_kills = batch.num_kills;
  worker_last_major     = batch.major;
  worker_last_minor     = batch.minor;
  tls_batch_lines       = batch.lines;
  tls_batch_offset      = (off_t)batch.offset;

  /* --- W-PY29: CLAIMING → CLAIMED (universal Tier-1/2/3
   * recovery). FIRST thing after the claim lands + TLS publication —
   * every instruction before this publish widens the
   * claim-without-publish race (death in that window reads
   * TXN_CLAIMING → abort/resume). Syscall-free: output_start
   * snapshots the TLS cursor. --- */
  worker_txn_publish(g_fr_config.ring_wid, &batch);

  // --- Bind the byte-length to the target Bash variable ---
  char buf[64];
  u64toa(batch.length, buf);
  bind_var_or_array(v_target, buf, 0);

  // --- Export retry/poison metadata only for recycled (escrow) batches ---
  // For fresh batches (num_kills == 0) these variables retain their previous
  // values; the Bash layer only inspects them after a non-zero retry count.
  if (batch.num_kills > 0) {
    snprintf(buf, sizeof(buf), "%u", batch.num_kills);
    bind_variable("RING_NUM_KILLS", buf, 0);

    u64toa(batch.batch_idx, buf);
    bind_variable("RING_BATCH_IDX", buf, 0);

    /* W-STAGE1: poison threshold from the worker-local config (filled once
     * at ring_worker inc). Previously a per-claim get_string_value; the
     * value is identical — the transport moved, the behavior did not. */
    int limit = g_fr_config.retry_limit;

    // limit < 0  → infinite retries (never poison)
    // limit >= 0 → poison when kill count reaches the limit
    if (limit >= 0 && batch.num_kills >= (uint32_t)limit) {
      batch.poisoned = 1;
      bind_variable("RING_POISONED", "1", 0);

      // CRITICAL FIX: Increment the global counter exactly ONCE upon crossing the threshold
      // If limit=0, it is poisoned on the 1st retry (num_kills=1)
      uint32_t poison_threshold = (limit > 0) ? (uint32_t)limit : 1;
      if (batch.num_kills == poison_threshold && g_state) {
          uint32_t total_poisoned = __atomic_add_fetch(&g_state->poisoned_count, 1, __ATOMIC_RELAXED);
          /* No poisoned-index relay here, deliberately. The relay writes to
           * the stats memfd named by $FRK_POISON_FD, and only the cleanroom
           * launcher ever sets it (forkrun_cleanroom.c); the cleanroom runs
           * fr_py_worker_plugin_loop from the shim, which carries its own
           * call to fr_py_poison_relay. So on this path g_poison_fd is always
           * -1 and the call never fired.
           *
           * It was worse than dead: the definition lives in _shim.c (tools/
           * gen_shim.py parses that file to derive the fr_py_* ABI, so it
           * cannot live here), which left an undefined reference in ring.o.
           * The substrate canary links ring.o + substratestubs.o with
           * -Wl,--no-undefined and no shim, so it stopped linking. Keeping
           * ring.c free of shim symbols is precisely what that canary
           * checks -- do not reintroduce a cross-TU call here. */

          uint32_t h_cnt = state ? state[0].cfg_halt_count : 0;
          uint32_t h_pct = state ? state[0].cfg_halt_pct : 0;

          // 1. Check absolute count
          if (h_cnt > 0 && total_poisoned >= h_cnt) {
              fprintf(stderr, "forkrun [ABORT]: Halt condition met (%u failed batches). Triggering emergency abort.\n", total_poisoned);
              pull_fire_alarm();
          }

          // 2. Check percentage (Requires at least 100 batches processed to prevent premature aborts)
          if (h_pct > 0) {
              uint64_t total_unique_batches = 0;
              for (uint32_t i = 0; i < global_num_nodes; i++) {
                  // read_idx tracks strictly unique batches (not claims including retries)
                  total_unique_batches += atomic_load_relaxed(&state[i].read_idx);
              }
              if (total_unique_batches >= 100) {
                  uint32_t current_pct = ((uint64_t)total_poisoned * 100) / total_unique_batches;
                  if (current_pct >= h_pct) {
                      fprintf(stderr, "forkrun [ABORT]: Halt condition met (%u%% failed batches). Triggering emergency abort.\n", h_pct);
                      pull_fire_alarm();
                  }
              } else {
                  // For the first 100 batches, evaluate percentage as a hard limit
                  if (total_poisoned >= h_pct) {
                      fprintf(stderr, "forkrun [ABORT]: Halt condition met (%u failed batches early in run). Triggering emergency abort.\n", h_pct);
                      pull_fire_alarm();
                  }
              }
          }
      }
    } else {
      bind_variable("RING_POISONED", "0", 0);
    }
  }

  /* W-PY30: arm coredumps iff this is the final allowed attempt (an
   * escrowed batch whose failure poisons). Fresh batches and
   * poison-skips return inside (one branch, no syscall). */
  worker_coredump_arm_if_final(batch.num_kills, batch.poisoned,
                               g_fr_config.retry_limit);

  return 0;
}

// Worker Acknowledgment:
// When a worker finishes processing a batch, it sends an acknowledgment packet
// to the fallow pipe (legacy) or directly updates output tracking. This signal
// is what allows the system to later garbage-collect the processed data.
static int ring_ack_main(int argc, char **argv) {
  if (argc < 2)
    return EXECUTION_FAILURE;
  int fd_fallow = atoi(argv[1]);
  int fd_target = (argc >= 3) ? atoi(argv[2]) : -1;

  if (!state || !g_state) return EXECUTION_FAILURE;
  struct sigaction sa_ign, sa_old;
  sa_ign.sa_handler = SIG_IGN;
  sigemptyset(&sa_ign.sa_mask);
  sa_ign.sa_flags = 0;
  sigaction(SIGPIPE, &sa_ign, &sa_old);

  struct OrderPacket op = {0};

  struct SharedState *local_state =
      (my_numa_node != -1 && my_numa_node < (int)global_num_nodes)
          ? &state[my_numa_node]
          : &state[0];

  uint64_t my_idx;
  if (worker_last_cnt > 0) {
    my_idx = worker_last_idx;
    if (local_state && local_state->numa_enabled) {
      op.major_idx = worker_last_major;
      op.minor_idx = worker_last_minor;
      op.cnt = worker_last_cnt;
    } else {
      op.major_idx = worker_last_idx;
      op.minor_idx = 0;
      op.cnt = worker_last_cnt;
    }
  } else {
    const char *s_slots = get_string_value("RING_BATCH_SLOTS");
    const char *s_batch_idx = get_string_value("RING_BATCH_IDX");
    if (!s_slots || !s_batch_idx) {
      sigaction(SIGPIPE, &sa_old, NULL);
      return EXECUTION_FAILURE;
    }
    op.cnt = (uint32_t)atoi(s_slots);
    if (local_state && local_state->numa_enabled) {
      const char *s_maj = get_string_value("RING_MAJOR");
      const char *s_min = get_string_value("RING_MINOR");
      if (!s_maj || !s_min) {
        sigaction(SIGPIPE, &sa_old, NULL);
        return EXECUTION_FAILURE;
      }
      op.major_idx = (uint64_t)strtoull(s_maj, NULL, 10);
      op.minor_idx = (uint32_t)atoi(s_min);
      my_idx = (uint64_t)atoll(s_batch_idx);
    } else {
      op.major_idx = (uint64_t)strtoull(s_batch_idx, NULL, 10);
      op.minor_idx = 0;
      my_idx = op.major_idx;
    }
  }

  /* W-REL6-4.8: op.cnt == 0 underflow guard (mirrors escrow_put's).
   * Without it (my_idx + 0 - 1) wraps below and the end-start range
   * underflows into a huge fallow length. Zero means nothing in
   * flight: restore SIGPIPE handling and report success. */
  if (op.cnt == 0) {
    sigaction(SIGPIPE, &sa_old, NULL);
    return EXECUTION_SUCCESS;
  }

  /* W-PY30: batch execution is over — disarm a final-attempt
   * coredump before any ack side effect (no-op unless armed: one TLS
   * branch, no syscall on the common path). */
  worker_coredump_disarm();

  /* W-PY29: CLAIMED → COMMITTING before any ack side effect
   * (fallow/order packets) goes out — a death from here to the clear
   * below reads TXN_COMMITTING → abort/resume (never re-execute a
   * possibly-committed batch). Defensive: no-ops when no transaction
   * is active. do_lockfree_claim and the packet logic are untouched. */
  worker_txn_begin_commit(g_fr_config.ring_wid);

  if (fd_fallow > 0) {
    if (local_state && local_state->numa_enabled) {
      uint64_t start =
          local_state->offset_ring[my_idx & RING_MASK];
      uint64_t end = local_state->end_ring[(my_idx + op.cnt - 1) & RING_MASK];
      struct PhysPacket pp = {.off = start, .len = end - start};
      if (robust_pipe_write(fd_fallow, &pp, sizeof(pp)) < 0) {
          pull_fire_alarm_reason(2); // A2: Prevent silent exit-0 truncation
          sigaction(SIGPIPE, &sa_old, NULL);
          return EXECUTION_FAILURE;
      }
    } else {
      struct IndexPacket ip = {.idx = op.major_idx, .cnt = op.cnt};
      if (robust_pipe_write(fd_fallow, &ip, sizeof(ip)) < 0) {
          pull_fire_alarm_reason(2); // A2: Prevent silent exit-0 truncation
          sigaction(SIGPIPE, &sa_old, NULL);
          return EXECUTION_FAILURE;
      }
    }
  }

  uint64_t in_start = local_state->offset_ring[my_idx & RING_MASK];
  uint64_t in_end = local_state->end_ring[(my_idx + op.cnt - 1) & RING_MASK];
  op.in_off = in_start;
  op.in_len = in_end - in_start;

  if (fd_target > 0) {
    if (fd_target != ack_cached_target_fd) {
      ack_cached_target_fd = fd_target;
      /* W-REL5-D (D2): the offset belongs to the previous file. Without
       * this reset, curr - last_ack_offset below can go negative across
       * an fd change and wrap to a ~16-exabyte sendfile length. Paired
       * with ring_ack_init_main adopting the trio on init-sync, so a
       * proper init never trips this (respawn coherence). */
      last_ack_offset = 0;
      struct stat st;
      ack_cached_mode =
          (fstat(fd_target, &st) == 0 && S_ISREG(st.st_mode)) ? 1 : 2;
    }
    if (ack_cached_mode == 1) {
      if (ack_cached_order_pipe < 0) {
        /* W-STAGE1: ordered-mode transport fd from the worker-local config
         * (FD_ORDER_PIPE snapshotted at ring_worker inc). Same -1-means-
         * unset error path as the old first-call env read. */
        if (g_fr_config.fd_order_pipe >= 0)
            ack_cached_order_pipe = g_fr_config.fd_order_pipe;
      }
      if (ack_cached_order_pipe < 0) {
        builtin_error("forkrun: FD_ORDER_PIPE unset during ordered ack");
        pull_fire_alarm_reason(2);
        sigaction(SIGPIPE, &sa_old, NULL);
        return EXECUTION_FAILURE;
      }
      if (ack_cached_order_pipe >= 0) {
        int fd_pipe = ack_cached_order_pipe;
        off_t curr = lseek(fd_target, 0, SEEK_CUR);
        if (curr == (off_t)-1) {
          sigaction(SIGPIPE, &sa_old, NULL);
          return EXECUTION_FAILURE;
        }
        op.fd = fd_target;
        op.off = (uint64_t)last_ack_offset;
        op.len = (uint64_t)(curr - last_ack_offset);
        if (robust_pipe_write(fd_pipe, &op, sizeof(op)) < 0) {
            pull_fire_alarm_reason(2); // A2: Prevent silent exit-0 truncation
            sigaction(SIGPIPE, &sa_old, NULL);
            return EXECUTION_FAILURE;
        }
        last_ack_offset = curr;
        /* W-PY29: the worker exclusively appends, so the post-batch
         * end position is also the next batch's rollback frontier.
         * Zero new syscalls (reuses curr). Covers ALL bash payload
         * output (which bypasses the C emit paths). */
        worker_output_end = curr;
      }
    } else {
      if (robust_pipe_write(fd_target, &op, sizeof(op)) < 0) {
          pull_fire_alarm_reason(2); // A2: Prevent silent exit-0 truncation
          sigaction(SIGPIPE, &sa_old, NULL);
          return EXECUTION_FAILURE;
      }
    }
  }

  worker_last_cnt = 0;

  /* --- W-PY29: COMMITTING → IDLE (pairs with the begin_commit
   * above). Runs after every ack side effect (fallow/order
   * packets) is on its pipe, so TXN_IDLE means fully committed. --- */
  worker_txn_clear(g_fr_config.ring_wid);

  sigaction(SIGPIPE, &sa_old, NULL);
  return EXECUTION_SUCCESS;
}

/* =====================================================================
 * W-PY29: Universal worker recovery (Tier-1/2/3 in one parent-side path).
 *
 * When ANY worker dies for ANY reason (Python exception, graceful
 * exit, SIGSEGV, SIGKILL, OOM), the parent calls this with the dead
 * worker's slot id + generation + output fd + exit code. It reads the
 * dead worker's transaction record (acquire) and performs exactly what
 * the old EXIT trap did worker-side: roll back partial output,
 * increment num_kills, deposit into escrow.
 *
 * Both reactors (bash WORKER_DEATH, Python _classify) call this for
 * EVERY death INCLUDING exit 0 — this function is the sole
 * classification authority.
 *
 * Classification over (WorkerTxn.state, exit_code, batch_is_acked):
 *   IDLE + exit 0                  → 2 NORMAL_EXIT (EOF, free slot)
 *   IDLE + exit != 0 + EOF         → 2 NORMAL_EXIT (teardown err, free)
 *   IDLE + exit != 0 + mid-stream  → 1 NO_BATCH (respawn; nothing lost —
 *                                    no batch was in flight)
 *   CLAIMING + any death           → 4 RACE (claim-without-publish:
 *                                    ticket unattributable → abort/resume)
 *   CLAIMED + slot recycled        → 3 ALREADY_DONE (clear; the ring
 *                                    advanced ≥RING_SIZE past the ticket,
 *                                    so the batch committed long ago —
 *                                    revert/escrow here would destroy or
 *                                    duplicate live output)
 *   CLAIMED + batch ACKed          → 3 ALREADY_DONE (ACK-clear race:
 *                                    ack completed, clear store never
 *                                    landed; clear + respawn/free)
 *   CLAIMED + not ACKed + exit!=0  → 0 RECOVERED (revert + escrow +
 *                                    respawn) — THE ORPHAN
 *   CLAIMED + not ACKed + exit 0   → 5 FATAL (worker bug: correct
 *                                    workers only exit 0 at EOF with
 *                                    TXN_IDLE — defensive abort)
 *   COMMITTING + any death         → 4 RACE (ack side effects in
 *                                    progress: the order packet may be
 *                                    downstream while the clear never
 *                                    landed — re-execution could double-
 *                                    emit, so abort/resume instead)
 *
 * "Batch ACKed" is decided WITHOUT the resume_horizon unit trap: the
 * horizon is in BYTES while tickets are batch indices. The check is
 * two-stage: (1) slot identity — major/minor rings must still name
 * this batch (UMA minor is the global scan index low bits: exact;
 * NUMA major is the monotonic chunk id); (2) only then is the
 * batch's [offset, end) compared against the committed byte
 * frontier. Either stage failing the "acked" proof falls through to
 * the orphan path — EXCEPT a failed stage-(1) (recycled slot), which
 * takes ALREADY_DONE (see above: destructive action on a recycled
 * slot is the catastrophic direction).
 *
 * EOF (for the IDLE+error case) additionally requires !escrow_pending:
 * escrowed retries are work no ticket covers — freeing the last slot
 * with escrow pending would orphan them into a hang.
 *
 * Residuals (documented, not silent): CLAIMING/COMMITTING deaths abort
 * the run by design (conservative over at-least-once). A death in the
 * ~ns ack-complete/clear-store window with an unemitted order packet
 * can double-emit one record downstream ONLY if it were re-executed —
 * COMMITTING routes exactly there to abort instead.
 * ===================================================================== */
static int ring_recover_worker_core(int wid, int incarnation,
                                    int output_fd, int exit_code) {
    struct WorkerTxn *txn;
    struct SharedState *st;
    uint32_t txn_state;
    int node;

    if (!g_state || !state) return 5;
    if (wid < 0 || wid >= MAX_TXN_WORKERS) return 5;
    txn = &g_state->worker_txn[wid];

    /* Read state (acquire — pairs with the worker's release publish). */
    txn_state = __atomic_load_n(&txn->state, __ATOMIC_ACQUIRE);

    /* ─── Case 1: IDLE (nothing in flight) ─────────────────────── */
    if (txn_state == TXN_IDLE) {
        uint64_t r_idx, w_idx;
        int scanner_done, escrow_holds;

        if (exit_code == 0)
            return 2;  /* NORMAL_EXIT — free slot, don't respawn. */
        /* Error between batches: respawn unless the run is drained.
         * Node from the txn record (the dead worker's node, NOT the
         * parent's my_numa_node); unclamped garbage can only come
         * from a never-published record, which reads node 0 — the
         * UMA truth. */
        node = (txn->node < (uint32_t)global_num_nodes)
                   ? (int)txn->node : 0;
        st = &state[node];
        scanner_done =
            atomic_load_relaxed(&st->scanner_finished) ? 1 : 0;
        r_idx = atomic_load_relaxed(&st->read_idx);
        w_idx = atomic_load_relaxed(&st->write_idx);
        escrow_holds =
            atomic_load_relaxed(&st->escrow_pending) ? 1 : 0;
        if (scanner_done && r_idx >= w_idx && !escrow_holds)
            return 2;  /* NORMAL_EXIT — EOF teardown error, free. */
        return 1;  /* NO_BATCH — mid-stream, respawn. */
    }

    /* ─── Case 2: CLAIMING ─────────────────────────────────── */
    if (txn_state == TXN_CLAIMING) {
        /* Claim-without-publish race: the ticket may or may not have
         * been issued, and no identity is published anywhere. Any
         * re-execution could duplicate; any no-op could lose. The
         * conservative direction is abort/resume (checkpoint from the
         * orderer ledger, which only contains committed work). */
        return 4;
    }

    /* ─── Case 3: COMMITTING ───────────────────────────────── */
    if (txn_state == TXN_COMMITTING) {
        /* Ack side effects were in flight: fallow/order packets may
         * already be downstream while the clear store never landed.
         * Re-execution could double-emit one record; the conservative
         * direction is abort/resume. */
        return 4;
    }

    /* ─── Case 4: CLAIMED ──────────────────────────────────────── */
    if (txn_state != TXN_CLAIMED) {
        /* Torn state value (single-bit flip class) — fail closed. */
        return 5;
    }

    /* Stale record from a previous generation (same slot, older
     * incarnation): the current generation published nothing, so
     * there is nothing to recover — clear and classify by exit. */
    if (txn->incarnation != (uint32_t)incarnation) {
        __atomic_store_n(&txn->state, TXN_IDLE, __ATOMIC_RELEASE);
        return (exit_code == 0) ? 2 : 1;
    }

    node = (txn->node < (uint32_t)global_num_nodes)
               ? (int)txn->node : 0;
    st = &state[node];

    /* Stage 1 — slot identity: the ring slot must still name this
     * batch. A recycled slot means ≥RING_SIZE tickets have passed
     * under this one, so the batch is overwhelmingly likely
     * committed long ago (an unacked batch pins the fallow/publish
     * window against such advance). Revert/escrow on a recycled
     * slot would destroy or duplicate LIVE output — the catastrophic
     * direction — so clear and stand down instead. Residual: a truly
     * unacked batch under a recycled slot would be lost here; that
     * shape needs ≥1M tickets of advance past a dead worker and has
     * no attribution anywhere (same class as the claim-without-
     * publish race documented above). */
    {
        uint64_t slot = txn->batch_idx & RING_MASK;
        /* W-REL6-4.5: acquire (was plain/relaxed) on the slot-freeing
         * decision -- a stale slot read here stands down recovery on
         * live output (loss) or orphans a committed batch (dupe).
         * Load-side only (enumerated site; publisher stores
         * untouched per R6.1). */
        uint64_t cur_major =
            __atomic_load_n(&st->major_ring[slot], __ATOMIC_ACQUIRE);
        uint32_t cur_minor =
            __atomic_load_n(&st->minor_ring[slot], __ATOMIC_ACQUIRE);
        if (cur_major != txn->major || cur_minor != txn->minor) {
            __atomic_store_n(&txn->state, TXN_IDLE, __ATOMIC_RELEASE);
            return 3;  /* ALREADY_DONE (recycled) */
        }
    }

    /* Stage 2 — committed frontier: the batch's [offset, end) fully
     * below the committed byte horizon means it was ACKed (ACK-clear
     * race: ack completed, clear store never landed). In unordered
     * mode the horizon stays 0, so this stage never fires there —
     * correct, because without an orderer ledger every CLAIMED death
     * is genuinely an orphan. */
    {
        uint64_t slot = txn->batch_idx & RING_MASK;
        uint64_t batch_end = st->end_ring[slot];
        uint64_t committed_bytes =
            __atomic_load_n(&g_state->resume_horizon, __ATOMIC_RELAXED);
        if (batch_end > 0 && batch_end <= committed_bytes) {
            __atomic_store_n(&txn->state, TXN_IDLE, __ATOMIC_RELEASE);
            return 3;  /* ALREADY_DONE (ACK-clear race) */
        }
    }

    /* ─── Case 2b: THE ORPHAN (CLAIMED, intact slot, not ACKed) ── */
    if (exit_code == 0)
        return 5;  /* FATAL: exit-0 with uncommitted batch is a bug. */

    /* 1. Roll back partial output. Guards (all load-bearing):
     *    - UINT64_MAX: "no rollback possible" (no fd at publish, or
     *      lseek failed on a pipe). NOTE 0 is legitimate (first
     *      batch on a fresh file rolls back to 0).
     *    - S_ISREG: pipes cannot be truncated (at-least-once there).
     *    - size >= output_start: never grow a file by truncating. */
    if (output_fd >= 0 && txn->output_start != (uint64_t)UINT64_MAX) {
        struct stat _st;
        if (fstat(output_fd, &_st) == 0 && S_ISREG(_st.st_mode) &&
            (uint64_t)_st.st_size >= txn->output_start) {
            (void)ftruncate(output_fd, (off_t)txn->output_start);
            /* Best-effort offset sync (mirrors ring_revert_output):
             * failure here is non-fatal (appends re-seek to END). */
            (void)lseek(output_fd, (off_t)txn->output_start, SEEK_SET);
        }
    }

    /* 2. Deposit into escrow with num_kills + 1 (poison doctrine:
     *    the next claim observes kills+1 and skips at the limit —
     *    exactly the old EXIT-trap RING_NUM_KILLS++ convention).
     *    Routed to the WORKER's node (NUMA locality survives death). */
    {
        struct EscrowPacket ep;
        int escrow_node = (txn->node < (uint32_t)global_num_nodes)
                              ? (int)txn->node : 0;

        ep.idx = txn->batch_idx;
        ep.cnt = (txn->slots > 0) ? txn->slots : 1;
        ep.num_kills = txn->num_kills + 1;
        ep._pad = 0;

        if (fd_escrow_w && fd_escrow_w[escrow_node] >= 0) {
            if (robust_pipe_write(fd_escrow_w[escrow_node], &ep,
                                  sizeof(ep)) == (ssize_t)sizeof(ep)) {
                __atomic_store_n(&state[escrow_node].escrow_pending, 1,
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&txn->state, TXN_IDLE,
                                 __ATOMIC_RELEASE);
                return 0;  /* RECOVERED */
            }
        }
    }

    return 5;  /* FATAL — escrow write failed. */
}

/* Bash loadable (argv interface — thin wrapper over the core). */
static int ring_recover_worker_main(int argc, char **argv) {
    int wid, incarnation, output_fd, exit_code;

    if (argc < 3) return EXECUTION_FAILURE;
    wid = atoi(argv[1]);
    incarnation = atoi(argv[2]);
    output_fd = (argc >= 4) ? atoi(argv[3]) : -1;
    exit_code = (argc >= 5) ? atoi(argv[4]) : -1;
    return ring_recover_worker_core(wid, incarnation, output_fd,
                                    exit_code);
}

// --- MIN-HEAP ORDERING ---
// Min-Heap logic for Output Ordering:
// Workers finish out of order depending on the data size and OS scheduling.
// To guarantee strict output ordering, packets are inserted into a min-heap
// keyed by their logical sequence number. The orderer thread continuously pops
// the heap as the next expected sequence number arrives.
struct HeapNode {
  uint64_t key;
  struct OrderPacket pkt;
};

static void heap_push(struct HeapNode **heap_ptr, int *sz, int *cap,
                      uint64_t key, struct OrderPacket pkt) {
  if (*sz >= *cap) {
    /* W-REL5-D (D7): size_t doubling with overflow guard. `int`
     * new_cap = *cap * 2 is UB past 2^30 and a wrapped negative cap
     * reallocs small (heap overflow). The ceiling keeps new_cap *
     * sizeof bounded; breach pulls the alarm like the OOM path. */
    size_t new_cap = (size_t)(*cap) * 2;
    if (new_cap < 64) new_cap = 64;
    if (new_cap > (size_t)INT_MAX / sizeof(struct HeapNode)) { pull_fire_alarm(); return; }
    void *new_ptr = realloc(*heap_ptr, new_cap * sizeof(struct HeapNode));
    if (!new_ptr) { pull_fire_alarm(); return; } // Drop on OOM to prevent segfault
    *cap = (int)new_cap;
    *heap_ptr = new_ptr;
  }
  struct HeapNode *heap = *heap_ptr;
  int i = (*sz)++;
  while (i > 0) {
    int p = (i - 1) / 2;
    if (heap[p].key <= key)
      break;
    heap[i] = heap[p];
    i = p;
  }
  heap[i].key = key;
  heap[i].pkt = pkt;
}

static void heap_pop(struct HeapNode *heap, int *sz, struct HeapNode *out) {
  *out = heap[0];
  struct HeapNode tmp = heap[--(*sz)];
  int i = 0;
  while (i * 2 + 1 < *sz) {
    int child = i * 2 + 1;
    if (child + 1 < *sz && heap[child + 1].key < heap[child].key)
      child++;
    if (tmp.key <= heap[child].key)
      break;
    heap[i] = heap[child];
    i = child;
  }
  heap[i] = tmp;
}

static int ring_copy_chunk(int fd_in, int fd_out, off_t off, size_t len);

static ssize_t robust_sendfile(int out_fd, int in_fd, off_t *offset,
                               size_t count) {
  size_t total = 0;
  int retries = 0;
  while (total < count) {
    ssize_t s = sendfile(out_fd, in_fd, offset, count - total);
    if (s < 0) {
      if (errno == EINTR || errno == EAGAIN) {
        usleep(10);
        continue;
      }
      return total > 0 ? (ssize_t)total : -1;
    }
    if (s == 0) {
      if (retries++ < 100) {
        usleep(10);
        continue;
      }
      break;
    }
    retries = 0;
    total += s;
  }
  return (ssize_t)total;
}

/* Robust emit with fallback: try sendfile only when legal, fall back to
   read/write copy which handles O_APPEND correctly. Returns 0 on success,
   -2 on EPIPE (downstream closed), -1 on other error. */
static int forkrun_emit_with_fallback(int out_fd, int src_fd, off_t off, size_t len, bool use_zerocopy) {
  if (use_zerocopy) {
    off_t _off = off;
    ssize_t s = robust_sendfile(out_fd, src_fd, &_off, len);
    if (s >= 0 && (size_t)s == len) {
      return 0;
    }
    if (s < 0) {
      if (errno == EPIPE) return -2;
      /* Hard failure with zero progress: robust_sendfile returns -1 only
         when total == 0, so the full-range copy below is exact. */
    } else if (s > 0) {
      /* F31 (v3.5.0 review finding): partial sendfile already emitted
         [off, off+s). Resume the fallback copy after the emitted prefix —
         re-emitting [off, off+len) would duplicate the prefix bytes in the
         output stream. errno is not consulted here: whatever the failing
         call left is superseded by the copy below (EPIPE surfaces there). */
      off += s;
      len -= (size_t)s;
    }
    /* fall through to copy on ANY other sendfile failure (EINVAL for O_APPEND,
       partial, ENOSYS, etc.) */
  }
  if (ring_copy_chunk(src_fd, out_fd, off, len) < 0) {
    if (errno == EPIPE) return -2;
    return -1;
  }
  return 0;
}

#define BUF_SIZE 65536
static int ring_copy_chunk(int fd_in, int fd_out, off_t off, size_t len) {
  char buf[BUF_SIZE];
  size_t total_read = 0;
  int retries = 0;
  while (total_read < len) {
    size_t to_read =
        (len - total_read > BUF_SIZE) ? BUF_SIZE : (len - total_read);
    ssize_t r = pread(fd_in, buf, to_read, off + total_read);
    if (r < 0) {
      if (errno == EINTR || errno == EAGAIN) {
        usleep(10);
        continue;
      }
      return -1;
    }
    if (r == 0) {
      if (retries++ < 100) {
        usleep(10);
        continue;
      }
      break;
    }
    retries = 0;
    char *write_ptr = buf;
    size_t to_write = r;
    while (to_write > 0) {
      ssize_t w = write(fd_out, write_ptr, to_write);
      if (w < 0) {
        if (errno == EINTR || errno == EAGAIN) {
          usleep(10);
          continue;
        }
        return -1;
      }
      write_ptr += w;
      to_write -= w;
    }
    total_read += r;
  }
  return (total_read == len) ? 0 : -1;
}

// ==============================================================================
// INTERVAL MIN-HEAP (O(log N) out-of-order sequence assembly)
// ==============================================================================

static inline void interval_heap_push(struct IntervalNode **heap_ptr, int *sz, int *cap, uint64_t s, uint64_t e) {
    if (*sz >= *cap) {
        /* W-REL5-D (D7): same size_t + overflow guard as heap_push. */
        size_t new_cap = (size_t)(*cap) * 2;
        if (new_cap < 64) new_cap = 64;
        if (new_cap > (size_t)INT_MAX / sizeof(struct IntervalNode)) { pull_fire_alarm(); return; }
        void *new_ptr = realloc(*heap_ptr, new_cap * sizeof(struct IntervalNode));
        if (!new_ptr) { pull_fire_alarm(); return; } // Drop on OOM to prevent segfault
        *cap = (int)new_cap;
        *heap_ptr = new_ptr;
    }
    struct IntervalNode *heap = *heap_ptr;
    int i = (*sz)++;
    while (i > 0) {
        int p = (i - 1) / 2;
        if (heap[p].s <= s) break;
        heap[i] = heap[p];
        i = p;
    }
    heap[i].s = s;
    heap[i].e = e;
}

static inline void interval_heap_pop(struct IntervalNode *heap, int *sz, struct IntervalNode *out) {
    *out = heap[0];
    struct IntervalNode tmp = heap[--(*sz)];
    int i = 0;
    while (i * 2 + 1 < *sz) {
        int child = i * 2 + 1;
        if (child + 1 < *sz && heap[child + 1].s < heap[child].s) child++;
        if (tmp.s <= heap[child].s) break;
        heap[i] = heap[child];
        i = child;
    }
    heap[i] = tmp;
}


// ==============================================================================
// OUTPUT ORDERING ENGINE (The "Lorentz Transformation" for data streams)
// ==============================================================================

// Receives out-of-order data segments from workers via the order pipe.
// Uses a min-heap to buffer them and emits contiguous prefixes to stdout.
// This is the only place in the fast path where workers might block (if the
// pipe fills).

struct OrderFdState {
    struct IntervalNode *heap;
    int heap_sz;
    int heap_cap;
    uint64_t limit;
    off_t last_punched;
};

/* W-REL5-D (D1): p_fd arrives framing-controlled off the order pipe. The
 * old `int new_cap = p_fd + 128` overflowed (UB) on huge values and a
 * p_fd of 10M forced a ~400MB realloc+memset. Cap the table (fail-safe:
 * out-of-range input is dropped best-effort, same as the OOM path
 * below) and do the sizing in size_t. */
#define ORDER_FDSTATE_MAX_FD 1048576

static inline void safe_hole_punch(int p_fd, off_t p_off, size_t p_len, struct OrderFdState **fd_states_ptr, int *fd_states_cap_ptr) {
    if (p_fd < 0 || p_fd >= ORDER_FDSTATE_MAX_FD) return;

    struct OrderFdState *fd_states = *fd_states_ptr;
    int fd_states_cap = *fd_states_cap_ptr;

    if (p_fd >= fd_states_cap) {
        size_t new_cap = (size_t)p_fd + 128;
        struct OrderFdState *new_states = realloc(fd_states, new_cap * sizeof(struct OrderFdState));
        if (!new_states) return;
        memset(&new_states[fd_states_cap], 0, (new_cap - (size_t)fd_states_cap) * sizeof(struct OrderFdState));
        *fd_states_ptr = new_states;
        *fd_states_cap_ptr = (int)new_cap;
        fd_states = new_states;
    }

    struct OrderFdState *fs = &fd_states[p_fd];

    if (fs->heap_cap == 0) {
        fs->heap_cap = 64;
        fs->heap = malloc(fs->heap_cap * sizeof(struct IntervalNode));
        if (!fs->heap) { fs->heap_cap = 0; return; } // OOM: retry next call instead of dereferencing NULL
    }

    if ((uint64_t)p_off <= fs->limit) {
        uint64_t new_end = (uint64_t)p_off + p_len;
        if (new_end > fs->limit) fs->limit = new_end;

        while (fs->heap_sz > 0 && fs->heap[0].s <= fs->limit) {
            struct IntervalNode top;
            interval_heap_pop(fs->heap, &fs->heap_sz, &top);
            if (top.e > fs->limit) fs->limit = top.e;
        }

        off_t aligned = (off_t)((fs->limit / 4096ULL) * 4096ULL);
        if (aligned > fs->last_punched) {
            /* W-REL6-4.3: checked punch -- advance only on success so
             * a transient failure retries the same range next round. */
            static unsigned _punch_fails = 0;
            if (fallocate_punch_checked(p_fd, fs->last_punched,
                                        aligned - fs->last_punched,
                                        &_punch_fails,
                                        "safe_hole_punch") == 0)
                fs->last_punched = aligned;
        }
    } else {
        interval_heap_push(&fs->heap, &fs->heap_sz, &fs->heap_cap, (uint64_t)p_off, (uint64_t)p_off + p_len);
    }
}

static int ring_order_main(int argc, char **argv) {
  if (argc < 3) return EXECUTION_FAILURE;
  int fd_in = atoi(argv[1]);
  bool memfd_mode = (strcmp(argv[2], "memfd") == 0);
  const char *prefix = argv[2];
  bool unordered_mode = false;
  bool numa_mode = (global_num_nodes > 1);
  for (int i = 3; i < argc; i++) {
    if (strcmp(argv[i], "unordered") == 0) unordered_mode = true;
    if (strcmp(argv[i], "numa") == 0) numa_mode = true;
  }

  bool use_zerocopy = false;
  struct stat st_out;
  if (fstat(1, &st_out) == 0 && S_ISREG(st_out.st_mode)) {
    /* sendfile() returns EINVAL on O_APPEND outputs (position-based writes
       contradict append semantics) — fall back to the read/write copy path,
       which handles O_APPEND correctly. Fixes silent zero-output on `>>`. */
    int _outfl = fcntl(1, F_GETFL);
    use_zerocopy = (_outfl >= 0 && !(_outfl & O_APPEND));
  }

  int heap_cap = 1024;
  struct HeapNode *heap = malloc(heap_cap * sizeof(struct HeapNode));
  if (!heap) return EXECUTION_FAILURE;
  int heap_sz = 0;

  int fd_states_cap = 256;
  struct OrderFdState *fd_states = calloc(fd_states_cap, sizeof(struct OrderFdState));
  if (!fd_states) { free(heap); return EXECUTION_FAILURE; }

  uint64_t expected_major = 0;
  uint32_t expected_minor = 0;
  /* F-NUMA1 diagnostic counters (read at the EOF summary below). */
  uint64_t diag_recv = 0, diag_emit = 0;

  /* W-REL6-4.10: 8-aligned base -- cast to struct OrderPacket below.
   * All packet sizes are multiples of 8, so memmove shifts preserve
   * the alignment. */
  char pkt_buf[4096] __attribute__((aligned(8)));
  size_t buffered = 0;
  size_t pkt_sz = sizeof(struct OrderPacket);

  bool stdout_broken = false;
  struct sigaction sa_ign, sa_old;
  sa_ign.sa_handler = SIG_IGN;
  sigemptyset(&sa_ign.sa_mask);
  sa_ign.sa_flags = 0;
  sigaction(SIGPIPE, &sa_ign, &sa_old);

  // NEW: Sync flag for Ordered Resume
  bool resume_synced = true;
  if (g_state && g_state->is_resume_mode) {
      resume_synced = false;
  }

  int tracker_cap = 1024;
  int tracker_sz = 0;
  struct IntervalNode *tracker_heap = malloc(tracker_cap * sizeof(struct IntervalNode));
  if (!tracker_heap) { free(fd_states); free(heap); return EXECUTION_FAILURE; }
  uint64_t tracker_horizon = 0;
  uint64_t tracker_bytes = 0;

  // MULTI-RESUME FIX: Bootstrap tracker from previous checkpoint so that
  // subsequent checkpoints are cumulative, not just delta of current run.
  // Without this, a 2nd resume would dump horizon=0 and only new intervals,
  // causing the 3rd resume to replay data from the 1st run (observed bug).
  if (g_state && g_state->is_resume_mode) {
      tracker_horizon = __atomic_load_n(&g_state->resume_horizon, __ATOMIC_RELAXED);
      tracker_bytes = __atomic_load_n(&g_state->resume_stdout_bytes, __ATOMIC_RELAXED);
      uint32_t prev_cnt = __atomic_load_n(&g_state->resume_jagged_count, __ATOMIC_RELAXED);
      if (prev_cnt > 1024) prev_cnt = 1024;
      for (uint32_t _ri = 0; _ri < prev_cnt; _ri++) {
          uint64_t _s = __atomic_load_n(&g_state->resume_jagged[_ri].s, __ATOMIC_RELAXED);
          uint64_t _e = __atomic_load_n(&g_state->resume_jagged[_ri].e, __ATOMIC_RELAXED);
          if (_e > _s) {
              interval_heap_push(&tracker_heap, &tracker_sz, &tracker_cap, _s, _e);
          }
      }
  }

  // NEW: Macro to absorb a successfully written batch into the Ledger
  // SEQLOCK PUBLISH PROTOCOL (litmus note — read before weakening orderings):
  //   bump(seq, ACQ_REL) -> RELAXED data stores -> fence(RELEASE) ->
  //   bump(seq, RELEASE). Readers snapshot with ACQUIRE seq1 -> RELAXED data
  //   -> fence(ACQUIRE) -> ACQUIRE seq2 and retry while (seq1 != seq2 ||
  //   seq1 & 1). The READER half of the pair lives in the scanner's is_resume
  //   block and in ring_dump_resume (full two-window rationale there).
  //   The ACQ_REL on the FIRST bump pairs with readers' ACQUIRE seq1 (no torn
  //   read of an in-progress publish, so the retry window is correct); the
  //   RELEASE fence before the SECOND bump is the publish-side analog of the
  //   kernel's smp_wmb before a final increment.
  //   HONEST SCOPE — this fence is NOT what makes readers safe. Under the C11
  //   model it is REDUNDANT here: the RELEASE RMW immediately below already
  //   orders the RELAXED stores above it. It is kept as belt-and-suspenders —
  //   toolchain defense on ppc64le/riscv64 (release-RMW codegen has historical
  //   gaps) and the kernel-analogous publish shape — at zero cost on the
  //   orderer path. The LOAD-BEARING half of the pair is the READER's ACQUIRE
  //   fence before seq2: an acquire load cannot order itself, so without it
  //   seq2 may be satisfied before the data loads and a torn snapshot is
  //   accepted (x86-TSO hides that; ARM/POWER/RISC-V do not). Fixing the
  //   writer does NOT fix the reader.
  //   Tracked under the preconditions gate (Python-frontend port, v1.3 §2.0).
  #define TRACK_COMPLETED_BATCH(_op) do { \
      tracker_bytes += (_op).len; \
      uint64_t _s = (_op).in_off; \
      uint64_t _e = (_op).in_off + (_op).in_len; \
      if (_s <= tracker_horizon) { \
          if (_e > tracker_horizon) tracker_horizon = _e; \
          while (tracker_sz > 0 && tracker_heap[0].s <= tracker_horizon) { \
              struct IntervalNode top; \
              interval_heap_pop(tracker_heap, &tracker_sz, &top); \
              if (top.e > tracker_horizon) tracker_horizon = top.e; \
          } \
      } else { \
          interval_heap_push(&tracker_heap, &tracker_sz, &tracker_cap, _s, _e); \
      } \
      if (g_state) { \
          __atomic_add_fetch(&g_state->resume_seq, 1, __ATOMIC_ACQ_REL); \
          __atomic_store_n(&g_state->resume_horizon, tracker_horizon, __ATOMIC_RELAXED); \
          __atomic_store_n(&g_state->resume_stdout_bytes, tracker_bytes, __ATOMIC_RELAXED); \
          uint32_t _j_cnt = (tracker_sz < 1024) ? tracker_sz : 1024; \
          __atomic_store_n(&g_state->resume_jagged_count, _j_cnt, __ATOMIC_RELAXED); \
          for(uint32_t _i=0; _i<_j_cnt; _i++) { \
              __atomic_store_n(&g_state->resume_jagged[_i].s, tracker_heap[_i].s, __ATOMIC_RELAXED); \
              __atomic_store_n(&g_state->resume_jagged[_i].e, tracker_heap[_i].e, __ATOMIC_RELAXED); \
          } \
          /* Publish-side fence: belt-and-suspenders (see the pair note above). */ \
          /* The LOAD-BEARING half is the reader's ACQUIRE fence before seq2. */    \
          __atomic_thread_fence(__ATOMIC_RELEASE); \
          __atomic_add_fetch(&g_state->resume_seq, 1, __ATOMIC_RELEASE); \
      } \
  } while(0)

  while (1) {
    ssize_t n_read = robust_pipe_read(fd_in, pkt_buf + buffered, sizeof(pkt_buf) - buffered, false);
    if (n_read < 0) {
      // W-REL3/R16: a read ERROR is not EOF. The old `<= 0` break
      // treated it as clean EOF, dropping every in-heap packet with
      // exit 0 (silent loss — including via the Python
      // ordered+reactor path, which shares ring_order_main).
      // Abort loudly instead; 0 still means clean EOF below.
      // (Mirrors the fallow loop's `n_read < 0 → alarm` pattern.)
      builtin_error("forkrun: orderer order-pipe read failed: %s", strerror(errno));
      pull_fire_alarm_reason(2);
      for (int i = 0; i < fd_states_cap; i++) {
          if (fd_states[i].heap) free(fd_states[i].heap);
      }
      free(fd_states); free(heap); free(tracker_heap);
      sigaction(SIGPIPE, &sa_old, NULL);
      return EXECUTION_FAILURE;
    }
    if (n_read == 0) {
      break;
    }

    buffered += n_read;

    size_t count = buffered / pkt_sz;
    struct OrderPacket *ops = (struct OrderPacket *)pkt_buf;

    for (size_t i = 0; i < count; i++) {
      struct OrderPacket *op = &ops[i];
      diag_recv++;
      uint32_t actual_minor = op->minor_idx & ~FLAG_MAJOR_EOF;
      uint64_t op_key = numa_mode ? FR_PACK_KEY(op->major_idx, actual_minor) : op->major_idx;

      if (!unordered_mode) {
        heap_push(&heap, &heap_sz, &heap_cap, op_key, *op);

        // NEW: Dynamic Sequence Bootstrapping!
        // If we are resuming, wait for the packet that perfectly aligns with the horizon
        if (__builtin_expect(!resume_synced, 0)) {
            if (op->in_off == g_state->resume_horizon) {
                expected_major = op->major_idx;
                expected_minor = actual_minor;
                resume_synced = true;
            }
        }
      } else {
        if (memfd_mode) {
          off_t offset = (off_t)op->off;
          int _emit_rc = forkrun_emit_with_fallback(1, op->fd, offset, op->len, use_zerocopy);
          if (_emit_rc == -2) {
            stdout_broken = true;
            pull_fire_alarm_reason(1);
            break;
          } else if (_emit_rc != 0) {
            builtin_error("forkrun: orderer emit failed: %s", strerror(errno));
            pull_fire_alarm_reason(2);
            stdout_broken = true;
            break;
          }
          safe_hole_punch(op->fd, op->off, op->len, &fd_states, &fd_states_cap);
          TRACK_COMPLETED_BATCH(*op);

        } else {
          char path[256];
          if (numa_mode)
            snprintf(path, sizeof(path), "%s.%" PRIu64 ".%u", prefix, op->major_idx,
                     actual_minor);
          else
            snprintf(path, sizeof(path), "%s.%" PRIu64, prefix, op->major_idx);
          int fd_file = open(path, O_RDONLY);
          if (fd_file >= 0) {
            off_t offset = 0;
            struct stat st;
            if (fstat(fd_file, &st) == 0 && st.st_size > 0) {
              int _emit_rc = forkrun_emit_with_fallback(1, fd_file, offset, st.st_size, use_zerocopy);
              if (_emit_rc == -2) {
                stdout_broken = true;
              } else if (_emit_rc != 0) {
                builtin_error("forkrun: orderer emit (file) failed: %s", strerror(errno));
                stdout_broken = true;
              }
            }
            close(fd_file);
            unlink(path);
            if (stdout_broken) {
              if (errno == EPIPE) pull_fire_alarm_reason(1);
              else pull_fire_alarm_reason(2);
              break;
            }
            TRACK_COMPLETED_BATCH(*op);
          }
        }
      }

      if (!unordered_mode && !stdout_broken && resume_synced) {
        while (heap_sz > 0) {
          uint64_t expected_key = numa_mode ? FR_PACK_KEY(expected_major, expected_minor) : expected_major;
          if (heap[0].key != expected_key) {
            break;
          }
          struct HeapNode top;
          heap_pop(heap, &heap_sz, &top);
          diag_emit++;
          if (memfd_mode) {
            off_t offset = (off_t)top.pkt.off;
            int _emit_rc = forkrun_emit_with_fallback(1, top.pkt.fd, offset, top.pkt.len, use_zerocopy);
            if (_emit_rc == -2) {
              stdout_broken = true;
              pull_fire_alarm_reason(1);
              break;
            } else if (_emit_rc != 0) {
              builtin_error("forkrun: orderer emit failed: %s", strerror(errno));
              pull_fire_alarm_reason(2);
              stdout_broken = true;
              break;
            }
            safe_hole_punch(top.pkt.fd, top.pkt.off, top.pkt.len, &fd_states, &fd_states_cap);
            TRACK_COMPLETED_BATCH(top.pkt);

          } else {
            char path[256];
            if (numa_mode)
              snprintf(path, sizeof(path), "%s.%" PRIu64 ".%u", prefix,
                       top.pkt.major_idx,
                       (top.pkt.minor_idx & ~FLAG_MAJOR_EOF));
            else
              snprintf(path, sizeof(path), "%s.%" PRIu64, prefix, top.pkt.major_idx);
            int fd_file = open(path, O_RDONLY);
            if (fd_file >= 0) {
              off_t offset = 0;
              struct stat st;
              if (fstat(fd_file, &st) == 0 && st.st_size > 0) {
                int _emit_rc = forkrun_emit_with_fallback(1, fd_file, offset, st.st_size, use_zerocopy);
                if (_emit_rc == -2) {
                  stdout_broken = true;
                } else if (_emit_rc != 0) {
                  builtin_error("forkrun: orderer emit (file) failed: %s", strerror(errno));
                  /* file-prefix path: treat non-EPIPE as reason 2 as well */
                  stdout_broken = true;
                }
              }
              close(fd_file);
              unlink(path);
              if (stdout_broken) {
                if (errno == EPIPE) pull_fire_alarm_reason(1);
                else pull_fire_alarm_reason(2);
                break;
              }
              TRACK_COMPLETED_BATCH(top.pkt);
            }
          }
          if (numa_mode) {
            expected_minor += top.pkt.cnt;
            if (top.pkt.minor_idx & FLAG_MAJOR_EOF) { expected_major++; expected_minor = 0; }
          } else { expected_major += top.pkt.cnt; }
        }
      }
    }

    if (stdout_broken) {
        pull_fire_alarm_reason(1);   // downstream close, not internal fault
        break; // Break outer read loop on SIGPIPE
    }

    size_t consumed = count * pkt_sz;
    if (consumed < buffered) memmove(pkt_buf, pkt_buf + consumed, buffered - consumed);
    buffered -= consumed;
  }

  if (!unordered_mode && g_state && g_state->is_resume_mode && !resume_synced && !stdout_broken) {
      fprintf(stderr, "forkrun [FATAL]: Resume sync failed (no batch matched horizon %" PRIu64 "). Aborting.\n",
              g_state->resume_horizon);
      pull_fire_alarm();
      for (int i = 0; i < fd_states_cap; i++) {
          if (fd_states[i].heap) free(fd_states[i].heap);
      }
      free(fd_states); free(heap); free(tracker_heap);
      sigaction(SIGPIPE, &sa_old, NULL);
      return EXECUTION_FAILURE;
  }

  /* F-NUMA1 diagnostic (env-gated, zero cost when off): ordered-mode
   * completion summary — received/emitted counts plus the expected
   * key vs heap leftovers at pipe EOF. Distinguishes gap loss
   * (expected stuck, heap full) from early exit at a glance. */
  {
      const char *_diag = getenv("FORKRUN_DIAG_NUMA1");
      if (_diag && _diag[0] == '1') {
          /* _exp_key intentionally not materialized (W-REL1/R7):
           * the packed expectation is already printed as
           * (major, minor) below next to head_key — a separate
           * packed local served no diagnostic and tripped
           * -Wunused-variable. */
          uint64_t _head_key = heap_sz > 0 ? heap[0].key : ~(uint64_t)0;
          fprintf(stderr,
                  "forkrun [DIAG-NUMA1] orderer done: numa=%d "
                  "recv=%" PRIu64 " emitted=%" PRIu64 " "
                  "expected=(%" PRIu64 ",%u) heap_left=%d head_key=%" PRIu64 " "
                  "stdout_broken=%d\n",
                  numa_mode ? 1 : 0, diag_recv, diag_emit,
                  expected_major, expected_minor,
                  heap_sz, _head_key, stdout_broken ? 1 : 0);
          fflush(stderr);
      }
  }

  for (int i = 0; i < fd_states_cap; i++) {
      if (fd_states[i].heap) free(fd_states[i].heap);
  }
  free(fd_states);
  free(heap);
  free(tracker_heap);
  sigaction(SIGPIPE, &sa_old, NULL);
  return EXECUTION_SUCCESS;
}

/* WO-DPL-FALLOW-2M-COALESCING: physical-Fallow-only reclamation quantum
 * selection and opt-in per-process telemetry.  Both selectors are resolved
 * once at Fallow startup (never getenv in the packet loop).  The default
 * quantum is 8 MiB (binary) and can be overridden per process with
 * FORKRUN_FALLOW_QUANTUM=4K|2M|4M|8M.  On a host whose base page does not
 * divide 8 MiB, the default uses the base page size so the base-page
 * alignment invariant still holds. */
#define FR_FALLOW_PHYS_QUANTUM_LEGACY 4096UL
#define FR_FALLOW_PHYS_QUANTUM_2M (2UL * 1024UL * 1024UL)
#define FR_FALLOW_PHYS_QUANTUM_4M (4UL * 1024UL * 1024UL)
#define FR_FALLOW_PHYS_QUANTUM_8M (8UL * 1024UL * 1024UL)
#define FR_FALLOW_PHYS_QUANTUM_DEFAULT FR_FALLOW_PHYS_QUANTUM_8M

struct fr_fallow_phys_telemetry {
  int enabled;
  const char *path;
  unsigned long quantum;
  unsigned long base_page_size;
  uint64_t ack_packets;
  uint64_t malformed_packets;
  uint64_t punch_attempts;
  uint64_t punch_success;
  uint64_t punch_failures;
  uint64_t retry_attempts;
  uint64_t bytes_punched;
  uint64_t punch_min_len;
  uint64_t punch_max_len;
  uint64_t punch_time_ns;
  uint64_t punch_max_ns;
  uint64_t max_gap_observed;
  uint64_t max_punch_gap;
  uint64_t max_gap_after_punch;
  uint64_t max_quantum_residual;
  uint64_t final_limit;
  uint64_t final_last_punched;
  uint64_t final_residual_tail;
  int last_attempt_failed;
  int exit_clean;
  int final_read_result;
};

static const char *fr_fallow_phys_env(const char *name) {
  const char *v = get_string_value(name);
  if (v != NULL) return v;
  return getenv(name);
}

static uint64_t fr_fallow_phys_now_ns(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int fr_fallow_phys_select_quantum(const char *raw,
                                         unsigned long base_page_size,
                                         unsigned long *out) {
  unsigned long q;
  if (!out || base_page_size == 0) return -1;
  if (raw == NULL) {
    q = FR_FALLOW_PHYS_QUANTUM_DEFAULT;
    if (q < base_page_size || (q % base_page_size) != 0)
      q = base_page_size; /* preserve base-page alignment on odd page sizes */
  } else if (raw[0] == '\0') {
    fprintf(stderr,
            "forkrun [ERROR]: ring_fallow_phys: invalid empty "
            "FORKRUN_FALLOW_QUANTUM (expected 4K|2M|4M|8M)\n");
    return -1;
  } else if (strcmp(raw, "4K") == 0) {
    q = FR_FALLOW_PHYS_QUANTUM_LEGACY;
  } else if (strcmp(raw, "2M") == 0) {
    q = FR_FALLOW_PHYS_QUANTUM_2M;
  } else if (strcmp(raw, "4M") == 0) {
    q = FR_FALLOW_PHYS_QUANTUM_4M;
  } else if (strcmp(raw, "8M") == 0) {
    q = FR_FALLOW_PHYS_QUANTUM_8M;
  } else {
    fprintf(stderr,
            "forkrun [ERROR]: ring_fallow_phys: invalid "
            "FORKRUN_FALLOW_QUANTUM=%s (expected 4K|2M|4M|8M)\n",
            raw);
    return -1;
  }
  if (q == 0 || q < base_page_size || (q % base_page_size) != 0) {
    fprintf(stderr,
            "forkrun [ERROR]: ring_fallow_phys: quantum %lu is not a "
            "positive multiple of base page size %lu\n",
            q, base_page_size);
    return -1;
  }
  *out = q;
  return 0;
}

static void fr_fallow_phys_telemetry_write(
    const struct fr_fallow_phys_telemetry *t) {
  if (!t->enabled || !t->path || !t->path[0]) return;
  FILE *f = fopen(t->path, "w");
  if (!f) {
    fprintf(stderr,
            "forkrun [WARN]: ring_fallow_phys: telemetry fopen(%s) failed: "
            "%s\n", t->path, strerror(errno));
    return;
  }
  double mean = t->punch_success
                    ? (double)t->bytes_punched / (double)t->punch_success
                    : 0.0;
  fprintf(f,
          "{\"schema\":\"forkrun_fallow_phys_telemetry_v1\","
          "\"quantum\":%lu,\"base_page_size\":%lu,"
          "\"ack_packets\":%llu,\"malformed_packets\":%llu,"
          "\"punch_attempts\":%llu,"
          "\"punch_success\":%llu,\"punch_failures\":%llu,"
          "\"retry_attempts\":%llu,\"bytes_punched\":%llu,"
          "\"punch_min_len\":%llu,\"punch_max_len\":%llu,"
          "\"punch_mean_len\":%.3f,"
          "\"punch_time_ns\":%llu,\"punch_max_ns\":%llu,"
          "\"max_gap_observed\":%llu,"
          "\"max_punch_gap\":%llu,"
          "\"max_gap_after_punch\":%llu,"
          "\"max_quantum_residual\":%llu,"
          "\"final_limit\":%llu,\"final_last_punched\":%llu,"
          "\"final_residual_tail\":%llu,"
          "\"exit_clean\":%d,\"final_read_result\":%d}\n",
          t->quantum, t->base_page_size,
          (unsigned long long)t->ack_packets,
          (unsigned long long)t->malformed_packets,
          (unsigned long long)t->punch_attempts,
          (unsigned long long)t->punch_success,
          (unsigned long long)t->punch_failures,
          (unsigned long long)t->retry_attempts,
          (unsigned long long)t->bytes_punched,
          (unsigned long long)t->punch_min_len,
          (unsigned long long)t->punch_max_len, mean,
          (unsigned long long)t->punch_time_ns,
          (unsigned long long)t->punch_max_ns,
          (unsigned long long)t->max_gap_observed,
          (unsigned long long)t->max_punch_gap,
          (unsigned long long)t->max_gap_after_punch,
          (unsigned long long)t->max_quantum_residual,
          (unsigned long long)t->final_limit,
          (unsigned long long)t->final_last_punched,
          (unsigned long long)t->final_residual_tail,
          t->exit_clean, t->final_read_result);
  fclose(f);
}

static int ring_fallow_phys_main(int argc, char **argv) {
  if (argc < 3) return EXECUTION_FAILURE;
  int fd_in = atoi(argv[1]);
  int fd_file = atoi(argv[2]);

  long ps_long = sysconf(_SC_PAGESIZE);
  if (ps_long <= 0) {
    fprintf(stderr,
            "forkrun [ERROR]: ring_fallow_phys: cannot determine base page "
            "size\n");
    return EXECUTION_FAILURE;
  }
  unsigned long base_page_size = (unsigned long)ps_long;
  unsigned long quantum = 0;
  if (fr_fallow_phys_select_quantum(
          fr_fallow_phys_env("FORKRUN_FALLOW_QUANTUM"),
          base_page_size, &quantum) != 0)
    return EXECUTION_FAILURE;

  struct fr_fallow_phys_telemetry tel;
  memset(&tel, 0, sizeof(tel));
  {
    const char *tp = fr_fallow_phys_env("FORKRUN_FALLOW_TELEMETRY");
    tel.path = (tp && tp[0]) ? tp : NULL;
    tel.enabled = tel.path ? 1 : 0;
  }
  tel.quantum = quantum;
  tel.base_page_size = base_page_size;

  if (state) atomic_store_release(&state[0].fallow_active, 1);

  int heap_cap = 1024;
  int heap_sz = 0;
  struct IntervalNode *heap = malloc(heap_cap * sizeof(struct IntervalNode));
  if (!heap) return EXECUTION_FAILURE;
  uint64_t limit = 0;
  off_t last_punched = 0;
  int malformed = 0;

  /* W-REL6-4.10: 8-aligned base -- cast to struct PhysPacket below. */
  char pkt_buf[4096] __attribute__((aligned(8)));
  size_t buffered = 0;
  size_t pkt_sz = sizeof(struct PhysPacket);
  ssize_t n_read = 0;

  while (!malformed) {
    n_read = robust_pipe_read(fd_in, pkt_buf + buffered, sizeof(pkt_buf) - buffered, false);
    if (n_read <= 0) break;
    buffered += n_read;
    size_t count = buffered / pkt_sz;
    struct PhysPacket *ops = (struct PhysPacket *)pkt_buf;

    for (size_t i = 0; i < count; i++) {
      struct PhysPacket *pp = &ops[i];
      if (pp->off > (uint64_t)INT64_MAX ||
          pp->len > (uint64_t)INT64_MAX ||
          pp->off > (uint64_t)INT64_MAX - pp->len) {
        if (tel.enabled) tel.malformed_packets++;
        fprintf(stderr,
                "forkrun [ERROR]: ring_fallow_phys: malformed PhysPacket "
                "off=%llu len=%llu (out of off_t range); failing closed\n",
                (unsigned long long)pp->off,
                (unsigned long long)pp->len);
        malformed = 1;
        break;
      }
      if (tel.enabled) tel.ack_packets++;
      if (pp->off <= limit) {
        uint64_t new_end = pp->off + pp->len;
        if (new_end > limit) limit = new_end;

        while (heap_sz > 0 && heap[0].s <= limit) {
          struct IntervalNode top;
          interval_heap_pop(heap, &heap_sz, &top);
          if (top.e > limit) limit = top.e;
        }
        if (tel.enabled) {
          uint64_t pre_gap = (limit >= (uint64_t)last_punched)
                                 ? limit - (uint64_t)last_punched : 0;
          if (pre_gap > tel.max_gap_observed)
            tel.max_gap_observed = pre_gap;
          uint64_t qres = limit % (uint64_t)quantum;
          if (qres > tel.max_quantum_residual)
            tel.max_quantum_residual = qres;
        }
        uint64_t aligned_u = (limit / (uint64_t)quantum) * (uint64_t)quantum;
        off_t aligned = (off_t)aligned_u;
        if (aligned > last_punched) {
          /* W-REL6-4.3: checked punch -- advance only on success. */
          static unsigned _punch_fails = 0;
          uint64_t old_last = (uint64_t)last_punched;
          uint64_t punch_len = aligned_u - old_last;
          uint64_t t_start_ns = 0;
          if (tel.enabled) {
            uint64_t punch_gap = (limit >= (uint64_t)last_punched)
                                     ? limit - (uint64_t)last_punched : 0;
            if (punch_gap > tel.max_punch_gap)
              tel.max_punch_gap = punch_gap;
            if (tel.last_attempt_failed) tel.retry_attempts++;
            tel.punch_attempts++;
            t_start_ns = fr_fallow_phys_now_ns();
          }
          int prc = fallocate_punch_checked(fd_file, last_punched,
                                            aligned - last_punched,
                                            &_punch_fails,
                                            "ring_fallow_phys_main");
          if (tel.enabled) {
            uint64_t t_end_ns = fr_fallow_phys_now_ns();
            uint64_t dur = (t_end_ns >= t_start_ns)
                               ? t_end_ns - t_start_ns : 0;
            tel.punch_time_ns += dur;
            if (dur > tel.punch_max_ns) tel.punch_max_ns = dur;
          }
          if (prc == 0) {
            last_punched = aligned;
            if (tel.enabled) {
              tel.punch_success++;
              tel.bytes_punched += punch_len;
              if (tel.punch_min_len == 0 || punch_len < tel.punch_min_len)
                tel.punch_min_len = punch_len;
              if (punch_len > tel.punch_max_len)
                tel.punch_max_len = punch_len;
              tel.last_attempt_failed = 0;
            }
          } else if (tel.enabled) {
            tel.punch_failures++;
            tel.last_attempt_failed = 1;
          }
        }
        if (tel.enabled) {
          uint64_t post_gap = (limit >= (uint64_t)last_punched)
                                  ? limit - (uint64_t)last_punched : 0;
          if (post_gap > tel.max_gap_after_punch)
            tel.max_gap_after_punch = post_gap;
        }
      } else {
        interval_heap_push(&heap, &heap_sz, &heap_cap, pp->off, pp->off + pp->len);
      }
      if (g_state) g_state->fallow_horizon_bytes = limit;
    }
    size_t consumed = count * pkt_sz;
    if (consumed < buffered) memmove(pkt_buf, pkt_buf + consumed, buffered - consumed);
    buffered -= consumed;
  }
  if (!malformed && n_read >= 0 && buffered != 0) {
    if (tel.enabled) tel.malformed_packets++;
    fprintf(stderr,
            "forkrun [ERROR]: ring_fallow_phys: malformed/truncated trailing "
            "PhysPacket (%zu bytes); failing closed\n", buffered);
    malformed = 1;
  }

  free(heap);
  if (state) atomic_store_release(&state[0].fallow_active, 0);

  if (tel.enabled) {
    tel.final_limit = limit;
    tel.final_last_punched = (uint64_t)last_punched;
    tel.final_residual_tail = (limit >= (uint64_t)last_punched)
                                  ? limit - (uint64_t)last_punched : 0;
    tel.exit_clean = (n_read == 0 && !malformed) ? 1 : 0;
    tel.final_read_result = (int)n_read;
    fr_fallow_phys_telemetry_write(&tel);
  }

  // PHYSICS FIX: Only pull the fire alarm if Fallow died abnormally
  if (n_read < 0) pull_fire_alarm();

  if (malformed) return EXECUTION_FAILURE;
  return EXECUTION_SUCCESS;
}

// ==============================================================================
// 8. UTILITY LOADABLES
// ==============================================================================

static int ring_worker_main(int argc, char **argv) {
  if (argc < 2)
    return EXECUTION_FAILURE;
  if (my_numa_node == -1) {
    /* W-STAGE1: same struct source as ring_claim's node init. The fill
     * itself happens in the inc branch below, so the FIRST call takes the
     * struct only if already filled (re-inc after a prior fill); otherwise
     * the historical env-then-autodetect path runs and the inc fill
     * snapshots the same values immediately after. Steady state (every
     * claim/ack/call after inc) reads the struct exclusively. */
    if (g_fr_config_filled && g_fr_config.ring_node_id >= 0)
      my_numa_node = g_fr_config.ring_node_id;
    else {
      const char *s_node = get_string_value("RING_NODE_ID");
      if (s_node)
        my_numa_node = atoi(s_node);
      else {
        int phys = auto_detect_numa_node();
        my_numa_node = 0;
        if (g_logical_to_phys_map) {
          for (uint32_t i = 0; i < global_num_nodes; i++) {
            if (g_logical_to_phys_map[i] == (uint32_t)phys) {
              my_numa_node = i;
              break;
            }
          }
        }
      }
      if (my_numa_node >= (int)global_num_nodes)
        my_numa_node = 0;
    }
  }
  int node = my_numa_node;

  if (!strcmp(argv[1], "inc")) {
    /* W-STAGE1: THE fill point. The bash JIT exported RING_WID /
     * RING_NODE_ID / RING_WINCARN / FORKRUN_RETRY_LIMIT / FD_ORDER_PIPE /
     * FORKRUN_DEBUG before forking this worker; snapshot them into the
     * worker-local fr_config_t here. Every worker-side read below (claim
     * node init + poison limit, ack order pipe, call ctx identity) consumes
     * the struct from this point on. */
    fr_config_fill_from_env();
    /* Re-resolve the node from the just-filled struct so inc's own pinning
     * and active_workers accounting use the same source as later claims
     * (identical values — the struct snapshotted the env above). */
    if (g_fr_config.ring_node_id >= 0 &&
        g_fr_config.ring_node_id < (int)global_num_nodes)
      my_numa_node = node = g_fr_config.ring_node_id;
    // CHANGED: Trigger pinning for explicit map even if nodes == 1
    if ((global_num_nodes > 1 || g_explicit_pinning) && g_logical_to_phys_map &&
        !g_numa_blind) {
      /* W-REL6-4.2: finish the empty failure arm (was a bare {}) --
       * log once under g_debug, mirroring the indexer site. */
      if (pin_to_numa_node(g_logical_to_phys_map[node]) != 0 && g_debug) {
        static int _pin_warn_once = 0;
        if (!_pin_warn_once) {
          _pin_warn_once = 1;
          fprintf(stderr,
                  "forkrun [DEBUG] Failed to pin worker to phys node %d\n",
                  g_logical_to_phys_map[node]);
        }
      }
    }
    __atomic_fetch_add(&state[node].active_workers, 1, __ATOMIC_SEQ_CST);
    /* W-PY30: per-worker coredump defaults (dumps off; generous hard
     * preserved for final-attempt arming; small-dump filter). */
    worker_coredump_startup();
  } else if (!strcmp(argv[1], "dec")) {
    cleanup_waiter_state();
    __atomic_fetch_sub(&state[node].active_workers, 1, __ATOMIC_SEQ_CST);
  }
  return EXECUTION_SUCCESS;
}

static int ring_cleanup_waiter_main(int argc, char **argv) {
  (void)argc;
  (void)argv;
  cleanup_waiter_state();
  return EXECUTION_SUCCESS;
}
static int ring_ingest_main(int argc, char **argv) {
  (void)argc;
  (void)argv;
  if (state)
    atomic_store_release(&state[0].ingest_complete, 1);
  return EXECUTION_SUCCESS;
}
static int ring_lseek_main(int argc, char **argv) {
  if (argc < 3 || argc > 5)
    return EXECUTION_FAILURE;
  int fd = atoi(argv[1]);

  // ZERO-OVERHEAD TLS INJECTION: Support '-' to auto-grab the batch offset
  off_t off;
  if (argv[2][0] == '-' && argv[2][1] == '\0') {
    off = tls_batch_offset;
  } else {
    off = atoll(argv[2]);
  }

  int whence = SEEK_CUR;
  const char *var_name = NULL;
  if (argc == 4) {
    if (!strcmp(argv[3], "SEEK_SET"))
      whence = SEEK_SET;
    else if (!strcmp(argv[3], "SEEK_END"))
      whence = SEEK_END;
    else if (!strcmp(argv[3], "SEEK_CUR"))
      whence = SEEK_CUR;
    else
      var_name = argv[3];
  } else if (argc >= 5) {
    if (!strcmp(argv[3], "SEEK_SET"))
      whence = SEEK_SET;
    else if (!strcmp(argv[3], "SEEK_END"))
      whence = SEEK_END;
    var_name = argv[4];
  }

  off_t no = lseek(fd, off, whence);
  if (no == -1)
    return EXECUTION_FAILURE;
  if (var_name && var_name[0]) {
    char buf[32];
    snprintf(buf, 32, "%lld", (long long)no);
    bind_var_or_array(var_name, buf, 0);
  } else if (!var_name) {
    printf("%lld\n", (long long)no);
  }
  return EXECUTION_SUCCESS;
}

static int ring_memfd_create_main(int argc, char **argv) {
  if (argc < 2)
    return EXECUTION_FAILURE;
  bool cloexec = (argc >= 3 && atoi(argv[2]) != 0);
  int fd = xcreate_anon_file("forkrun_input", cloexec);
  if (fd < 0) {
    builtin_error("memfd_create failed: %s", strerror(errno));
    return EXECUTION_FAILURE;
  }
  char val[32];
  snprintf(val, sizeof(val), "%d", fd);
  bind_var_or_array(argv[1], val, 0);
  return EXECUTION_SUCCESS;
}

static int ring_seal_main(int argc, char **argv) {
  if (argc < 2)
    return EXECUTION_FAILURE;
  if (fcntl(atoi(argv[1]), F_ADD_SEALS,
            F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE) == -1)
    return EXECUTION_FAILURE;
  return EXECUTION_SUCCESS;
}

static int ring_fcntl_main(int argc, char **argv) {
  if (argc < 3)
    return EXECUTION_FAILURE;
  int fd = atoi(argv[1]);
  const char *cmd = argv[2];
  if (strcmp(cmd, "shutdown_w") == 0)
    shutdown(fd, SHUT_WR);
  else if (strcmp(cmd, "shutdown_r") == 0)
    shutdown(fd, SHUT_RD);
  else if (strcmp(cmd, "shutdown_rw") == 0)
    shutdown(fd, SHUT_RDWR);
  else if (strcmp(cmd, "close") == 0)
    close(fd);
  else {
    builtin_error("unknown command: %s", cmd);
    return EXECUTION_FAILURE;
  }
  return EXECUTION_SUCCESS;
}

static int ring_pipe_main(int argc, char **argv) {
  if (argc < 2)
    return EXECUTION_FAILURE;
  int pfd[2];
#if defined(O_CLOEXEC)
  if (pipe2(pfd, O_CLOEXEC) < 0) {
    builtin_error("pipe failed: %s", strerror(errno));
    return EXECUTION_FAILURE;
  }
#else
  if (pipe(pfd) < 0) {
    builtin_error("pipe failed: %s", strerror(errno));
    return EXECUTION_FAILURE;
  }
  fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
  fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
#endif

  // B2: Disambiguate optional capacity parameter: bash var names cannot start with a digit.
  int req_cap = 1048576;
  if (argc == 3 && isdigit((unsigned char)argv[2][0])) {
    req_cap = atoi(argv[2]);
  } else if (argc >= 4 && isdigit((unsigned char)argv[3][0])) {
    req_cap = atoi(argv[3]);
  }

  fcntl(pfd[1], F_SETPIPE_SZ, req_cap);

  // PHYSICS FIX: Get the ACTUAL size granted by the kernel and export it
  // dynamically
  int pipe_cap = 65536;
  int ret = fcntl(pfd[1], F_GETPIPE_SZ);
  if (ret > 0)
    pipe_cap = ret;

  char buf[32];
  snprintf(buf, sizeof(buf), "%d", pipe_cap);
  bind_variable("RING_PIPE_CAPACITY_CUR", buf, 0);

  if (argc == 2 || (argc == 3 && isdigit((unsigned char)argv[2][0]))) {
    const char *arr_name = argv[1];
    SHELL_VAR *v = find_variable(arr_name);
    if (v && !array_p(v)) {
      unbind_variable(arr_name);
      v = NULL;
    }
    if (!v)
      v = make_new_array_variable((char *)arr_name);
    if (!v) {
      close(pfd[0]);
      close(pfd[1]);
      return EXECUTION_FAILURE;
    }
    snprintf(buf, sizeof(buf), "%d", pfd[0]);
    bind_array_element(v, 0, buf, 0);
    snprintf(buf, sizeof(buf), "%d", pfd[1]);
    bind_array_element(v, 1, buf, 0);
  } else {
    snprintf(buf, sizeof(buf), "%d", pfd[0]);
    bind_var_or_array(argv[1], buf, 0);
    snprintf(buf, sizeof(buf), "%d", pfd[1]);
    bind_var_or_array(argv[2], buf, 0);
  }
  return EXECUTION_SUCCESS;
}

static int ring_splice_main(int argc, char **argv) {
  if (argc < 5)
    return EXECUTION_FAILURE;
  int fd_in = atoi(argv[1]);
  int fd_out = atoi(argv[2]);
  off_t off = 0;
  off_t *p_off = NULL;
  if (argv[3][0] != '\0') {
    if (argv[3][0] == '-' && argv[3][1] == '\0') {
      p_off = &tls_batch_offset;
    } else {
      off_t parsed = (off_t)atoll(argv[3]);
      if (parsed != -1) {
        off = parsed;
        p_off = &off;
      }
    }
  }
  size_t len = (size_t)atoll(argv[4]);
  bool close_out = (argc > 5 && strcmp(argv[5], "close") == 0);
  fcntl(fd_out, F_SETPIPE_SZ, 1048576);
  size_t written = 0;

  // PHYSICS FIX: Shield the worker process from kernel assassination if the
  // command exits early.
  struct sigaction sa_ign, sa_old;
  sa_ign.sa_handler = SIG_IGN;
  sigemptyset(&sa_ign.sa_mask);
  sa_ign.sa_flags = 0;
  sigaction(SIGPIPE, &sa_ign, &sa_old);

  while (written < len) {
    // PHYSICS FIX: Removed SPLICE_F_MOVE and SPLICE_F_MORE.
    // SPLICE_F_MOVE attempts to detach pages from the tmpfs page cache.
    // When ring_fallow concurrently calls fallocate(PUNCH_HOLE) on the same
    // memfd, it causes a catastrophic kernel-level lock inversion / deadlock on
    // the inode/page locks.
    ssize_t s = splice(fd_in, p_off, fd_out, NULL, len - written, 0);

    if (s < 0) {
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        struct pollfd pfd = {.fd = fd_out, .events = POLLOUT};
        poll(&pfd, 1, -1);
        continue;
      }
      if (errno == EPIPE) {
        if (close_out)
          close(fd_out);
        sigaction(SIGPIPE, &sa_old, NULL);
        return EXECUTION_SUCCESS;
      }
      if (errno == ENOSPC || errno == ENOMEM) {
        usleep(10000); // 10ms wait for fallow to punch holes
        continue;
      }
      if (close_out)
        close(fd_out);
      builtin_error("splice failed: %s", strerror(errno));
      sigaction(SIGPIPE, &sa_old, NULL);
      return EXECUTION_FAILURE;
    }
    if (s == 0)
      break;
    written += s;
  }
  if (close_out)
    close(fd_out);
  sigaction(SIGPIPE, &sa_old, NULL);
  return EXECUTION_SUCCESS;
}

static int ring_indexer_main(int argc, char **argv) {
  if (!state || !g_state) return EXECUTION_FAILURE;
  if (argc < 4)
    return EXECUTION_FAILURE;
  int fd_data = atoi(argv[1]);
  int fd_pipe = atoi(argv[2]);
  int fd_sig = atoi(argv[3]);
  size_t chunk_target = get_optimal_chunk_size() * 2;
  uint64_t current_pos = 0;
  char tail_buf[65536];
  struct pollfd pfds[1] = {{.fd = fd_sig, .events = POLLIN}};
  while (1) {
    struct stat st;
    if (fstat(fd_data, &st) < 0)
      break;
    uint64_t available = (uint64_t)st.st_size;
    while (available >= current_pos + chunk_target) {
      uint64_t scan_end = current_pos + chunk_target;
      size_t scan_sz =
          (sizeof(tail_buf) < chunk_target) ? sizeof(tail_buf) : chunk_target;
      ssize_t n = pread(fd_data, tail_buf, scan_sz, scan_end - scan_sz);
      if (n > 0) {
        char *nl = memrchr(tail_buf, state[0].cfg_delim, n);
        if (nl) {
          uint64_t actual_end = (scan_end - scan_sz) + (nl - tail_buf) + 1;
          struct PhysPacket pp = {.off = current_pos,
                                  .len = actual_end - current_pos};
          if (robust_pipe_write(fd_pipe, &pp, sizeof(pp)) < 0)
            return EXECUTION_FAILURE;
          current_pos = actual_end;
          continue;
        }
      }
      struct PhysPacket pp = {.off = current_pos, .len = chunk_target};
      if (robust_pipe_write(fd_pipe, &pp, sizeof(pp)) < 0)
        return EXECUTION_FAILURE;
      current_pos += chunk_target;
    }

    // PHYSICS FIX: 10ms instead of 100ms stat fallback
    if (poll(pfds, 1, 10) > 0) {
      uint64_t v;
      if (sys_read(fd_sig, &v, 8) > 0) {
        // WORMHOLE FIX 5: Legacy Indexer EOF Race Shield
        // Ensure we process any final bytes written between our last stat and this signal.
        if (fstat(fd_data, &st) == 0) {
          uint64_t final_avail = (uint64_t)st.st_size;
          if (final_avail > current_pos) {
            struct PhysPacket pp = {.off = current_pos, .len = final_avail - current_pos};
            robust_pipe_write(fd_pipe, &pp, sizeof(pp));
          }
        }
        break;
      }
    }
  }
  return EXECUTION_SUCCESS;
}

static int ring_fetcher_main(int argc, char **argv) {
  if (!state || !g_state) return EXECUTION_FAILURE;
  if (argc < 6)
    return EXECUTION_FAILURE;
  int fd_pipe = atoi(argv[1]);
  int fd_global = atoi(argv[2]);
  int fd_local = atoi(argv[3]);
  int fd_local_sig = atoi(argv[4]);
  int fd_global_ack = atoi(argv[5]);
  int fd_token_in = (argc > 6) ? atoi(argv[6]) : -1;
  struct PhysPacket pp;
  while (1) {
    if (fd_token_in >= 0) {
      char t;
      if (sys_read(fd_token_in, &t, 1) <= 0)
        break;
    }
    if (robust_pipe_read(fd_pipe, &pp, sizeof(pp), true) != (ssize_t)sizeof(pp))
      break;
    loff_t off_in = (loff_t)pp.off;
    loff_t off_out = lseek(fd_local, 0, SEEK_END);
    ssize_t ret =
        copy_file_range(fd_global, &off_in, fd_local, &off_out, pp.len, 0);
    if (ret < 0) {
      char *buf = malloc(65536);
      if (!buf) goto skip_copy_fallback;
      uint64_t copied = 0;
      lseek(fd_global, pp.off, SEEK_SET);
      lseek(fd_local, 0, SEEK_END);
      while (copied < pp.len) {
        size_t to_read = (pp.len - copied > 65536) ? 65536 : (pp.len - copied);
        ssize_t r = sys_read(fd_global, buf, to_read);
        if (r <= 0) {
          break;
        }
        char *wptr = buf;
        ssize_t wleft = r;
        while (wleft > 0) {
          ssize_t w = sys_write(fd_local, wptr, wleft);
          if (w <= 0) {
            break;
          }
          wptr += w;
          wleft -= w;
        }
        copied += r;
      }
      free(buf);
      skip_copy_fallback: ;
    }
    uint64_t one = 1;
    sys_write(fd_local_sig, &one, 8);
    robust_pipe_write(fd_global_ack, &pp, sizeof(pp));
  }
  return EXECUTION_SUCCESS;
}

// ==============================================================================
// ZERO COPY INGEST (UMA / Flat Mode)
// ==============================================================================

static int ring_copy_main(int argc, char **argv) {
  if (argc < 2)
    return EXECUTION_FAILURE;
  int outfd = atoi(argv[1]);
  int infd = (argc == 3) ? atoi(argv[2]) : 0;
  size_t chunk = get_optimal_chunk_size();
  struct stat st;
  uint64_t oom_threshold = 134217728;
  long threshold_div = 128;
  const char *s_div = get_string_value("RING_INGEST_DIVISOR");
  if (s_div) {
    long v = atol(s_div);
    if (v > 0)
      threshold_div = v;
  }
  oom_threshold = get_effective_total_memory() / (uint64_t)threshold_div;
  uint64_t total_moved = 0;
  uint64_t next_check = 16 * 1024 * 1024;
  off_t off = 0;
  bool use_bounce = true;
  bool limit_reached_exit = false;

  if (g_explicit_pinning && g_logical_to_phys_map) {
    uint32_t target_phys = g_logical_to_phys_map[0];
    int mask_words = (target_phys / (sizeof(unsigned long) * 8)) + 1;
    unsigned long *nodemask = calloc(mask_words, sizeof(unsigned long));
    if (nodemask) {
      nodemask[target_phys / (sizeof(unsigned long) * 8)] |=
          (1UL << (target_phys % (sizeof(unsigned long) * 8)));
      syscall(__NR_set_mempolicy, MPOL_BIND, nodemask,
              mask_words * sizeof(unsigned long) * 8);
      free(nodemask);
    }
  }

  if (fstat(infd, &st) == 0) {
    if (S_ISFIFO(st.st_mode)) {
      fcntl(infd, F_SETPIPE_SZ, 1048576); // Expand pipe to 1MB
    }
    if (S_ISREG(st.st_mode) && st.st_size > 0) {
      while (off < st.st_size) {
        // EMERGENCY BYPASS: Check fire alarm before scanner_finished
        if (state && atomic_load_relaxed(&state[0].emergency_abort)) {
            limit_reached_exit = true;
            off = st.st_size;
            use_bounce = false;
            break;
        }
        if (state && state[0].cfg_limit > 0 && atomic_load_acquire(&state[0].scanner_finished)) {
            limit_reached_exit = true;
            off = st.st_size;
            use_bounce = false;
            break;
        }
        check_memory_pressure(&total_moved, &next_check, oom_threshold);
        loff_t current_off = off;
        size_t to_copy = (size_t)(st.st_size - off);
        if (to_copy > chunk)
          to_copy = chunk;
        size_t copied_in_chunk = 0;
        while (copied_in_chunk < to_copy) {
          if (state && atomic_load_acquire(&state[0].scanner_finished)) {
              limit_reached_exit = true;
              break;
          }
          ssize_t n = copy_file_range(infd, &current_off, outfd, NULL,
                                      to_copy - copied_in_chunk, 0);
          if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
              continue;
            if (errno == ENOSPC || errno == ENOMEM) {
              usleep(10000);
              continue;
            }
            if (errno == EXDEV || errno == EINVAL || errno == ENOSYS ||
                errno == EOPNOTSUPP)
              break;
            goto err_out;
          }
          if (n == 0)
            break;
          copied_in_chunk += n;
        }
        if (copied_in_chunk == 0 && (st.st_size - off > 0))
          break;
        off += copied_in_chunk;
        if (evfd_ingest_data >= 0) {
          uint64_t v = 1;
          sys_write(evfd_ingest_data, &v, 8);
        }
        total_moved += copied_in_chunk;
        if (state) atomic_store_relaxed(&state[0].uma_ingest_offset, total_moved);
      }
      while (off < st.st_size && !limit_reached_exit) {
        if (state && atomic_load_relaxed(&state[0].emergency_abort)) {
            limit_reached_exit = true;
            use_bounce = false;
            break;
        }
        if (state && state[0].cfg_limit > 0 && atomic_load_acquire(&state[0].scanner_finished)) {
            limit_reached_exit = true;
            use_bounce = false;
            break;
        }
        check_memory_pressure(&total_moved, &next_check, oom_threshold);
        ssize_t n = sendfile(outfd, infd, &off, chunk);
        if (n < 0) {
          if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            continue;
          if (errno == ENOSPC || errno == ENOMEM) {
            usleep(10000);
            continue;
          }
          break;
        }
        if (n == 0)
          break;
        if (evfd_ingest_data >= 0) {
          uint64_t v = 1;
          sys_write(evfd_ingest_data, &v, 8);
        }
        total_moved += n;
        if (state) atomic_store_relaxed(&state[0].uma_ingest_offset, total_moved);
      }
      if (off >= st.st_size)
        use_bounce = false;
    }
  }

  if (use_bounce && !limit_reached_exit) {
    char *bounce_buf = mmap(NULL, chunk, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (bounce_buf == MAP_FAILED)
      goto err_out;

    while (1) {
      // EMERGENCY BYPASS: Check fire alarm before scanner_finished
      if (state && atomic_load_relaxed(&state[0].emergency_abort)) break;
      /* W-REL5-D (D10): NULL-state guard consistency -- ring_copy_main
       * guarded `state` in some reads but dereferenced it unconditionally
       * in others (all state[0] reads in this function are now guarded;
       * a NULL state simply skips the limit/finished fast paths). */
      if (state && state[0].cfg_limit > 0 && atomic_load_acquire(&state[0].scanner_finished)) break;

      struct pollfd pfd_in = {.fd = infd, .events = POLLIN};
      int p_res = poll(&pfd_in, 1, 10);
      if (p_res <= 0) {
          if (p_res < 0 && errno != EINTR && errno != EAGAIN) break;
          if (state && atomic_load_acquire(&state[0].scanner_finished)) {
              limit_reached_exit = true;
              break;
          }
          continue;
      }

      if (!(pfd_in.revents & (POLLIN | POLLHUP | POLLERR))) {
          continue;
      }

      ssize_t r = read(infd, bounce_buf, chunk);
      if (r < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
          continue;
        goto err_out;
      }
      if (r == 0)
        break;

      size_t written = 0;
      bool inner_fatal = false;
      while (written < (size_t)r) {
        ssize_t w = write(outfd, bounce_buf + written, r - written);
        if (w <= 0) {
          if (w < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
              struct pollfd pfd_out = {.fd = outfd, .events = POLLOUT};
              int p_out_res = poll(&pfd_out, 1, 10);
              if (p_out_res < 0) {
                  if (errno == EINTR || errno == EAGAIN) continue;
                  if (errno == ENOMEM) {
                      usleep(10000); // Do NOT break on ENOMEM
                      continue;
                  }
                  inner_fatal = true; // Hard unrecoverable error
                  pull_fire_alarm_reason(2); // W-REL3/R15: mirror the
                  // NUMA twin (ring_numa_ingest_main) — without the
                  // alarm this path breaks to EOF + SUCCESS (silent
                  // partial input, exit 0); the alarm fails the run
                  // loudly downstream instead.
                  break;
              }
              if (state && atomic_load_acquire(&state[0].scanner_finished)) {
                 limit_reached_exit = true;
                 break;
              }
            } else {
              usleep(10);
            }
            continue;
          }
          if (w < 0 && (errno == ENOSPC || errno == ENOMEM)) {
            usleep(10000);
            continue;
          }
          goto err_out;
        }
        written += w;
      }
      if (limit_reached_exit || inner_fatal)
        break;

      if (evfd_ingest_data >= 0) {
        uint64_t v = 1;
        sys_write(evfd_ingest_data, &v, 8);
      }
      total_moved += written;
      if (state) atomic_store_relaxed(&state[0].uma_ingest_offset, total_moved);
      check_memory_pressure(&total_moved, &next_check, oom_threshold);
    }
    munmap(bounce_buf, chunk);
  }

  if (evfd_ingest_eof >= 0) {
    uint64_t val = 999999;
    sys_write(evfd_ingest_eof, &val, 8);
  }
  if (state) atomic_store_release(&state[0].ingest_complete, 1);
  if (g_explicit_pinning) {
    syscall(__NR_set_mempolicy, MPOL_DEFAULT, NULL, 0);
  }
  return EXECUTION_SUCCESS;

err_out:
  pull_fire_alarm_reason(2);
  if (evfd_ingest_eof >= 0) {
    uint64_t val = 999999;
    sys_write(evfd_ingest_eof, &val, 8);
  }
  if (state) atomic_store_release(&state[0].ingest_complete, 1);
  if (g_explicit_pinning) {
    syscall(__NR_set_mempolicy, MPOL_DEFAULT, NULL, 0);
  }
  return EXECUTION_FAILURE;
}

static int ring_signal_main(int argc, char **argv) {
  int fd = evfd_ingest_eof;
  if (argc >= 2)
    fd = atoi(argv[1]);
  uint64_t val = 1;
  SYS_CHK(write(fd, &val, 8));
  return EXECUTION_SUCCESS;
}

// Memory Reclamation (Entropy Export / Fallow):
// The `ring_fallow` thread continuously monitors which offsets have been
// universally processed and acknowledged across all workers. It then punches
// holes in the backing memfd via `fallocate(FALLOC_FL_PUNCH_HOLE)`. This frees
// physical memory back to the OS without breaking the absolute integer scale of
// the offset coordinates.
static int ring_fallow_main(int argc, char **argv) {
  if (argc < 3) return EXECUTION_FAILURE;
  int fd_in = atoi(argv[1]);
  int fd_file = atoi(argv[2]);
  bool dry_run = (argc > 3 && strcmp(argv[3], "dry") == 0);
  if (state) atomic_store_release(&state[0].fallow_active, 1);

  int heap_cap = 1024;
  int heap_sz = 0;
  struct IntervalNode *heap = malloc(heap_cap * sizeof(struct IntervalNode));
  if (!heap) return EXECUTION_FAILURE;
  uint64_t next_idx = 0;
  off_t last_punched = 0;

  /* W-REL6-4.10: 8-aligned base -- cast to struct IndexPacket below. */
  char pkt_buf[4096] __attribute__((aligned(8)));
  size_t buffered = 0;
  size_t pkt_sz = sizeof(struct IndexPacket);
  ssize_t n_read = 0;

  while (1) {
    n_read = robust_pipe_read(fd_in, pkt_buf + buffered, sizeof(pkt_buf) - buffered, false);
    if (n_read <= 0) break; // Workers dead or normal EOF
    buffered += n_read;

    size_t count = buffered / pkt_sz;
    struct IndexPacket *ops = (struct IndexPacket *)pkt_buf;

    for (size_t i = 0; i < count; i++) {
      struct IndexPacket *ip = &ops[i];
      if (ip->idx <= next_idx) {
        uint64_t new_end = ip->idx + ip->cnt;
        if (new_end > next_idx) next_idx = new_end;

        while (heap_sz > 0 && heap[0].s <= next_idx) {
          struct IntervalNode top;
          interval_heap_pop(heap, &heap_sz, &top);
          if (top.e > next_idx) next_idx = top.e;
        }

        if (state) atomic_store_release(&state[0].min_idx, next_idx);
        /* W-REL6-4.9: NULL-state guard (D10's class, missed here) --
         * without the ring there is no byte_limit to punch to. */
        if (state && !dry_run && next_idx > 0) {
          uint64_t byte_limit = state[0].end_ring[(next_idx - 1) & RING_MASK];
          if (g_state) g_state->fallow_horizon_bytes = byte_limit;
          off_t aligned = (off_t)((byte_limit / 4096ULL) * 4096ULL);
          if (aligned > last_punched) {
            /* W-REL6-4.3: checked punch -- advance only on success. */
            static unsigned _punch_fails = 0;
            if (fallocate_punch_checked(fd_file, last_punched,
                                        aligned - last_punched,
                                        &_punch_fails,
                                        "ring_fallow_main") == 0)
              last_punched = aligned;
          }
        }
      } else {
        interval_heap_push(&heap, &heap_sz, &heap_cap, ip->idx, ip->idx + ip->cnt);
      }
    }

    size_t consumed = count * pkt_sz;
    if (consumed < buffered) memmove(pkt_buf, pkt_buf + consumed, buffered - consumed);
    buffered -= consumed;
  }

  free(heap);
  if (state) atomic_store_release(&state[0].fallow_active, 0);

  // PHYSICS FIX: Only pull the fire alarm if Fallow died abnormally (e.g. SIGPIPE)
  // If it exited cleanly (n_read == 0), the pipeline completed successfully!
  if (n_read < 0) pull_fire_alarm();

  return EXECUTION_SUCCESS;
}

// ==============================================================================
// TRANSACTION ROLLBACK: Erase partial output from a corrupted batch
// ==============================================================================
static int ring_revert_output_main(int argc, char **argv) {
    if (argc < 2) return EXECUTION_FAILURE;
    int fd = atoi(argv[1]);
    if (fd >= 0) {
        /* W-REL5-D (D3): never grow a file by truncating -- copy the
         * recovery-path guards (S_ISREG, size >= target). A larger
         * last_ack_offset would otherwise zero-extend the file. */
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
            (uint64_t)st.st_size >= (uint64_t)last_ack_offset) {
            if (ftruncate(fd, last_ack_offset) == -1) return EXECUTION_FAILURE;
        }
        if (lseek(fd, last_ack_offset, SEEK_SET) == (off_t)-1) return EXECUTION_FAILURE;
    }
    return EXECUTION_SUCCESS;
}

// ==============================================================================
// ACK SYNC: Synchronize output offset for a fresh worker taking over a slot
// ==============================================================================
static int ring_ack_init_main(int argc, char **argv) {
    if (argc < 2) return EXECUTION_FAILURE;
    int fd = atoi(argv[1]);
    if (fd >= 0) {
        last_ack_offset = lseek(fd, 0, SEEK_CUR);
        /* W-REL5-D (D2 coherence): the ack path resets last_ack_offset
         * on fd change, so an init-sync must also adopt the fd (and its
         * mode) -- otherwise the first post-init ack sees a spurious
         * "change" and zeroes the just-synced offset, duplicating a
         * respawned generation's pre-existing output downstream
         * (caught by test_invariant_gate §6/§9). */
        ack_cached_target_fd = fd;
        struct stat st;
        ack_cached_mode =
            (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) ? 1 : 2;
    }
    /* W-PY29: one cursor lseek per worker startup (fresh or respawned).
     * Respawned generations append to a reused fd, so the cursor must
     * start at the live end — exactly what this existing sync point
     * already observes. */
    worker_txn_init_output_cursor(fd);
    return EXECUTION_SUCCESS;
}

// ==============================================================================
// ESCROW RECOVERY: Explicitly deposit a failed batch into the escrow channel
// ==============================================================================
static int ring_escrow_put_main(int argc, char **argv) {
    if (argc < 5) return EXECUTION_FAILURE;
    int node = atoi(argv[1]);
    uint64_t idx;
    if (argv[2][0] == '-' && argv[2][1] == '\0') idx = worker_last_idx;
    else idx = strtoull(argv[2], NULL, 10);

    uint64_t cnt;
    if (argv[3][0] == '-' && argv[3][1] == '\0') {
        if (worker_last_cnt == 0) return EXECUTION_SUCCESS; // batch already acked — nothing in flight
        cnt = worker_last_cnt;
    } else {
        cnt = strtoull(argv[3], NULL, 10);
        if (cnt == 0) return EXECUTION_SUCCESS;
    }
    uint32_t kills = (uint32_t)atoi(argv[4]);

    if (node < 0 || node >= (int)global_num_nodes) node = 0;

    struct EscrowPacket ep = { .idx = idx, .cnt = cnt, .num_kills = kills };

    if (fd_escrow_w && fd_escrow_w[node] >= 0) {
        if (robust_pipe_write(fd_escrow_w[node], &ep, sizeof(ep)) == sizeof(ep)) {
            // Signal workers to re-arm tl_drain_escrow on their next iteration.
            __atomic_store_n(&state[node].escrow_pending, 1, __ATOMIC_RELEASE);
            return EXECUTION_SUCCESS;
        }
        return EXECUTION_FAILURE;
    }
    return EXECUTION_SUCCESS;
}




static int ring_dump_resume_main(int argc, char **argv) {
    if (!g_state) return EXECUTION_FAILURE;

    // SEQLOCK READ PROTOCOL — reader side of the fence PAIR. The scanner's
    // is_resume block carries the full two-window rationale; the writer side
    // is TRACK_COMPLETED_BATCH in ring_order.
    //   ACQUIRE seq1 -> RELAXED data -> fence(ACQUIRE) -> ACQUIRE seq2,
    //   retry while odd or mismatched.
    // The fence is REQUIRED, not decorative: acquire semantics order later
    // operations but never the acquire load itself, so without it seq2 can be
    // satisfied before the data loads and a torn checkpoint (wrong horizon /
    // jagged ranges) is accepted at abort time — one generation later than the
    // scanner's window, same silent loss/duplication class.
    // Do NOT weaken the seq loads to RELAXED.
    uint32_t seq1, seq2;
    uint64_t snap_horizon, snap_bytes;
    uint32_t snap_count;
    struct IntervalNode snap_jagged[1024];

    do {
        seq1 = __atomic_load_n(&g_state->resume_seq, __ATOMIC_ACQUIRE);
        snap_horizon = __atomic_load_n(&g_state->resume_horizon, __ATOMIC_RELAXED);
        snap_bytes = __atomic_load_n(&g_state->resume_stdout_bytes, __ATOMIC_RELAXED);
        snap_count = __atomic_load_n(&g_state->resume_jagged_count, __ATOMIC_RELAXED);
        for (uint32_t i = 0; i < snap_count && i < 1024; i++) {
            snap_jagged[i].s = __atomic_load_n(&g_state->resume_jagged[i].s, __ATOMIC_RELAXED);
            snap_jagged[i].e = __atomic_load_n(&g_state->resume_jagged[i].e, __ATOMIC_RELAXED);
        }
        /* LoadLoad: pin the RELAXED data loads above this fence (reader-pair
         * window c). Load-bearing — do not delete. */
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        seq2 = __atomic_load_n(&g_state->resume_seq, __ATOMIC_ACQUIRE);
    } while (seq1 != seq2 || (seq1 & 1));

    if (argc >= 2 && strcmp(argv[1], "bytes") == 0) {
        printf("%llu\n", (unsigned long long)snap_bytes);
        return EXECUTION_SUCCESS;
    }

    uint64_t horiz = snap_horizon;
    if (horiz == 0 && g_state->fallow_horizon_bytes > 0) {
        horiz = g_state->fallow_horizon_bytes; // Fallback for -u mode!
    }

    printf("FORKRUN_RESUME_HORIZON=%llu\n", (unsigned long long)horiz);
    printf("FORKRUN_RESUME_STDOUT_BYTES=%llu\n", (unsigned long long)snap_bytes);

    // Sort the jagged edge
    /* W-REL6-4.12: clamp to the copied window. snap_count comes from
     * the shared ledger (torn/corrupt reads possible); the copy loop
     * above stops at 1024, but an unclamped n would qsort/copy past
     * snap_jagged into stack garbage and overflow collapsed[]. */
    int n = snap_count > 1024 ? 1024 : (int)snap_count;
    struct IntervalNode sorted[1024];
    for (int i = 0; i < n; i++) sorted[i] = snap_jagged[i];
    qsort(sorted, n, sizeof(struct IntervalNode), cmp_interval);

    // NEW: Collapse continuous/overlapping intervals
    struct IntervalNode collapsed[1024];
    int c_idx = 0;
    if (n > 0) {
        collapsed[0] = sorted[0];
        for (int i = 1; i < n; i++) {
            if (sorted[i].s <= collapsed[c_idx].e) { // Contiguous or overlapping
                if (sorted[i].e > collapsed[c_idx].e) {
                    collapsed[c_idx].e = sorted[i].e;
                }
            } else {
                c_idx++;
                collapsed[c_idx] = sorted[i];
            }
        }
        c_idx++; // Convert index to count
    }

    printf("FORKRUN_RESUME_JAGGED=(");
    for (int i = 0; i < c_idx; i++) {
        printf("\"%llu:%llu\" ", (unsigned long long)collapsed[i].s, (unsigned long long)collapsed[i].e);
    }
    printf(")\n");
    return EXECUTION_SUCCESS;
}

static int ring_set_resume_main(int argc, char **argv) {
    if (!g_state || argc < 2) return EXECUTION_FAILURE;
    g_state->is_resume_mode = 1;
    g_state->resume_horizon = strtoull(argv[1], NULL, 10);
    g_state->resume_jagged_count = 0;
    g_state->resume_stdout_bytes = 0;

    const char *env_bytes = getenv("FORKRUN_RESUME_STDOUT_BYTES");
    if (env_bytes) {
        g_state->resume_stdout_bytes = strtoull(env_bytes, NULL, 10);
    }

    int start_idx = 2;
    // New calling convention: ring_set_resume <horizon> <stdout_bytes> [jagged...]
    if (argc > 2 && strchr(argv[2], ':') == NULL) {
        if (!env_bytes) {
            g_state->resume_stdout_bytes = strtoull(argv[2], NULL, 10);
        }
        start_idx = 3;
    }

    for (int i = start_idx; i < argc && g_state->resume_jagged_count < 1024; i++) {
                char *colon = strchr(argv[i], ':');
        if (colon) {
            *colon = '\0';
            uint64_t s = strtoull(argv[i], NULL, 10);
            uint64_t e = strtoull(colon + 1, NULL, 10);
            if (e > s) {
                g_state->resume_jagged[g_state->resume_jagged_count].s = s;
                g_state->resume_jagged[g_state->resume_jagged_count].e = e;
                g_state->resume_jagged_count++;
            }
        }
    }
    qsort(g_state->resume_jagged, g_state->resume_jagged_count, sizeof(struct IntervalNode), cmp_interval);
    return EXECUTION_SUCCESS;
}

// Emergency Abort Trigger
static int ring_abort_main(int argc, char **argv) {
    (void)argc; (void)argv;
    pull_fire_alarm();
    return EXECUTION_SUCCESS;
}

// Query the abort reason so the Bash wrapper can decide whether to
// generate a checkpoint.  Returns 0 (unset), 1 (SIGPIPE / downstream
// close), or 2 (internal fault).
static int ring_abort_reason_main(int argc, char **argv) {
    if (!g_state) return EXECUTION_FAILURE;
    char buf[4];
    snprintf(buf, sizeof(buf), "%u",
             __atomic_load_n(&g_state->abort_reason, __ATOMIC_ACQUIRE));
    bind_var_or_array(argc >= 2 ? argv[1] : "REPLY", buf, 0);
    return EXECUTION_SUCCESS;
}

// ==============================================================================
// EVENT MULTIPLEXER (The "Death Pipe" Reactor)
// ==============================================================================
#ifndef element_forw
#define element_forw(a) ((a)->next)
#define element_index(a) ((a)->ind)
#define element_value(a) ((a)->value)
#endif

struct PollMeta {
    arrayind_t id;
    int type; // 0 = spawn, 1 = scanner, 2 = worker, 3 = trap_ack, 4 = indexer
};

static inline uint64_t get_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* W-REL5-D (D-SEGFIX): load "id:fd" pair lists into the poll set.
 *
 * bash 5.1's `struct array` keeps `head` at offset 24 (with an int
 * num_elements at 16); 5.2 moved `head` to 16 (num_elements int64 at 8).
 * Any arr->head/element_forw walk compiled from new headers therefore
 * misreads old bash: offset-16 yields the small int num_elements used as
 * a pointer, and the next hop faults reading NULL+0x11 -- a deterministic
 * SEGV in ring_poll on bash <=5.1 on the very first call (all helpers
 * drain fine; the reactor never reaches its first event). bind_*,
 * find_variable and get_string_value are exported and layout-stable since
 * 4.4, but none of them iterates arrays (subscripted
 * find_variable("name[i]") resolves NULL on every version -- probed on
 * 5.1.0 and 5.3). So the frontend flattens each fd array to an "id:fd"
 * word list ("${!arr[@]}" order, shell-side and version-proof) and this
 * parser consumes it. A malformed word stops the scan (fail-safe: the
 * tail is ignored, never a bad fd); the max_poll ceiling keeps its
 * documented drop-tail behavior (D5/F23b). */
static void ring_poll_load_list(const char *list, int type_val, int count_core,
                                struct pollfd *pfds, struct PollMeta *meta,
                                int *p_cnt, int *p_core_cnt, int max_poll)
{
    const char *p;
    if (!list || !*list)
        return;
    p = list;
    while (*p) {
        long id, fd;
        char *end;
        while (*p == ' ')
            p++;
        if (!*p)
            break;
        id = strtol(p, &end, 10);
        if (end == p || *end != ':')
            break;
        p = end + 1;
        fd = strtol(p, &end, 10);
        if (end == p)
            break;
        if (*p_cnt >= max_poll)
            break;
        pfds[*p_cnt].fd = (int)fd;
        pfds[*p_cnt].events = POLLHUP | POLLIN | POLLERR;
        meta[*p_cnt].id = (arrayind_t)id;
        meta[*p_cnt].type = type_val;
        (*p_cnt)++;
        if (count_core)
            (*p_core_cnt)++;
        p = end;
    }
}

static int ring_poll_main(int argc, char **argv) {
    if (argc < 4) return EXECUTION_FAILURE;
    int fd_spawn_r = atoi(argv[1]);
    /* D-SEGFIX: argv[2]/argv[3]/argv[6] are "id:fd" pair lists flattened
     * by the frontend (see ring_poll_load_list) -- never array names.
     * Walking bash ARRAY structs here segfaults on bash <=5.1. */
    const char *scan_pairs = argv[2];
    const char *work_pairs = argv[3];

    // Optional 4th arg: Per-worker timer command (+wID, -wID, -1)
    if (argc >= 5 && argv[4][0] != '\0') {
        const char *t_cmd = argv[4];
        if (t_cmd[0] == '+') {
            int wid = atoi(t_cmd + 1);
            if (wid >= 0 && wid < MAX_POLL_WORKERS) {
                g_worker_deadlines[wid] = get_mono_ms() + 3000ULL;
            }
        } else if (t_cmd[0] == '-') {
            if (strcmp(t_cmd, "-1") == 0) {
                memset(g_worker_deadlines, 0, sizeof(g_worker_deadlines));
            } else {
                int wid = atoi(t_cmd + 1);
                if (wid >= 0 && wid < MAX_POLL_WORKERS) {
                    g_worker_deadlines[wid] = 0;
                }
            }
        }
    }

    // Optional 5th arg: trap ack pipe
    int fd_trap_ack_r = (argc >= 6 && argv[5][0] != '\0') ? atoi(argv[5]) : -1;

    // Optional 6th arg: indexer-death pair list (preconditions gate, v1.3 §2.0).
    // When omitted the reactor behaves exactly as before (bash passes its
    // fd_indexer_death_r list; UMA/flat mode passes an empty/unset string).
    const char *indexer_pairs = (argc >= 7 && argv[6][0] != '\0') ? argv[6] : NULL;

    // Optional 7th arg: ingest-death pair list (WO-NUMA-DPL-INGEST-DEATH-
    // DETECTION-PARITY-1). When omitted the reactor behaves exactly as
    // before (old bash callers pass nothing here).
    const char *ingest_pairs = (argc >= 8 && argv[7][0] != '\0') ? argv[7] : NULL;

    int max_poll = 8192;
    struct pollfd *pfds = malloc(max_poll * sizeof(struct pollfd));
    if (!pfds) return EXECUTION_FAILURE;
    struct PollMeta *meta = malloc(max_poll * sizeof(struct PollMeta));
    if (!meta) { free(pfds); return EXECUTION_FAILURE; }

    int p_cnt = 0;
    int core_cnt = 0; // Tracks FDs that keep the loop alive

    // 1. Load the Spawn Pipe
    if (fd_spawn_r >= 0) {
        pfds[p_cnt].fd = fd_spawn_r;
        pfds[p_cnt].events = POLLIN;
        meta[p_cnt].id = -1;
        meta[p_cnt].type = 0;
        p_cnt++;
        core_cnt++;
    }

    // 2. Load the Trap Ack Pipe
    if (fd_trap_ack_r >= 0) {
        pfds[p_cnt].fd = fd_trap_ack_r;
        pfds[p_cnt].events = POLLIN;
        meta[p_cnt].id = -1;
        meta[p_cnt].type = 3;
        p_cnt++;
        // Do NOT increment core_cnt. Trap ack pipe alone shouldn't prevent shutdown.
    }

    // 3. Load Scanner and Worker Death Pipes (D-SEGFIX "id:fd" pair
    // lists -- never bash ARRAY structs; see ring_poll_load_list).
    ring_poll_load_list(scan_pairs, 1, 1, pfds, meta, &p_cnt, &core_cnt,
                        max_poll);
    ring_poll_load_list(work_pairs, 2, 1, pfds, meta, &p_cnt, &core_cnt,
                        max_poll);

    // 3b. Load Indexer Death Pipes (kernel-observable liveness; POLLHUP on
    // indexer SIGKILL/OOM). Not core_cnt: an indexer death reports via
    // INDEXER_DEATH -> ring_abort, it never keeps a drained loop alive.
    // (UMA/flat pipeline has no indexer_numa: empty list -> no-op.)
    // CEILING TIE (D5 / F23b): indexer entries draw on the SAME pfds/meta
    // budget as the spawn, trap-ack, scanner and worker entries — `max_poll`
    // (== FR_MAX_POLL_WORKERS) is ONE ceiling for all classes, and at extreme
    // @N oversubscription exceeding it drops death-watch coverage SILENTLY
    // (the `p_cnt >= max_poll` guard just breaks out). Any future bound
    // consolidation must treat these as a single budget, never as independent
    // per-class limits.
    if (indexer_pairs) {
        ring_poll_load_list(indexer_pairs, 4, 0, pfds, meta, &p_cnt,
                            &core_cnt, max_poll);
    }

    // 3c. Load Ingest Death Pipe (kernel-observable liveness; POLLHUP on
    // ingest SIGKILL/OOM). Not core_cnt, same treatment as indexer: an
    // ingest death reports via INGEST_DEATH, it never keeps a drained
    // loop alive. Draws on the same single max_poll ceiling (see 3b).
    if (ingest_pairs) {
        ring_poll_load_list(ingest_pairs, 5, 0, pfds, meta, &p_cnt,
                            &core_cnt, max_poll);
    }

    uint64_t g_poll_deadline_ms = 0;
    for (int w = 0; w < MAX_POLL_WORKERS; w++) {
        if (g_worker_deadlines[w] > 0) { g_poll_deadline_ms = g_worker_deadlines[w]; break; }
    }

    if (core_cnt == 0 && g_poll_deadline_ms == 0) {
        free(pfds); free(meta);
        return EXECUTION_FAILURE;
    }

    int r;
    do {
        if (state && atomic_load_relaxed(&state[0].emergency_abort)) {
            bind_variable("POLL_EVENT", "ABORT", 0);
            free(pfds); free(meta);
            return EXECUTION_SUCCESS;
        }

        uint64_t now_ms = get_mono_ms();
        uint64_t earliest_deadline = 0;
        int timed_out_wid = -1;

        for (int w = 0; w < MAX_POLL_WORKERS; w++) {
            if (g_worker_deadlines[w] > 0) {
                if (now_ms >= g_worker_deadlines[w]) {
                    timed_out_wid = w;
                    break;
                }
                if (earliest_deadline == 0 || g_worker_deadlines[w] < earliest_deadline) {
                    earliest_deadline = g_worker_deadlines[w];
                }
            }
        }

        if (timed_out_wid >= 0) {
            g_worker_deadlines[timed_out_wid] = 0;
            bind_variable("POLL_EVENT", "TIMEOUT", 0);
            char w_buf[32];
            snprintf(w_buf, sizeof(w_buf), "%d", timed_out_wid);
            bind_variable("POLL_ARG1", w_buf, 0);
            free(pfds); free(meta);
            return EXECUTION_SUCCESS;
        }

        int timeout_this_iter = 100;
        if (earliest_deadline > 0) {
            uint64_t remaining_ms = earliest_deadline - now_ms;
            timeout_this_iter = (remaining_ms < 100) ? (int)remaining_ms : 100;
            if (timeout_this_iter < 1) timeout_this_iter = 1;
        }

        r = poll(pfds, p_cnt, timeout_this_iter);
    } while (r == 0);

    if (r < 0) {
        free(pfds); free(meta);
        if (errno == EINTR) {
            bind_variable("POLL_EVENT", "IGNORE", 0);
            return EXECUTION_SUCCESS;
        }
        return EXECUTION_FAILURE;
    }

        // 4. Process the Events
    for (int i = 0; i < p_cnt; i++) {
        if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (meta[i].type == 0 || meta[i].type == 3) {
                // --- SPAWN or TRAP_ACK PIPE (1-byte robust read) ---
                char buf[64];
                int len = 0;
                bool eof = false;
                while (len < (int)sizeof(buf) - 1) {
                    char c;
                    ssize_t n = read(pfds[i].fd, &c, 1);
                    if (n > 0) {
                        if (c == '\n') break;
                        buf[len++] = c;
                    } else if (n == 0) {
                        eof = true;
                        break;
                    } else {
                        if (errno == EINTR) continue;
                        break; // EAGAIN or error
                    }
                }
                buf[len] = '\0';

                if (len > 0) {
                    if (meta[i].type == 0) {
                        char *colon = strchr(buf, ':');
                        int node = 0, count = 0;
                        if (colon) {
                            *colon = '\0';
                            node = atoi(buf);
                            count = atoi(colon + 1);
                        } else {
                            count = atoi(buf);
                        }
                        bind_variable("POLL_EVENT", "SPAWN", 0);
                        char arg_buf[32];
                        snprintf(arg_buf, sizeof(arg_buf), "%d", count);
                        bind_variable("POLL_ARG1", arg_buf, 0);
                        snprintf(arg_buf, sizeof(arg_buf), "%d", node);
                        bind_variable("POLL_ARG2", arg_buf, 0);
                    } else {
                        if (buf[0] != 'P') {
                            int ack_wid = atoi(buf);
                            if (ack_wid >= 0 && ack_wid < MAX_POLL_WORKERS) g_worker_deadlines[ack_wid] = 0;
                        }
                        bind_variable("POLL_EVENT", "TRAP_ACK", 0);
                        bind_variable("POLL_ARG1", buf, 0);
                    }
                    free(pfds); free(meta);
                    return EXECUTION_SUCCESS;
                } else if (eof || (pfds[i].revents & POLLHUP)) {
                    bind_variable("POLL_EVENT", "EOF", 0);
                    free(pfds); free(meta);
                    return EXECUTION_SUCCESS;
                } else {
                    bind_variable("POLL_EVENT", "IGNORE", 0);
                    free(pfds); free(meta);
                    return EXECUTION_SUCCESS;
                }
            } else {
                // --- DEATH PIPES (Scanner, Worker, Indexer, or Ingest) ---
                const char *ev = "WORKER_DEATH";
                if (meta[i].type == 1) ev = "SCAN_DEATH";
                else if (meta[i].type == 4) ev = "INDEXER_DEATH";
                else if (meta[i].type == 5) ev = "INGEST_DEATH";
                bind_variable("POLL_EVENT", ev, 0);
                char arg_buf[32];
                snprintf(arg_buf, sizeof(arg_buf), "%lld", (long long)meta[i].id);
                bind_variable("POLL_ARG1", arg_buf, 0);

                free(pfds); free(meta);
                return EXECUTION_SUCCESS;
            }
        }
    }

    bind_variable("POLL_EVENT", "IGNORE", 0);
    free(pfds); free(meta);
    return EXECUTION_SUCCESS;
}
#undef LOAD_ARRAY

static int ring_version_main(int argc, char **argv) {
  bool show_all = false;
  if (argc == 1) {
    printf("%s\n", FORKRUN_RING_VERSION);
    return EXECUTION_SUCCESS;
  }
  for (int i = 1; i < argc; i++) {
    const char *arg = argv[i];
    if (strcmp(arg, "-a") == 0 || strcmp(arg, "--all") == 0) {
      show_all = true;
      break;
    }
    if (strcmp(arg, "-t") == 0)
      printf("%s %s\n", __DATE__, __TIME__);
    else if (strcmp(arg, "-o") == 0)
      printf("%s\n", BUILD_OS);
    else if (strcmp(arg, "-m") == 0)
      printf("%s\n", BUILD_ARCH);
    else if (strcmp(arg, "-g") == 0)
      printf("%s\n", __VERSION__);
    else if (strcmp(arg, "-f") == 0)
      printf("%s\n", COMPILER_FLAGS);
    else if (strcmp(arg, "-h") == 0)
      printf("%s\n", GIT_HASH);
  }
  if (show_all) {
    printf("Version:  %s\n", FORKRUN_RING_VERSION);
    printf("Built:    %s %s\n", __DATE__, __TIME__);
    printf("OS:       %s\n", BUILD_OS);
    printf("Arch:     %s\n", BUILD_ARCH);
    printf("Compiler: %s\n", __VERSION__);
    printf("Flags:    %s\n", COMPILER_FLAGS);
    printf("Git Hash: %s\n", GIT_HASH);
  }
  return EXECUTION_SUCCESS;
}

// --- NEW FUNCTION: NUMA TELEMETRY ---
static int ring_numa_stats_main(int argc, char **argv) {
  (void)argc;
  (void)argv;
  if (!g_state || !state)
    return EXECUTION_FAILURE;

  uint64_t total_processed = 0;
  uint64_t total_stolen = 0;

  fprintf(
      stderr,
      "\n=================================================================\n");
  fprintf(stderr, "NUMA TELEMETRY (CHUNKS)\n");
  fprintf(
      stderr,
      "=================================================================\n");
  for (uint32_t n = 0; n < global_num_nodes; n++) {
    uint64_t assigned = atomic_load_relaxed(&state[n].stats_chunks_assigned);
    uint64_t processed = atomic_load_relaxed(&state[n].stats_chunks_processed);
    uint64_t i_stole = atomic_load_relaxed(&state[n].stats_chunks_i_stole);
    uint64_t stolen_from_me =
        atomic_load_relaxed(&state[n].stats_chunks_stolen_from_me);
    uint32_t phys = g_logical_to_phys_map ? g_logical_to_phys_map[n] : 0;

    total_processed += processed;
    total_stolen += i_stole;

    fprintf(stderr,
            "Node %u (Phys %u): %lu assigned | %lu processed | %lu I stole | "
            "%lu stolen from me\n",
            n, phys, assigned, processed, i_stole, stolen_from_me);
  }
  fprintf(
      stderr,
      "-----------------------------------------------------------------\n");
  double stolen_pct =
      total_processed > 0
          ? (100.0 * (double)total_stolen / (double)total_processed)
          : 0.0;
  fprintf(stderr, "Total Cross-Socket Traffic: %lu chunks (%.1f%%)\n",
          total_stolen, stolen_pct);
  fprintf(
      stderr,
      "=================================================================\n\n");

  return EXECUTION_SUCCESS;
}

#define DEFINE_DISPATCHER_X(name, func, usage, doc)                            \
  static int dispatch_##name(WORD_LIST *list) {                                \
    int argc;                                                                  \
    char **argv = make_builtin_argv(list, &argc);                              \
    int ret = EXECUTION_FAILURE;                                               \
    if (argv[0])                                                               \
      ret = func(argc, argv);                                                  \
    /* PHYSICS FIX: argv is allocated by Bash internals, MUST use xfree! */    \
    xfree(argv);                                                               \
    return ret;                                                                \
  }
FORKRUN_LOADABLES(DEFINE_DISPATCHER_X)
#undef DEFINE_DISPATCHER_X

#define DEFINE_STRUCT_X(name, func, usage, doc)                                \
  static char *name##_doc[] = {doc, usage, NULL};                              \
  struct builtin name##_struct = {                                             \
      #name, dispatch_##name, BUILTIN_ENABLED, name##_doc, usage, 0};
FORKRUN_LOADABLES(DEFINE_STRUCT_X)
#undef DEFINE_STRUCT_X

// ---------------------------------------------------------
// ring_call: Zero-Tax C Plugin Callback Execution
// ---------------------------------------------------------
// struct forkrun_ctx is NOT defined here — it comes from the frozen
// ring_loadables/forkrun_plugin.h (included at the top of this file).
// Hand-maintaining a second copy of a frozen ABI is exactly the drift
// pattern the v2 freeze and the single-source rule exist to prevent.
// What IS enforced here: the substrate<->plugin-ABI tie (both views of
// one coordinate system) and the frozen 128-byte layout.


/* Substrate<->plugin-ABI tie (v1.3 §2.1, N1 guard): both views of one
 * coordinate system, now provably consistent. Both headers are included
 * unconditionally above; the guards make the tie self-documenting and the
 * #error a tripwire against future reordering. */
#if defined(FORKRUN_PLUGIN_H) && defined(FORKRUN_SUBSTRATE_H)
typedef char fr_ctx_abi_minor_split_frozen[(FR_MINOR_BITS == 22) ? 1 : -1];
typedef char fr_ctx_state_major_holds_packed_majors[
    (sizeof(((fr_state_t *)0)->major) * 8 >= 64 - FR_MINOR_BITS) ? 1 : -1];
typedef char fr_ctx_state_minor_holds_packed_minors[
    (sizeof(((fr_state_t *)0)->minor) * 8 >= FR_MINOR_BITS) ? 1 : -1];
typedef char fr_ctx_engine_known_flags_matches_v2_grant_semantics[
    (ENGINE_KNOWN_FLAGS == FORKRUN_CTX_FLAG_RAW) ? 1 : -1];
typedef char fr_ctx_frozen_size_128_bytes[(sizeof(struct forkrun_ctx) == 128) ? 1 : -1];
/* W-STAGE1: the worker's claim out-param is the fr_state_t contract.
 * Per-FIELD width asserts (not whole-struct sizeof): WorkerBatchState
 * also carries the payload window (lines/offset/length), which fr_state_t
 * deliberately excludes (identity vs. Batch.data), so the structs can
 * never be the same size. What must never drift is the shared identity:
 * same names, same widths — the tripwire fires if either side grows a
 * field without the other. */
typedef char fr_state_wbs_batch_idx_aligned[
    (sizeof(((struct WorkerBatchState *)0)->batch_idx) == sizeof(((fr_state_t *)0)->batch_idx)) ? 1 : -1];
typedef char fr_state_wbs_major_aligned[
    (sizeof(((struct WorkerBatchState *)0)->major) == sizeof(((fr_state_t *)0)->major)) ? 1 : -1];
typedef char fr_state_wbs_minor_aligned[
    (sizeof(((struct WorkerBatchState *)0)->minor) == sizeof(((fr_state_t *)0)->minor)) ? 1 : -1];
typedef char fr_state_wbs_slots_aligned[
    (sizeof(((struct WorkerBatchState *)0)->slots) == sizeof(((fr_state_t *)0)->slots)) ? 1 : -1];
typedef char fr_state_wbs_num_kills_aligned[
    (sizeof(((struct WorkerBatchState *)0)->num_kills) == sizeof(((fr_state_t *)0)->num_kills)) ? 1 : -1];
typedef char fr_state_wbs_poisoned_aligned[
    (sizeof(((struct WorkerBatchState *)0)->poisoned) == sizeof(((fr_state_t *)0)->poisoned)) ? 1 : -1];
#else
#error "forkrun_ring.c: both forkrun_substrate.h and ring_loadables/forkrun_plugin.h must be included before the ctx tie asserts."
#endif

// Define the user's expected function signatures
typedef int (*forkrun_cb_t)(int argc, char **argv);
struct forkrun_ctx;
typedef int (*forkrun_cb_ctx_t)(int argc, char **argv, const struct forkrun_ctx *ctx);

// Cache the loaded plugin per-worker in Thread-Local Storage
static __thread void *tls_dl_handle = NULL;
static __thread forkrun_cb_t tls_callback = NULL;
static __thread forkrun_cb_ctx_t tls_callback_ctx = NULL;
static __thread int tls_use_ctx = 0;
static __thread unsigned tls_flags_granted = 0;
static __thread int tls_numa_enabled = 0;
static __thread struct forkrun_ctx tls_fctx;

/* v3.5.2 W-RAW: persistent MAP_SHARED view of the ingress memfd for raw
 * window delivery (FLAG_RAW). One mapping per worker, lives for the
 * worker's lifetime — never munmap'd per batch.
 *
 * Stability guarantee: the window [batch_offset, batch_offset +
 * batch_byte_length) is stable during the callback because (a) ingest is
 * append-only past the window's end, (b) tokenization never writes the
 * shared memfd (all tokenize paths use private pread buffers), and (c)
 * fallow punches holes only behind the acked contiguous prefix — this
 * batch is unacked, therefore its pages are intact. This is the same
 * guarantee the Python frontend's Batch.data relies on; the C tier
 * proves it first. */
static __thread void *tls_ingress_map = NULL;
static __thread size_t tls_ingress_map_len = 0;
static __thread int tls_ingress_fd = -1;

/* Ensure tls_ingress_map covers [batch_offset, batch_offset + batch_len).
 * First raw batch: mmap the ingress fd MAP_SHARED/PROT_READ at offset 0
 * with length = current file size. Later batches: if the window extends
 * past the current mapping, mremap to grow to max(need*2, file size).
 * Returns EXECUTION_SUCCESS on success (or when batch_len == 0 and no
 * mapping is strictly required), 254 on failure. */
static int ring_call_ensure_ingress_map(int fd, uint64_t batch_offset,
                                        size_t batch_len) {
    uint64_t need;
    if (__builtin_add_overflow(batch_offset, (uint64_t)batch_len, &need))
        return 254;
    if (need == 0)
        return EXECUTION_SUCCESS;
    if (tls_ingress_map && tls_ingress_fd == fd &&
        (uint64_t)tls_ingress_map_len >= need)
        return EXECUTION_SUCCESS;
    /* fd changed (should not happen — $fd_read is stable per worker — but
     * be safe): drop the stale mapping and start over. */
    if (tls_ingress_map && tls_ingress_fd != fd) {
        munmap(tls_ingress_map, tls_ingress_map_len);
        tls_ingress_map = NULL;
        tls_ingress_map_len = 0;
        tls_ingress_fd = -1;
    }
    struct stat st;
    size_t file_len = 0;
    if (fstat(fd, &st) == 0 && st.st_size > 0)
        file_len = (size_t)st.st_size;
    size_t target;
    if (!tls_ingress_map) {
        /* First raw batch: map the current file size (which covers this
         * batch — the scanner only publishes written bytes). */
        target = file_len;
        if ((uint64_t)target < need)
            target = (size_t)need;
        if (target == 0)
            return 254;
        void *p = mmap(NULL, target, PROT_READ, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED)
            return 254;
        tls_ingress_map = p;
        tls_ingress_map_len = target;
        tls_ingress_fd = fd;
        return EXECUTION_SUCCESS;
    }
    /* Grow path: new_len = max(need*2, file size), with overflow guard. */
    uint64_t doubled = need * 2;
    if (doubled < need)
        doubled = need; /* overflow: fall back to need */
    uint64_t want = doubled;
    if ((uint64_t)file_len > want)
        want = (uint64_t)file_len;
    if (want <= (uint64_t)tls_ingress_map_len)
        want = need; /* file shrank? still must cover need */
    if (want > (uint64_t)SIZE_MAX)
        return 254;
    target = (size_t)want;
    void *p = mremap(tls_ingress_map, tls_ingress_map_len, target,
                     MREMAP_MAYMOVE);
    if (p == MAP_FAILED)
        return 254;
    tls_ingress_map = p;
    tls_ingress_map_len = target;
    tls_ingress_fd = fd;
    return EXECUTION_SUCCESS;
}

/* Never close a keep fd while scrubbing (defensive: a variable pointing at
 * the ingress fd or the pipe write end must not nuke the child's lifeline). */
static void ring_call_close_scrub(int f, int keep_in, int keep_out) {
    if (f > 2 && f != keep_in && f != keep_out)
        close(f);
}

/* Feeder-child fd hygiene (fork-order mask-hazard class, v3.5.2 W-STDIN).
 *
 * Mechanism choice (documented per the work order): targeted close of the
 * three named hazard fds — no new bash protocol beyond FORKRUN_C_STDIN, no
 * /proc opens, no closefrom sweep. The two flat numbers come from shell
 * variables the worker already holds (FD_TRAP_ACK_W is exported at spawn;
 * fd_fallow_w is a worker-visible global); the worker death-pipe write end
 * arrives via FD_WORKER_W (exported per worker at spawn; D-SEGFIX: the old
 * fd_worker_w array walk misread bash <=5.1 -- see ring_poll_load_list).
 * Anything unresolvable is skipped best-effort.
 *
 * The child keeps ONLY the ingress fd and the pipe write end (plus 0,1,2,
 * which it never uses — it splices and _exits). Rationale for the three:
 * an orphaned feeder outliving a violent worker death must not hold the
 * death-pipe write end (would mask POLLHUP on fd_worker_r forever — the
 * child blocks in splice once the pipe fills with no reader), nor the
 * trap-ack/fallow write ends. The persistent-feeder alternative is
 * recorded in docs_port/ as deferred; fork-per-large-batch stands until
 * fork rate ever measurably matters. */
static void ring_call_scrub_feeder_child(int src_fd, int pipe_w, int pipe_r,
                                         int trap_fd, int fallow_fd) {
    /* Reader death must surface as an EPIPE return, never as a signal. */
    signal(SIGPIPE, SIG_IGN);

    /* Its copy of the pipe read end: the parent owns the reader side. */
    ring_call_close_scrub(pipe_r, src_fd, pipe_w);

    /* Flat hazard fds (worker-visible shell variables, pre-resolved to
     * ints above the fork -- see the fork site).
     * W-STAGE1: deliberately NOT fr_config_t -- frontend plumbing read in
     * the W-STDIN fork path (mode signaling / fd hygiene), not engine
     * configuration. The §2.1 taxonomy (mode signaling ≠ config) keeps
     * these as env reads; Python will signal its own way at Stage 4+. */
    if (trap_fd >= 0)
        ring_call_close_scrub(trap_fd, src_fd, pipe_w);
    if (fallow_fd >= 0)
        ring_call_close_scrub(fallow_fd, src_fd, pipe_w);

    /* Worker death-pipe write end for this worker.
     * W-REL5-D (D-SEGFIX): arrives via FD_WORKER_W (exported per worker by
     * spawn_worker). The previous find_variable("fd_worker_w")+arr->head
     * walk is the same 5.1-broken ARRAY-struct read as ring_poll (head
     * 24->16 in 5.1->5.2; subscripted find_variable("name[i]") resolves
     * NULL everywhere, so no in-engine array read can replace it).
     * getenv reads environ directly: valid post-fork with no bash API in
     * the child. W-STAGE1 taxonomy unchanged: frontend plumbing, not
     * engine config. */
    const char *s_ww = getenv("FD_WORKER_W");
    if (s_ww && s_ww[0])
        ring_call_close_scrub(atoi(s_ww), src_fd, pipe_w);
}

/* stdin tier setup for C plugins (v3.5.2 W-STDIN). Creates the feed pipe
 * (1MB request, actual granted capacity probed — same pattern as ring_pipe),
 * delivers the batch, and redirects fd 0 onto the pipe read end.
 *
 * Tier split (mirrors external -s): batches fitting the pipe (length + 4K
 * margin within granted capacity) are spliced synchronously with no fork;
 * larger batches fork a SIGCHLD-shielded feeder child that splices
 * concurrently while the parent runs the callback.
 *
 * Runs under the caller's SIGCHLD shield (the ring_exec pattern: block
 * around fork, own waitpid in teardown, restore after). On success,
 * publishes *saved_stdin (>= 0) and *feeder (-1 sync tier, child pid fork
 * tier) for ring_call_stdin_teardown. On failure, cleans up fully (pipe
 * ends closed, fd 0 restored if it was redirected) and returns 254. */
static int ring_call_stdin_setup(int fd, size_t length, int *saved_stdin,
                                 pid_t *feeder) {
    int pfd[2];
#if defined(O_CLOEXEC)
    if (pipe2(pfd, O_CLOEXEC) != 0)
        return 254;
#else
    if (pipe(pfd) != 0)
        return 254;
    fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
#endif

    /* W-REL6-4.13: fd-0 edge -- stdin (or stdout/stderr) closed on
     * entry lets pipe() hand out 0/1/2, and the dup2(pfd[0], 0) +
     * close(pfd[0]) choreography below then corrupts stdio (dup2(0,0)
     * no-op followed by close(0) destroying the pipe read end; a
     * pfd[1] of 1 splices into stdout). Move any stdio-colliding end
     * above 2, preserving CLOEXEC. */
    for (int _pi = 0; _pi < 2; _pi++) {
        if (pfd[_pi] <= 2) {
            int _nf = fcntl(pfd[_pi], F_DUPFD_CLOEXEC, 3);
            if (_nf < 0) {
                close(pfd[0]);
                close(pfd[1]);
                return 254;
            }
            close(pfd[_pi]);
            pfd[_pi] = _nf;
        }
    }

    /* Maximize the pipe buffer, then read back what the kernel granted. */
    fcntl(pfd[1], F_SETPIPE_SZ, 1048576);
    int pipe_cap = 65536;
    int granted = fcntl(pfd[1], F_GETPIPE_SZ);
    if (granted > 0)
        pipe_cap = granted;

    int small = (length == 0) ||
                ((uint64_t)length + 4096 <= (uint64_t)pipe_cap);

    if (small) {
        /* Synchronous feed: the whole batch fits with no reader present,
         * so splice cannot block and EPIPE is impossible (the read end is
         * held open here). No fork, no signals involved. */
        size_t written = 0;
        off_t offset = tls_batch_offset;
        while (written < length) {
            ssize_t s =
                splice(fd, &offset, pfd[1], NULL, length - written, 0);
            if (s < 0) {
                if (errno == EINTR)
                    continue;
                close(pfd[0]);
                close(pfd[1]);
                return 254;
            }
            if (s == 0) {
                /* Explicit-offset splice past memfd EOF: the claim names
                 * bytes that were never written — infrastructure fault. */
                close(pfd[0]);
                close(pfd[1]);
                return 254;
            }
            written += (size_t)s;
        }
        close(pfd[1]); /* EOF is now pending in the pipe. */
    } else {
        /* Forked concurrent feed (large batch): the child splices while
         * the parent runs the callback. Forked under the caller's SIGCHLD
         * shield so bash's reaper cannot steal the child (ring_exec rule:
         * never invent a new pattern; never kill on ECHILD -- a shielded,
         * unreaped pid cannot be recycled).
         * W-REL5-D (D15): resolve the scrub's shell-variable fds HERE,
         * above the fork. get_string_value between fork() and _exit()
         * with no exec runs bash internals in the child (allocator/locks
         * may be mid-flight); only async-signal-safe calls run post-fork
         * (signal/close/getenv/splice/_exit). The values cannot change
         * between here and the fork (straight-line code). fd-closing
         * behavior is untouched. */
        int scrub_trap_fd = -1, scrub_fallow_fd = -1;
        const char *s_trap_pre = get_string_value("FD_TRAP_ACK_W");
        if (s_trap_pre && s_trap_pre[0])
            scrub_trap_fd = atoi(s_trap_pre);
        const char *s_fallow_pre = get_string_value("fd_fallow_w");
        if (s_fallow_pre && s_fallow_pre[0])
            scrub_fallow_fd = atoi(s_fallow_pre);
        pid_t pid = fork();
        if (pid < 0) {
            close(pfd[0]);
            close(pfd[1]);
            return 254;
        }
        if (pid == 0) {
            /* Child: feed the pipe, then _exit -- never return into bash.
             * pfd[0] is closed by the scrub below (pipe_r). */
            ring_call_scrub_feeder_child(fd, pfd[1], pfd[0], scrub_trap_fd,
                                         scrub_fallow_fd);
            off_t offset = tls_batch_offset;
            size_t left = length;
            while (left > 0) {
                ssize_t s = splice(fd, &offset, pfd[1], NULL, left, 0);
                if (s < 0) {
                    if (errno == EINTR)
                        continue;
                    if (errno == EPIPE)
                        _exit(0); /* reader done (partial consumption). */
                    _exit(1);
                }
                if (s == 0)
                    _exit(2);
                left -= (size_t)s;
            }
            close(pfd[1]);
            _exit(0); /* all bytes fed — EOF now pending for the reader. */
        }
        /* Parent: */
        close(pfd[1]);
        *feeder = pid;
    }

    /* Redirect stdin onto the pipe read end (both tiers). */
    int saved = dup(0);
    if (saved < 0) {
        if (!small) {
            /* Callback can never run: drop the read end so the blocked
             * child EPIPE-exits, reap it (kill is safe — the shielded,
             * unreaped pid is necessarily still ours), and fail. */
            close(pfd[0]);
            kill(*feeder, SIGKILL);
            int st;
            while (waitpid(*feeder, &st, 0) == -1 && errno == EINTR)
                ;
            *feeder = -1;
        } else {
            close(pfd[0]);
        }
        return 254;
    }
    if (dup2(pfd[0], 0) < 0) {
        close(pfd[0]);
        if (!small) {
            kill(*feeder, SIGKILL);
            int st;
            while (waitpid(*feeder, &st, 0) == -1 && errno == EINTR)
                ;
            *feeder = -1;
        }
        close(saved);
        return 254;
    }
    close(pfd[0]);
    *saved_stdin = saved;
    if (small)
        *feeder = -1;
    return EXECUTION_SUCCESS;
}

/* stdin tier teardown (v3.5.2 W-STDIN). Restores fd 0, then reaps the feeder
 * (bounded: a short-reading callback already EPIPE-exited the child via the
 * closed read end; a draining callback finds it exited after feeding all).
 * Returns 1 when the feeder failed (non-zero exit, signal death, or lost),
 * 0 otherwise. A lost (ECHILD) child is failure, never silent success. */
static int ring_call_stdin_teardown(int saved_stdin, pid_t feeder) {
    /* W-REL5-D (D9): a failed fd-0 restore leaves fd 0 dangling (the
     * closed pipe end) for the rest of the worker's life. Fail the
     * batch for retry instead (the caller converts this to cb_ret = 1
     * with a warning when the plugin itself succeeded). */
    int restore_bad = 0;
    if (saved_stdin >= 0) {
        if (dup2(saved_stdin, 0) < 0)
            restore_bad = 1;
        close(saved_stdin);
    }
    if (feeder <= 0)
        return restore_bad;
    int status = 0;
    while (waitpid(feeder, &status, 0) == -1) {
        if (errno == EINTR)
            continue;
        return 1;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return restore_bad;
    return 1;
}

// ---------------------------------------------------------
// ring_call: Zero-Tax C Plugin Callback Execution
// ---------------------------------------------------------
// NOTE FOR PLUGIN AUTHORS:
// The `argv` array and the string pointers it contains are backed by
// Thread-Local Storage. They are ONLY valid for the duration of the
// function call. Do not store these pointers across batches!
static int ring_call_main(int argc, char **argv) {
    // Usage: ring_call <fd> <length> <delim> <plugin.so> <func_name>
    if (argc < 6) return EXECUTION_FAILURE;

    int fd = atoi(argv[1]);
    size_t length = (size_t)atoll(argv[2]);
    char delim = argv[3][0];
    const char *plugin_path = argv[4];
    const char *func_name = argv[5];
    int fixed_argc = argc - 6;

    // 1. Lazy-load the plugin (Only happens on the first batch for this worker)
    if (!tls_dl_handle) {
        tls_dl_handle = dlopen(plugin_path, RTLD_NOW | RTLD_LOCAL);
        if (!tls_dl_handle) {
            fprintf(stderr, "forkrun [ERROR]: dlopen failed: %s\n", dlerror());
            return EXECUTION_FAILURE;
        }

                int *has_ctx = (int *)dlsym(tls_dl_handle, "forkrun_use_ctx");
        unsigned req = has_ctx ? (unsigned)*has_ctx : 0;
        unsigned ver = req & FORKRUN_CTX_VERSION_MASK;
        if (ver == 1 || ver == 2) {
            tls_use_ctx = (int)ver;
            /* v3.5.2 W-RAW: raw requires v2 (v1 has no ctx window
             * channel). Mask grants to zero for v1; delivery stays argv. */
            if (ver >= 2) {
                tls_flags_granted = req & ENGINE_KNOWN_FLAGS;
            } else {
                tls_flags_granted = 0;
                if (req & FORKRUN_CTX_FLAG_RAW) {
                    fprintf(stderr, "forkrun [WARN]: plugin requests FLAG_RAW under dialect v1 "
                            "(ignored; use forkrun_use_ctx = 2 | FLAG_RAW)\n");
                }
            }
            tls_callback_ctx = (forkrun_cb_ctx_t)dlsym(tls_dl_handle, func_name);
            if (!tls_callback_ctx) {
                fprintf(stderr, "forkrun [ERROR]: dlsym failed: %s\n", dlerror());
                dlclose(tls_dl_handle);
                tls_dl_handle = NULL;
                return EXECUTION_FAILURE;
            }
            memset(&tls_fctx, 0, sizeof(tls_fctx));
            tls_fctx.version = ver;
            tls_fctx.struct_size = (uint32_t)sizeof(struct forkrun_ctx);
            /* W-STAGE1: worker identity from the worker-local config filled
             * at ring_worker inc (not per-call env conversion). Same values
             * the old get_string_value reads produced; unset keeps the old
             * 0 default via the fill's own fallback. */
            tls_fctx.worker_id = g_fr_config.ring_wid;
            tls_fctx.worker_incarn = (uint32_t)g_fr_config.ring_wincarn;
            tls_fctx.node_id = (uint32_t)(my_numa_node >= 0 ? my_numa_node : 0);
            tls_fctx.fd_in = fd;
            tls_fctx.delimiter = delim;
            tls_fctx.cfg_state[0] = cfg_state & 0xFF;         // cfg_w
            tls_fctx.cfg_state[1] = (cfg_state >> 8) & 0xFF;  // cfg_l
            tls_fctx.cfg_state[2] = (cfg_state >> 16) & 0xFF; // cfg_b
            tls_fctx.cfg_state[3] = (cfg_state >> 24) & 0xFF; // D2: Expose SH_STDIN and SH_BMODE
            tls_numa_enabled = (state && state[0].numa_enabled) ? 1 : 0;
        } else {
            tls_use_ctx = 0;
            tls_callback = (forkrun_cb_t)dlsym(tls_dl_handle, func_name);
            if (!tls_callback) {
                fprintf(stderr, "forkrun [ERROR]: dlsym failed: %s\n", dlerror());
                dlclose(tls_dl_handle);
                tls_dl_handle = NULL;
                return EXECUTION_FAILURE;
            }
        }
    }

    // 2. Load fixed command-line arguments into tls_argv (D1)
    if (tls_argv_cap < (size_t)(fixed_argc + 1024)) {
        tls_argv_cap = fixed_argc + 1024;
        char **new_argv = realloc(tls_argv, tls_argv_cap * sizeof(char *));
        if (!new_argv) return 254;
        tls_argv = new_argv;
    }
    for (int i = 0; i < fixed_argc; i++) {
        tls_argv[i] = argv[6 + i];
    }

    /* v3.5.2 dispatch precedence (RAW > stdin > argv, binding for W-STDIN):
     *   1. FLAG_RAW granted (v2 only) -> raw window delivery (below).
     *   2. stdin-mode signal (FORKRUN_C_STDIN=1, no RAW grant) -> stdin feed.
     *   3. else -> argv tokenize (existing path).
     * Raw overrides everything: argv tokenization, stdin delivery, the
     * user's -s/-b flags. The plugin's ABI opt-in is authoritative over
     * the user's CLI presentation choice. */
    int is_raw =
        (tls_use_ctx >= 2) && ((tls_flags_granted & FORKRUN_CTX_FLAG_RAW) != 0);
    /* Arm 2 (W-STDIN): stdin delivery. FORKRUN_C_STDIN is the ambient mode
     * signal the bash JIT exports for -C + (-s | -b); ring_call's CLI
     * surface is frozen, so the mode rides the environment instead.
     * W-STAGE1: deliberately NOT fr_config_t — a per-invocation mode
     * signal from the frontend, not worker configuration (boundary
     * taxonomy: mode signaling ≠ config). Python sets its own equivalent
     * at Stage 4+; the env read stays. */
    int c_stdin_mode = 0;
    if (!is_raw) {
        const char *s_stdin = get_string_value("FORKRUN_C_STDIN");
        if (s_stdin && strcmp(s_stdin, "1") == 0)
            c_stdin_mode = 1;
    }

    // 3. Tokenize the batch directly into tls_argv (starting at fixed_argc),
    //    unless RAW/stdin delivery skips tokenization entirely.
    size_t batch_argc = 0;
    if (is_raw) {
        /* RAW delivery: borrowed window, zero-copy, no tokenization.
         * Skip do_tokenize entirely. argv = fixed args only. */
        tls_argv[fixed_argc] = NULL; /* argc = fixed_argc, argv valid but empty of batch data */
    } else if (c_stdin_mode) {
        /* STDIN delivery: the batch travels on fd 0 (EOF-terminated byte
         * stream); argv = fixed args only, no batch data in argv. */
        tls_argv[fixed_argc] = NULL;
    } else {
        int ret = do_tokenize(fd, length, tls_batch_offset, delim, NULL, fixed_argc, &batch_argc);
        if (ret != EXECUTION_SUCCESS) return ret;

        // 4. Ensure capacity and terminate argv array
        if (fixed_argc + batch_argc + 1 > tls_argv_cap) {
            tls_argv_cap = fixed_argc + batch_argc + 1024;
            char **new_argv = realloc(tls_argv, tls_argv_cap * sizeof(char *));
            if (!new_argv) return 254;
            tls_argv = new_argv;
        }
        tls_argv[fixed_argc + batch_argc] = NULL;
    }

    // 5. THE ZERO-TAX UTOPIA: Execute the user's C code natively!

    // PHYSICS FIX: Shield the C-Plugin against Bash's SIGCHLD reaper
    // (the ring_exec pattern, verbatim: block around fork, own waitpid,
    // restore after — the stdin feeder fork lives under this shield too).
    sigset_t set, oset;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, &oset);

    /* Stdin tier setup (pipe + sync/forked feed + fd 0 redirect). The forked
     * tier forks here, under the shield. */
    int saved_stdin = -1;
    pid_t feeder_pid = -1;
    int stdin_rc = EXECUTION_SUCCESS;
    if (c_stdin_mode)
        stdin_rc = ring_call_stdin_setup(fd, length, &saved_stdin, &feeder_pid);

    int cb_ret;
    if (stdin_rc != EXECUTION_SUCCESS) {
        cb_ret = stdin_rc;
    } else if (tls_use_ctx) {
        tls_fctx.version = (uint32_t)tls_use_ctx;
        tls_fctx.batch_index = worker_last_idx;
        tls_fctx.batch_offset = (uint64_t)tls_batch_offset;
        tls_fctx.num_kills = worker_last_num_kills;
        tls_fctx.batch_byte_length = (uint64_t)length;
        tls_fctx.batch_lines = tls_batch_lines;
        tls_fctx.flags_granted = (tls_use_ctx >= 2) ? tls_flags_granted : 0;
        if (is_raw) {
            /* Lifetime contract: ctx->data (reserved[0]) is borrowed:
             * valid for the duration of the callback only. The pointer's
             * ADDRESS is not stable across calls (the engine may remap
             * as the stream grows); only offset+length identity is stable.
             * fd_in remains populated for plugins that prefer pread. */
            tls_fctx.fd_in = fd;
            if (length == 0) {
                tls_fctx.reserved[0] = 0;
            } else {
                int map_ret = ring_call_ensure_ingress_map(
                    fd, (uint64_t)tls_batch_offset, length);
                if (map_ret != EXECUTION_SUCCESS) {
                    sigprocmask(SIG_SETMASK, &oset, NULL);
                    return map_ret;
                }
                const void *data = (const char *)tls_ingress_map +
                                   (uint64_t)tls_batch_offset;
                tls_fctx.reserved[0] = (uint64_t)(uintptr_t)data;
            }
            /* reserved[1..5] stay zero (memset at dlopen; never written). */
        } else {
            /* Registry rule: extension fields are populated only when
             * the flag is granted, zero otherwise. */
            tls_fctx.reserved[0] = 0;
        }
        if (tls_numa_enabled) {
            if (tls_use_ctx == 2) {
                uint32_t actual_minor = worker_last_minor & FR_MINOR_MASK;
                tls_fctx.numa_batch_id = FR_PACK_KEY(worker_last_major, actual_minor);
            } else {
                tls_fctx.numa_major = (uint32_t)worker_last_major;
                tls_fctx.numa_minor = worker_last_minor;
            }
                } else {
            if (tls_use_ctx == 2) {
                /* C2-fix: derive UMA numa_batch_id from authoritative 64-bit claim index */
                tls_fctx.numa_batch_id =
                    FR_PACK_KEY(worker_last_idx >> FR_MINOR_BITS, worker_last_idx & FR_MINOR_MASK);
            } else {
                tls_fctx.numa_major = 0;
                tls_fctx.numa_minor = worker_last_minor;
            }
        }
        cb_ret = tls_callback_ctx((int)(fixed_argc + batch_argc), tls_argv, &tls_fctx);
    } else {
        cb_ret = tls_callback((int)(fixed_argc + batch_argc), tls_argv);
    }

    /* Stdin tier teardown: restore fd 0, reap the feeder (bounded — a
     * short-reading callback already EPIPE-exited it). All failure
     * semantics come from process lifecycle: feeder death reads as EOF to
     * the plugin, so a length-checking plugin fails the batch itself via
     * its return code; if it returned 0 despite a dead feeder, fail here
     * rather than risk short output with rc 0. A partial consumer (EPIPE
     * _exit(0)) is never flagged. */
    if (c_stdin_mode && stdin_rc == EXECUTION_SUCCESS) {
        int feeder_bad = ring_call_stdin_teardown(saved_stdin, feeder_pid);
        if (feeder_bad && cb_ret == 0) {
            fprintf(stderr,
                    "forkrun [WARN]: C stdin feeder failed mid-batch; "
                    "failing batch for retry\n");
            cb_ret = 1;
        }
    }

    sigprocmask(SIG_SETMASK, &oset, NULL);

    // If the plugin returns 0, it's a success. Otherwise, pass the failure code back.
    if (cb_ret == 0) return EXECUTION_SUCCESS;
    int truncated = cb_ret & 0xFF;
    return (truncated == 0) ? 1 : truncated;
}

static int ring_list_main(int argc, char **argv) {
  if (argc >= 2) {
    const char *var_name = argv[1];
    SHELL_VAR *v = find_variable(var_name);
    if (v && !array_p(v)) {
      unbind_variable(var_name);
      v = NULL;
    }
    if (!v)
      v = make_new_array_variable((char *)var_name);
    if (!v)
      return EXECUTION_FAILURE;
    int i = 0;
#define ADD_TO_ARR(name, ...)                                                  \
  if (strcmp(#name, "ring_list") != 0)                                         \
    bind_array_element(v, i++, #name, 0);
    FORKRUN_LOADABLES(ADD_TO_ARR)
#undef ADD_TO_ARR
  } else {
#define PRINT_NAME(name, ...)                                                  \
  if (strcmp(#name, "ring_list") != 0)                                         \
    printf("%s\n", #name);
    FORKRUN_LOADABLES(PRINT_NAME)
#undef PRINT_NAME
  }
  return EXECUTION_SUCCESS;
}

// ==============================================================================
// 9. LIVE TELEMETRY DASHBOARD (TUI)
// ==============================================================================
#include <sys/ioctl.h>
#include <termios.h>

static volatile sig_atomic_t tui_exit = 0;
static void tui_sig_handler(int sig) {
    (void)sig;
    tui_exit = 1;
}

static void format_commas(uint64_t n, char *out) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%llu", (unsigned long long)n);
    int len = strlen(buf);
    int out_idx = 0;
    for (int i = 0; i < len; i++) {
        if (i > 0 && (len - i) % 3 == 0) out[out_idx++] = ',';
        out[out_idx++] = buf[i];
    }
    out[out_idx] = '\0';
}

static void format_bytes(double bytes, char *out) {
    if (bytes >= 1073741824.0)      snprintf(out, 32, "%.1f GB", bytes / 1073741824.0);
    else if (bytes >= 1048576.0)    snprintf(out, 32, "%.1f MB", bytes / 1048576.0);
    else if (bytes >= 1024.0)       snprintf(out, 32, "%.1f KB", bytes / 1024.0);
    else                            snprintf(out, 32, "%.0f B",  bytes);
}

static void format_rate(double rate, const char *suffix, char *out) {
    if (rate >= 1e9)        snprintf(out, 32, "%.1f B %s", rate / 1e9,  suffix);
    else if (rate >= 1e6)   snprintf(out, 32, "%.1f M %s", rate / 1e6,  suffix);
    else if (rate >= 1e3)   snprintf(out, 32, "%.1f K %s", rate / 1e3,  suffix);
    else                    snprintf(out, 32, "%.0f %s",   rate,         suffix);
}

static void format_bw(double bytes_ps, char *out) {
    if (bytes_ps >= 1073741824.0)      snprintf(out, 32, "%.1f GB/s", bytes_ps / 1073741824.0);
    else if (bytes_ps >= 1048576.0)    snprintf(out, 32, "%.1f MB/s", bytes_ps / 1048576.0);
    else if (bytes_ps >= 1024.0)       snprintf(out, 32, "%.1f KB/s", bytes_ps / 1024.0);
    else                               snprintf(out, 32, "%.0f B/s",  bytes_ps);
}

static void tui_print_sep(FILE *tty, const char *title) {
    fprintf(tty, "\033[1;34m\xe2\x94\x9c\xe2\x94\x80 \033[1;33m%s \033[1;34m", title);
    int title_len = (int)strlen(title);
    // 1(├) + 1(─) + 1(space) + title_len + 1(space) + N(─) + 1(┤) = 80
    for (int i = 0; i < 75 - title_len; i++) fputs("\xe2\x94\x80", tty);
    fprintf(tty, "\xe2\x94\xa4\033[0m\n");
}

static int tui_get_node_cpus(int phys_node, uint8_t *cpu_map, int max_cpus) {
    char path[256];
    snprintf(path, sizeof(path), "/sys/devices/system/node/node%d/cpulist", phys_node);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    char buf[1024] = {0};
    ssize_t n = sys_read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;

    char *p = buf;
    while (*p) {
        while (*p && !isdigit((unsigned char)*p)) p++;
        if (!*p) break;
        int start = strtol(p, &p, 10);
        int end = start;
        if (*p == '-') {
            p++;
            end = strtol(p, &p, 10);
        }
        int limit = end < max_cpus ? end : max_cpus - 1;
        for (int i = start; i <= limit; i++) {
            if (i >= 0) cpu_map[i] = 1;
        }
        while (*p && *p != ',' && *p != '\n') p++;
    }
    return 0;
}

static int ring_tui_main(int argc, char **argv) {
    if (!g_state || !state) return EXECUTION_FAILURE;

    uint64_t expected_total_bytes = 0;
    if (argc > 1) expected_total_bytes = strtoull(argv[1], NULL, 10);
    const char *order_mode_str = (argc > 2) ? argv[2] : "Ordered";
    const char *cmd_str = (argc > 3) ? argv[3] : "";

    int tty_fd = open("/dev/tty", O_WRONLY);
    if (tty_fd < 0) return EXECUTION_FAILURE;
    FILE *tty = fdopen(tty_fd, "w");
    if (!tty) { close(tty_fd); return EXECUTION_FAILURE; }

    // --- CPU Tracker State (alloc before touching terminal) ---
    struct CpuStat {
        uint64_t active;
        uint64_t total;
    };
    struct CpuStat prev_cpu[1024];
    memset(prev_cpu, 0, sizeof(prev_cpu));

    uint8_t (*node_cpu_map)[1024] = calloc(1024, sizeof(*node_cpu_map));
    if (!node_cpu_map) {
        fclose(tty);
        return EXECUTION_FAILURE;
    }

    struct sigaction sa, old_int, old_term;
    sa.sa_handler = tui_sig_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT,  &sa, &old_int);
    sigaction(SIGTERM, &sa, &old_term);

    fprintf(tty, "\033[?1049h\033[?25l"); // Alt screen, hide cursor

    uint64_t start_time = get_us_time();
    uint64_t last_time  = start_time;
    uint64_t last_lines = 0, last_bytes = 0, last_batches = 0;
    int cpus_per_node[1024];
    memset(cpus_per_node, 0, sizeof(cpus_per_node));

    // Map physical CPU cores to their NUMA nodes for localized utilization tracking
    if (global_num_nodes <= 1024) {
        for (uint32_t i = 0; i < global_num_nodes; i++) {
            uint32_t phys = g_logical_to_phys_map ? g_logical_to_phys_map[i] : 0;
            if (tui_get_node_cpus(phys, node_cpu_map[i], 1024) == 0) {
                for (int c = 0; c < 1024; c++) {
                    if (node_cpu_map[i][c]) cpus_per_node[i]++;
                }
            }
        }
    }

    char str_throughput[32], str_bandwidth[32], str_batch_rate[32];
    char str_fallowed[32],   str_in_use[96],    str_total[32];
    char str_finished[32],   str_remaining[48];

    while (!tui_exit && !atomic_load_relaxed(&state[0].emergency_abort)) {
        uint64_t now       = get_us_time();
        double   delta_sec = (now - last_time) / 1000000.0;
        if (delta_sec < 0.001) delta_sec = 0.001;

        bool is_numa = state[0].numa_enabled;
        bool is_eof = is_numa ?
            (atomic_load_acquire(&g_state->ingest_eof_idx) != ~(uint64_t)0) :
            atomic_load_acquire(&state[0].ingest_complete);

        // cur_lines  = lines scanned (from scanner, for throughput display)
        // cur_batches = lines consumed by workers (proxy for completed batch count)
        uint64_t cur_lines = 0, cur_batches = 0;
        int      total_q   = 0, total_escrow = 0;
        for (uint32_t i = 0; i < global_num_nodes; i++) {
            cur_lines   += atomic_load_relaxed(&state[i].total_lines_scanned);
            cur_batches += atomic_load_relaxed(&state[i].total_lines_consumed);

            uint64_t head = atomic_load_relaxed(&state[i].chunk_queue_head);
            uint64_t tail = atomic_load_relaxed(&state[i].chunk_queue_tail);
            total_q      += (head > tail) ? (int)(head - tail) : 0;
            total_escrow += atomic_load_relaxed(&state[i].escrow_pending);
        }

        // Memory footprint: fallowed = reclaimed, read_offset = consumed by workers,
        // ingest_off = total bytes written into the memfd so far (NUMA) or
        // total bytes read from stdin so far (UMA).
        uint64_t fallowed    = g_state->fallow_horizon_bytes;

        uint64_t read_offset = 0;
        for (uint32_t i = 0; i < global_num_nodes; i++) {
            uint64_t r_idx = atomic_load_relaxed(&state[i].read_idx);
            uint64_t w_idx = atomic_load_relaxed(&state[i].write_idx);
            uint64_t safe_idx = (r_idx > w_idx) ? w_idx : r_idx;
            if (safe_idx > 0) {
                uint64_t off = state[i].end_ring[(safe_idx - 1) & RING_MASK];
                if (off > read_offset) read_offset = off;
            }
        }

        uint64_t ingest_off  = 0;

        if (is_numa) {
            uint64_t current_pub = atomic_load_relaxed(&g_state->ingest_publish_idx);
            if (current_pub > 0) {
                ingest_off = g_state->meta_ring[(current_pub - 1) & META_RING_MASK].raw_offset +
                             g_state->meta_ring[(current_pub - 1) & META_RING_MASK].raw_length;
            }
        } else {
            ingest_off = atomic_load_relaxed(&state[0].uma_ingest_offset);
        }

        // Sanity clamps for out-of-order atomics
        if (read_offset < fallowed)    read_offset = fallowed;
        if (ingest_off  < read_offset) ingest_off  = read_offset;

        double lines_ps   = (cur_lines   > last_lines)   ? (cur_lines   - last_lines)   / delta_sec : 0;
        double bytes_ps   = (read_offset > last_bytes)   ? (read_offset - last_bytes)   / delta_sec : 0;
        double batches_ps = (cur_batches > last_batches) ? (cur_batches - last_batches) / delta_sec : 0;

        bool is_byte_mode = state[0].mode_byte;

        if (is_byte_mode) {
            snprintf(str_throughput, sizeof(str_throughput), "N/A lines/s");
        } else {
            format_rate(lines_ps,   "lines/s", str_throughput);
        }
        format_bw(bytes_ps, str_bandwidth);
        format_commas((uint64_t)batches_ps, str_batch_rate);
        snprintf(str_batch_rate + strlen(str_batch_rate),
                 (int)(32 - strlen(str_batch_rate)), " batches/s");

        uint64_t elapsed_sec   = (now - start_time) / 1000000;
        uint64_t active_bytes  = read_offset - fallowed;
        uint64_t waiting_bytes = ingest_off - read_offset; // ingested but not yet consumed

        /* W-REL5-D (D6): format_bytes hardcodes a 32-byte snprintf
         * bound -- these holders must be 32, not 16 (a %.0f B render of
         * a huge double exceeds 16). Not currently reachable with huge
         * values, but a stack-smash landmine all the same. */
        char b_f[32], b_a[32], b_w[32];
        format_bytes((double)fallowed,       b_f);
        format_bytes((double)active_bytes,   b_a);
        format_bytes((double)waiting_bytes,  b_w);
        format_bytes((double)ingest_off,     str_total);

        char total_label[48];
        snprintf(total_label, sizeof(total_label), "%s Total", str_total);
        snprintf(str_fallowed, sizeof(str_fallowed), "%s Freed", b_f);

        char b_inuse[32];
        format_bytes((double)(active_bytes + waiting_bytes), b_inuse);
        snprintf(str_in_use, sizeof(str_in_use),
                 "%s In Use (%s Act, %s Wait)", b_inuse, b_a, b_w);

        // Progress & ETA
        double progress_pct = 0.0;
        char   str_eta[32]  = "--:--:--";
        if (expected_total_bytes > 0 && ingest_off > 0) {
            progress_pct = ((double)read_offset / expected_total_bytes) * 100.0;
            if (progress_pct > 100.0) progress_pct = 100.0;
            if (bytes_ps > 0) {
                uint64_t eta_sec = (uint64_t)((expected_total_bytes - read_offset) / bytes_ps);
                snprintf(str_eta, sizeof(str_eta), "%02llu:%02llu:%02llu",
                         (unsigned long long)(eta_sec / 3600),
                         (unsigned long long)((eta_sec % 3600) / 60),
                         (unsigned long long)(eta_sec % 60));
            }
        }
        int p_filled = (int)((progress_pct / 100.0) * 46);

        // Read raw Hardware CPU stats from /proc/stat
        struct CpuStat cur_cpu[1024];
        memset(cur_cpu, 0, sizeof(cur_cpu));
        int max_cpu_seen = -1;

        int stat_fd = open("/proc/stat", O_RDONLY);
        if (stat_fd >= 0) {
            size_t stat_buf_sz = 131072; // 128KB easily supports 1024+ CPUs
            char *stat_buf = malloc(stat_buf_sz);
            if (stat_buf) {
                size_t total_read = 0;
                while (total_read < stat_buf_sz - 1) {
                    ssize_t n = sys_read(stat_fd, stat_buf + total_read, stat_buf_sz - 1 - total_read);
                    if (n <= 0) break;
                    total_read += n;
                }
                stat_buf[total_read] = '\0';

                char *line = stat_buf;
                while (line && *line) {
                    if (strncmp(line, "cpu", 3) == 0 && isdigit((unsigned char)line[3])) {
                        int cpu_id = atoi(line + 3);
                        if (cpu_id >= 0 && cpu_id < 1024) {
                            if (cpu_id > max_cpu_seen) max_cpu_seen = cpu_id;
                            unsigned long long user = 0, nice = 0, sys = 0, idle = 0;
                            unsigned long long iowait = 0, irq = 0, softirq = 0, steal = 0;
                            char *p = line;
                            while (*p && !isspace((unsigned char)*p)) p++;
                            sscanf(p, "%llu %llu %llu %llu %llu %llu %llu %llu",
                                   &user, &nice, &sys, &idle, &iowait, &irq, &softirq, &steal);
                            cur_cpu[cpu_id].active = (uint64_t)(user + nice + sys + irq + softirq + steal);
                            cur_cpu[cpu_id].total  = cur_cpu[cpu_id].active + (uint64_t)(idle + iowait);
                        }
                    }
                    line = strchr(line, '\n');
                    if (line) line++;
                }
                free(stat_buf);
            }
            close(stat_fd);
        }

        bool is_io_bound = false;
        bool is_scanner_bound = false;
        for (uint32_t i = 0; i < global_num_nodes; i++) {
            uint64_t w = atomic_load_relaxed(&state[i].active_workers);
            uint64_t thresh = (w + DAMPING_OFFSET >= 3) ? (w + DAMPING_OFFSET - 3) : 0;
            uint64_t st = atomic_load_relaxed(&state[i].current_stall_meter);
            uint64_t sv = atomic_load_relaxed(&state[i].current_starve_meter);
            if (st >= thresh) {
                if (sv >= thresh) is_io_bound = true;
                else is_scanner_bound = true;
            }
        }

        const char *bottleneck = "NONE";
        if (atomic_load_relaxed(&g_state->resume_jagged_count) > 500) {
            bottleneck = "Output-Bound";
        } else if (!is_eof) {
            // Strictly require an empty wait buffer to declare IO starvation
            if (total_q == 0 && waiting_bytes < 65536 && is_io_bound) {
                bottleneck = "IO-Bound";
            } else if (is_scanner_bound) {
                bottleneck = "Scanner-Bound";
            }
        }

        // ================= RENDERING =================
        // tui_print_sep computes separator fill dynamically from the title
        // length, so every horizontal rule lands flush at column 80
        // regardless of section-title length.
        char mode_str[32];
        if (is_numa) snprintf(mode_str, sizeof(mode_str), "NUMA (%u Nodes)", global_num_nodes);
        else         snprintf(mode_str, sizeof(mode_str), "UMA (Flat)");

        fprintf(tty, "\033[H");

        fprintf(tty, "\033[1;34m\xe2\x94\x8c\xe2\x94\x80 \033[1;37mforkrun \033[1;36m%s \033[1;34m", FORKRUN_RING_VERSION);
        int top_len = 12 + (int)strlen(FORKRUN_RING_VERSION);
        for (int i = 0; i < 79 - top_len; i++) fputs("\xe2\x94\x80", tty);
        fprintf(tty, "\xe2\x94\x90\033[0m\n");

        char cmd_trunc[76];
        if (strlen(cmd_str) > 71) {
            snprintf(cmd_trunc, sizeof(cmd_trunc), "%.68s...", cmd_str);
        } else {
            snprintf(cmd_trunc, sizeof(cmd_trunc), "%s", cmd_str);
        }

        fprintf(tty, "\033[1;34m\xe2\x94\x82 \033[1;37mCMD: \033[38;5;33m%-71s \033[1;34m\xe2\x94\x82\033[0m\n", cmd_trunc);

        const char *stream_color = is_eof ? "\033[1;33m" : "\033[1;32m";
        const char *stream_text  = is_eof ? "[   EOF   ]" : "[ RUNNING ]";

        fprintf(tty, "\033[1;34m\xe2\x94\x82 \033[1;37mMODE: \033[1;36m%-24s\033[1;34m\xe2\x94\x82 \033[1;37mOUTPUT: \033[1;36m%-9s \033[1;34m\xe2\x94\x82 \033[1;37mSTREAM: %s%-16s\033[0m \033[1;34m\xe2\x94\x82\033[0m\n",
                mode_str, order_mode_str, stream_color, stream_text);

        tui_print_sep(tty, "Global Stream Metrics");

        fprintf(tty, "\033[1;34m\xe2\x94\x82 \033[1;37mTHROUGHPUT: \033[1;36m%-18s\033[1;34m\xe2\x94\x82 \033[1;36m%-19s\033[1;34m\xe2\x94\x82 \033[1;36m%-23s \033[1;34m\xe2\x94\x82\033[0m\n",
                str_throughput, str_bandwidth, str_batch_rate);

        fprintf(tty, "\033[1;34m\xe2\x94\x82 \033[1;37mPROGRESS:   \033[1;34m[\033[1;32m");
        for (int i = 0; i < 46; i++) fputs((i < p_filled) ? "\xe2\x96\x88" : "\xe2\x96\x91", tty);
        fprintf(tty, "\033[1;34m] \033[1;36m%5.1f%%\033[0m          \033[1;34m\xe2\x94\x82\033[0m\n", progress_pct);

        const char *bn_color = strcmp(bottleneck, "NONE") == 0 ? "\033[1;32m" : "\033[1;33m";

        fprintf(tty, "\033[1;34m\xe2\x94\x82 \033[1;37mTIME:       \033[1;36m%02llu:%02llu:%02llu elapsed  \033[1;34m\xe2\x94\x82 \033[1;37mETA: \033[38;5;208m%-12s \033[1;34m\xe2\x94\x82 \033[1;37mBOTTLENECK: %s%-12s\033[0m \033[1;34m\xe2\x94\x82\033[0m\n",
                (unsigned long long)(elapsed_sec / 3600), (unsigned long long)((elapsed_sec % 3600) / 60),
                (unsigned long long)(elapsed_sec % 60), str_eta, bn_color, bottleneck);

        tui_print_sep(tty, "Memory & Entropy (memfd)");

        // Physical memory oscilloscope bar:
        //   [spaces = fallowed/reclaimed][░ = active/in-use][█ = waiting/ingested-not-consumed]
        int BAR_W  = 46;
        int c_free = (ingest_off > 0) ? (int)((fallowed * BAR_W) / ingest_off) : 0;
        int c_act  = (ingest_off > 0) ? (int)((active_bytes * BAR_W) / ingest_off) : 0;

        // Ensure "Active" isn't swallowed entirely by rounding if > 0
        if (active_bytes > 0 && c_act == 0) c_act = 1;

        int c_map  = BAR_W - c_free - c_act;
        if (c_map < 0) {
            if (c_free > 0) c_free--; else c_act--;
            c_map = 0;
        }

        fprintf(tty, "\033[1;34m\xe2\x94\x82 \033[1;37mFOOTPRINT:  \033[1;34m[\033[0m");
        for (int i = 0; i < c_free; i++) fputc(' ', tty);
        fputs("\033[1;36m", tty); // Cyan for Active
        for (int i = 0; i < c_act;  i++) fputs("\xe2\x96\x91", tty);
        fputs("\033[38;5;33m", tty); // Dodger Blue for Waiting
        for (int i = 0; i < c_map;  i++) fputs("\xe2\x96\x88", tty);
        fprintf(tty, "\033[1;34m] \033[1;36m%-16s\033[1;34m\xe2\x94\x82\033[0m\n", total_label);

        fprintf(tty, "\033[1;34m\xe2\x94\x82 \033[1;37mSTATUS:     \033[1;32m%-18s\033[1;34m\xe2\x94\x82 \033[1;33m%-45s\033[1;34m\xe2\x94\x82\033[0m\n", str_fallowed, str_in_use);

        tui_print_sep(tty, "CPU Saturation & NUMA Topology");

        // Base CPU% on logical cores (hyperthreads), not physical cores --
        // a worker count above the physical core count is expected and
        // correct on HT/SMT systems, so it must not read as >100%.

        // --- Replace sysconf(_SC_NPROCESSORS_ONLN) with get_logical_cores() ---
        int logical_cores_per_node = (int)get_logical_cores() / (global_num_nodes > 0 ? (int)global_num_nodes : 1);
        if (logical_cores_per_node < 1) logical_cores_per_node = 1;

        for (uint32_t i = 0; i < global_num_nodes; i++) {
            uint64_t w = atomic_load_relaxed(&state[i].active_workers);

            int pct = 0;
            uint64_t delta_active = 0;
            uint64_t delta_total = 0;
            bool has_cpu_stats = false;

            // Map the parsed hardware stats directly to the underlying physical NUMA node
            // (node_cpu_map/cpus_per_node are fixed-size [1024]; guard against
            // oversubscribed node counts from --nodes=@N to avoid an OOB stack read)
            if (i < 1024 && cpus_per_node[i] > 0) {
                for (int c = 0; c <= max_cpu_seen; c++) {
                    if (node_cpu_map[i][c] && cur_cpu[c].total > prev_cpu[c].total) {
                        delta_active += (cur_cpu[c].active - prev_cpu[c].active);
                        delta_total  += (cur_cpu[c].total - prev_cpu[c].total);
                        has_cpu_stats = true;
                    }
                }
            } else if (global_num_nodes == 1 && max_cpu_seen >= 0) {
                // Flat UMA fallback: aggregate all cores
                for (int c = 0; c <= max_cpu_seen; c++) {
                    if (cur_cpu[c].total > prev_cpu[c].total) {
                        delta_active += (cur_cpu[c].active - prev_cpu[c].active);
                        delta_total  += (cur_cpu[c].total - prev_cpu[c].total);
                        has_cpu_stats = true;
                    }
                }
            }

            if (has_cpu_stats && delta_total > 0) {
                pct = (int)((delta_active * 100) / delta_total);
            } else {
                // Final fallback if hardware stats failed parsing
                pct = (int)((w * 100) / logical_cores_per_node);
            }

            if (pct > 100) pct = 100;
            int b_fill = (pct * 20) / 100;

            uint64_t h = atomic_load_relaxed(&state[i].chunk_queue_head);
            uint64_t t = atomic_load_relaxed(&state[i].chunk_queue_tail);
            int q = (h > t) ? (int)(h - t) : 0;
            uint64_t stolen = atomic_load_relaxed(&state[i].stats_chunks_i_stole);

            const char *q_color = (q == 0) ? "\033[38;5;245m" : "\033[1;36m";
            const char *s_color = (stolen == 0) ? "\033[38;5;245m" : "\033[1;36m";

            const char *cpu_color = "\033[1;32m"; // Green
            if (pct > 80) cpu_color = "\033[1;31m"; // Red
            else if (pct > 50) cpu_color = "\033[1;33m"; // Yellow

            fprintf(tty, "\033[1;34m\xe2\x94\x82 \033[1;37mNODE %-2u \033[1;37mCPU:%s%3d%%\033[0m \033[1;34m[%s", i, cpu_color, pct, cpu_color);
            for (int k = 0; k < 20; k++) fputs((k < b_fill) ? "\xe2\x96\x88" : "\xe2\x96\x91", tty);
            fprintf(tty, "\033[1;34m] \033[1;37mW:\033[1;36m%3llu\033[1;37m/%-3d \033[1;34m\xe2\x94\x82 \033[1;37mQ: %s%-5d \033[1;34m\xe2\x94\x82 \033[1;37mStolen: %s%-5llu \033[1;34m\xe2\x94\x82\033[0m\n",
                    (unsigned long long)w, logical_cores_per_node, q_color, q, s_color, (unsigned long long)stolen);
        }

        // Commit CPU hardware stats for the next loop's delta
        memcpy(prev_cpu, cur_cpu, sizeof(prev_cpu));

        tui_print_sep(tty, "Physics Engine & Batching");

        format_commas(cur_batches, str_finished);
        uint64_t current_L = atomic_load_relaxed(&state[0].current_batch_size);
        if (expected_total_bytes > 0 && cur_batches > 0) {
            uint64_t avg_bytes_per_batch = read_offset / cur_batches;
            if (avg_bytes_per_batch == 0) avg_bytes_per_batch = 1;
            uint64_t est_rem = (expected_total_bytes > read_offset) ?
                (expected_total_bytes - read_offset) / avg_bytes_per_batch : 0;
            char tmp_rem[32];
            format_commas(est_rem, tmp_rem);
            snprintf(str_remaining, sizeof(str_remaining), "~%s", tmp_rem);
        } else {
            snprintf(str_remaining, sizeof(str_remaining), "Unknown    ");
        }

        char str_batch_size[32];
        if (is_byte_mode) {
            snprintf(str_batch_size, sizeof(str_batch_size), "%llu bytes", (unsigned long long)current_L);
        } else {
            snprintf(str_batch_size, sizeof(str_batch_size), "%llu lines", (unsigned long long)current_L);
        }

        fprintf(tty, "\033[1;34m\xe2\x94\x82 \033[1;37mBATCH SIZE: \033[1;36m%-18s\033[1;34m\xe2\x94\x82 \033[1;37mFINISHED: \033[1;32m%-10s\033[1;34m\xe2\x94\x82 \033[1;37mREMAINING: \033[38;5;208m%-11s \033[1;34m\xe2\x94\x82\033[0m\n",
                str_batch_size, str_finished, str_remaining);

        tui_print_sep(tty, "Fault Tolerance & Output Ordering");

        uint32_t poisoned = __atomic_load_n(&g_state->poisoned_count, __ATOMIC_RELAXED);
        uint32_t skew = __atomic_load_n(&g_state->resume_jagged_count, __ATOMIC_RELAXED);
        const char *p_color = poisoned > 0 ? "\033[1;31m" : "\033[38;5;245m";
        const char *e_color = total_escrow > 0 ? "\033[1;33m" : "\033[38;5;245m";
        const char *sk_color = skew > 0 ? "\033[1;36m" : "\033[38;5;245m";

        char p_str[16], e_str[16], sk_str[16];
        snprintf(p_str, sizeof(p_str), "%u", poisoned);
        snprintf(e_str, sizeof(e_str), "%d", total_escrow);
        snprintf(sk_str, sizeof(sk_str), "%u", skew);

        fprintf(tty, "\033[1;34m\xe2\x94\x82 \033[1;37mESCROW QUEUE: %s%-16s\033[1;34m\xe2\x94\x82 \033[1;37mPOISONED: %s%-10s\033[1;34m\xe2\x94\x82 \033[1;37mOUTPUT SKEW: %s%-9s \033[1;34m\xe2\x94\x82\033[0m\n",
                e_color, e_str, p_color, p_str, sk_color, sk_str);

        fprintf(tty, "\033[1;34m\xe2\x94\x94");
        for (int i = 0; i < 78; i++) fputs("\xe2\x94\x80", tty);
        fprintf(tty, "\xe2\x94\x98\033[0m\n");
        fflush(tty);

        // All-done check: EOF signalled + all scanners finished + ring drained
        bool all_done = is_eof;
        for (uint32_t i = 0; i < global_num_nodes && all_done; i++) {
            if (!atomic_load_acquire(&state[i].scanner_finished) ||
                (atomic_load_relaxed(&state[i].read_idx) <
                 atomic_load_relaxed(&state[i].write_idx))) {
                all_done = false;
            }
        }
        if (all_done) break;

        last_time    = now;
        last_lines   = cur_lines;
        last_bytes   = read_offset;
        last_batches = cur_batches;

        usleep(250000); // 4 FPS
    }

    // Restore screen and cursor
    fprintf(tty, "\033[?1049l\033[?25h");
    fclose(tty);
    sigaction(SIGINT,  &old_int,  NULL);
    sigaction(SIGTERM, &old_term, NULL);
    free(node_cpu_map);
    return EXECUTION_SUCCESS;
}
#include "distributed_pwrite_lazy.c"

/* G1 read-only published-frontier accessor (WO-NUMA-DPL-G1-...-1).
   Observational only: reads the shared publication state with acquire loads
   and derives the exact published data-claim frontier via the same pure
   helper the unit tests exercise (fr_dpl_frontier_reconcile, above via the
   DPL include). Precondition (documented contract): the ingest publisher is
   definitively dead/reaped — no live-writer snapshot coherence is provided
   or needed. Mutates nothing: no stores, no eventfd access, no locks. The
   commit record is each node's chunk_queue_head release store (publisher);
   ingest_publish_idx legitimately lags the head sum by at most one. */
static int ring_dpl_frontier_main(int argc, char **argv) {
    (void)argc; (void)argv;
    if (!g_state || !state || allocated_num_nodes < 1 ||
        allocated_num_nodes > FR_MAX_LOGICAL_NODES) {
        fprintf(stderr, "ring_dpl_frontier: no configured pipeline state\n");
        return EXECUTION_FAILURE;
    }
    int N = (int)allocated_num_nodes;
    uint64_t *heads = (uint64_t *)malloc((size_t)N * sizeof(uint64_t));
    if (!heads) {
        fprintf(stderr, "ring_dpl_frontier: allocation failed\n");
        return EXECUTION_FAILURE;
    }
    uint64_t Hpre = 0;
    int overflow = 0;
    for (int n = 0; n < N; n++) {
        heads[n] = __atomic_load_n(&state[n].chunk_queue_head, __ATOMIC_ACQUIRE);
        if (heads[n] > UINT64_MAX - Hpre) overflow = 1;
        else Hpre += heads[n];
    }
    uint64_t publish_idx = __atomic_load_n(&g_state->ingest_publish_idx, __ATOMIC_ACQUIRE);
    uint64_t eof_raw = __atomic_load_n(&g_state->ingest_eof_idx, __ATOMIC_ACQUIRE);
    struct fr_dpl_frontier_term term;
    const struct fr_dpl_frontier_term *term_p = NULL;
    int term_matches = 0;
    if (!overflow && Hpre > 0) {
        uint64_t M = Hpre - 1;
        int term_node = -1;
        for (int n = 0; n < N; n++) {
            if (heads[n] == 0) continue;
            uint64_t qmajor = state[n].chunk_queue[(heads[n] - 1) & META_RING_MASK];
            if (qmajor == M) { term_matches++; term_node = n; }
        }
        if (term_matches == 1) {
            struct ChunkMeta *meta = &g_state->meta_ring[M & META_RING_MASK];
            term.raw_length = meta->raw_length;
            term.major_id = meta->major_id;
            term.target_node = meta->target_node;
            term.queue_major = M;
            term.queue_node = term_node;
            term_p = &term;
        }
    }
    uint64_t H = 0, P = 0, sentinel_major = 0, lag = 0;
    int sentinel = 0;
    int rc = overflow ? -1
             : fr_dpl_frontier_reconcile(N, heads, publish_idx, eof_raw, term_p,
                                         &H, &P, &sentinel, &sentinel_major, &lag);
    if (rc != 0) {
        fprintf(stderr,
                "ring_dpl_frontier: invalid frontier state (publish_idx=%llu eof_idx_raw=%llu%s)\n",
                (unsigned long long)publish_idx, (unsigned long long)eof_raw,
                eof_raw == ~(uint64_t)0 ? " unposted" : "");
        free(heads);
        return EXECUTION_FAILURE;
    }
    printf("DPL_FRONTIER_V1 valid=1 global_nodes=%d heads=", N);
    for (int n = 0; n < N; n++)
        printf("%s%d:%llu", n ? "," : "", n, (unsigned long long)heads[n]);
    printf(" queue_items=%llu publish_idx=%llu eof_idx=",
           (unsigned long long)H, (unsigned long long)publish_idx);
    if (eof_raw == ~(uint64_t)0) printf("none");
    else printf("%llu", (unsigned long long)eof_raw);
    printf(" sentinel=%d data_frontier=%llu sentinel_major=", sentinel,
           (unsigned long long)P);
    if (sentinel) printf("%llu", (unsigned long long)sentinel_major);
    else printf("none");
    printf(" lag=%llu\n", (unsigned long long)lag);
    free(heads);
    return EXECUTION_SUCCESS;
}

/* G3 parent-side source identity capture (read-only): fstat + seekability
   probe (lseek SEEK_CUR; never moves the offset, never reads bytes).
   eligible=1 iff S_ISREG, size>=0 and current offset==0 (G2 origin
   contract). Ineligible-but-readable sources are rc0 with eligible=0;
   only fstat/lseek runtime errors are rc1. Output is the exact attach-v1
   identity tuple when eligible. */
static int ring_dpl_source_identity_main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "ring_dpl_source_identity: fd argument required\n");
        return EXECUTION_FAILURE;
    }
    char *end = NULL;
    long fd_l = strtol(argv[1], &end, 10);
    if (end == argv[1] || *end != '\0' || fd_l < 0 || fd_l > INT_MAX) {
        fprintf(stderr, "ring_dpl_source_identity: bad fd '%s'\n", argv[1]);
        return EXECUTION_FAILURE;
    }
    int fd = (int)fd_l;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        fprintf(stderr, "ring_dpl_source_identity: fstat(%d) failed\n", fd);
        return EXECUTION_FAILURE;
    }
    if (!S_ISREG(st.st_mode)) {
        printf("DPL_SOURCE_IDENTITY_V1 eligible=0 reason=type\n");
        return EXECUTION_SUCCESS;
    }
    if (st.st_size < 0) {
        printf("DPL_SOURCE_IDENTITY_V1 eligible=0 reason=size\n");
        return EXECUTION_SUCCESS;
    }
    /* Optional argv[2]=="revalidate": identity fields only (current OFD
       offset legitimately advanced in the failed generation). */
    int revalidate = (argc >= 3 && strcmp(argv[2], "revalidate") == 0);
    off_t cur = lseek(fd, 0, SEEK_CUR);
    if (cur < 0) {
        printf("DPL_SOURCE_IDENTITY_V1 eligible=0 reason=seek\n");
        return EXECUTION_SUCCESS;
    }
    /* Gauntlet (#4): pre-positioned fds are restart-eligible. DPL entry
     * resets a regular-file fd to byte 0 (INVARIANTS Sec.16), so the
     * coordinate origin is 0 regardless of the inherited offset --
     * gating eligibility on cur==0 silently disabled restart for the
     * `{ read hdr; frun; } < file` shape even though the reset makes
     * the origin unambiguous. The probe above (SEEK_CUR) still proves
     * seekability; revalidate is retained for call-site compatibility. */
    (void)revalidate;
    printf("DPL_SOURCE_IDENTITY_V1 eligible=1 ident=%llu:%llu:%llu:%lld:%lld:%lld:%lld:0\n",
           (unsigned long long)st.st_dev, (unsigned long long)st.st_ino,
           (unsigned long long)st.st_size,
           (long long)st.st_mtim.tv_sec, (long long)st.st_mtim.tv_nsec,
           (long long)st.st_ctim.tv_sec, (long long)st.st_ctim.tv_nsec);
    return EXECUTION_SUCCESS;
}

/* G3-closure launch attestation reader (read-only). Token==0 is a valid
   "no DPL launch" observation (rc0, valid=0); a torn/inconsistent record
   (mode_code mismatch, mask bits outside global domain) is rc1. */
static int ring_dpl_launch_main(int argc, char **argv) {
    (void)argc; (void)argv;
    if (!g_state) {
        printf("DPL_LAUNCH_V1 valid=0 reason=nostate\n");
        return EXECUTION_SUCCESS;
    }
    uint64_t token = __atomic_load_n(&g_state->dpl_launch_token, __ATOMIC_ACQUIRE);
    if (token == 0) {
        printf("DPL_LAUNCH_V1 valid=0 token=0\n");
        return EXECUTION_SUCCESS;
    }
    uint64_t infd = __atomic_load_n(&g_state->dpl_launch_infd, __ATOMIC_ACQUIRE);
    uint64_t outfd = __atomic_load_n(&g_state->dpl_launch_outfd, __ATOMIC_ACQUIRE);
    uint64_t gn = __atomic_load_n(&g_state->dpl_launch_global_nodes, __ATOMIC_ACQUIRE);
    uint64_t q = __atomic_load_n(&g_state->dpl_launch_q, __ATOMIC_ACQUIRE);
    uint64_t mc = __atomic_load_n(&g_state->dpl_launch_mode_code, __ATOMIC_ACQUIRE);
    uint64_t zc = __atomic_load_n(&g_state->dpl_launch_zero_copy, __ATOMIC_ACQUIRE);
    uint64_t sb = __atomic_load_n(&g_state->dpl_launch_src_base, __ATOMIC_ACQUIRE);
    uint64_t dg = __atomic_load_n(&g_state->dpl_launch_degraded, __ATOMIC_ACQUIRE);
    /* Track 3: mode_code 1 = NUMA-aware DPL, 2 = NUMA-blind DPL. */
    if (token != 1 || mc < 1 || mc > 2 || gn < 1 || gn > FR_MAX_LOGICAL_NODES || q == 0 || zc > 2) {
        fprintf(stderr, "ring_dpl_launch: inconsistent attestation token=%llu mode=%llu gn=%llu\n",
                (unsigned long long)token, (unsigned long long)mc, (unsigned long long)gn);
        return EXECUTION_FAILURE;
    }
    uint64_t mask[8];
    for (int w = 0; w < 8; w++)
        mask[w] = __atomic_load_n(&g_state->dpl_launch_selected_mask[w], __ATOMIC_ACQUIRE);
    for (uint64_t n = gn; n < 512; n++)
        if (mask[n / 64] & (1ull << (n % 64))) {
            fprintf(stderr, "ring_dpl_launch: mask bit %llu outside global domain\n",
                    (unsigned long long)n);
            return EXECUTION_FAILURE;
        }
    printf("DPL_LAUNCH_V1 valid=1 token=1 infd=%llu outfd=%llu global_nodes=%llu q=%llu mode=distributed-pwrite-lazy placement=%s zero_copy=%llu src_base=%llu degraded=%llu mask=",
           (unsigned long long)infd, (unsigned long long)outfd,
           (unsigned long long)gn, (unsigned long long)q,
           mc == 2 ? "numa-blind" : "numa-aware",
           (unsigned long long)zc, (unsigned long long)sb, (unsigned long long)dg);
    int first = 1;
    for (uint64_t n = 0; n < gn; n++)
        if (mask[n / 64] & (1ull << (n % 64)))
            printf("%s%llu", first ? "" : ",", (unsigned long long)n), first = 0;
    if (first) {
        /* R5-09: an attested launch with an empty selected set is
         * torn/inconsistent -- fail closed instead of printing
         * mask= (empty) which parsers read as "no constraint". */
        fprintf(stderr, "ring_dpl_launch: empty selected mask (gn=%llu)\n",
                (unsigned long long)gn);
        return EXECUTION_FAILURE;
    }
    printf("\n");
    return EXECUTION_SUCCESS;
}
