/* ml_plugin_synth.c -- synthetic rental plugins (Tier 1 prep).
 *
 * Two entry points in one .so, same dialect-2 RAW-window/stdout
 * contract as ml_plugin_light.c, designed to separate scaling axes
 * on the rental host:
 *   synth_memcpy   -- pure memory traffic: memcpy in->out, write.
 *                     Throughput ceiling of the move itself.
 *   synth_compute  -- FNV-1a hash pass over every byte (result folded
 *                     into a scratch word, never output) + memcpy out.
 *                     Same bytes moved, plus per-byte ALU work.
 * Output == input byte-for-byte for both, so runner validation is
 * exact-sha vs input. Comparing memcpy vs compute at w=64 vs w=128
 * answers the SMT question (does the second hyperthread help a
 * bandwidth-bound or a compute-bound payload?) without ML confounds.
 *
 * Build: gcc -O3 -shared -fPIC -march=native -I<repo>/ring_loadables
 *        -o ml_plugin_synth.so ml_plugin_synth.c -lm
 */

#include "forkrun_plugin.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Dialect 2 + RAW borrowed window (reserved[0]). */
int forkrun_use_ctx = (int)(FORKRUN_CTX_ENABLE | FORKRUN_CTX_FLAG_RAW);

static const char *get_data(const struct forkrun_ctx *ctx, size_t *len,
                            char **heap_out) {
    *heap_out = NULL;
    if (ctx->batch_byte_length == 0)
        return "";
    if (ctx->version >= 2 &&
        (ctx->flags_granted & FORKRUN_CTX_FLAG_RAW) != 0 &&
        ctx->struct_size >= (uint32_t)(80 + sizeof(uint64_t)) &&
        ctx->reserved[0] != 0) {
        *len = (size_t)ctx->batch_byte_length;
        return (const char *)(uintptr_t)ctx->reserved[0];
    }
    if (ctx->fd_in < 0)
        return NULL;
    size_t want = (size_t)ctx->batch_byte_length, got = 0;
    char *heap = (char *)malloc(want ? want : 1);
    if (!heap)
        return NULL;
    while (got < want) {
        ssize_t n = pread(ctx->fd_in, heap + got, want - got,
                          (off_t)(ctx->batch_offset + got));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            free(heap);
            return NULL;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    *heap_out = heap;
    *len = got;
    return heap;
}

static int run(const struct forkrun_ctx *ctx, int compute) {
    const char *data;
    size_t len = 0;
    char *heap = NULL;
    if (!ctx)
        return -1;
    data = get_data(ctx, &len, &heap);
    if (!data)
        return -1;
    if (len == 0) {
        free(heap);
        return 0;
    }
    if (compute) {
        uint64_t h = 1469598103934665603ULL;
        for (size_t i = 0; i < len; i++) {
            h ^= (uint64_t)(unsigned char)data[i];
            h *= 1099511628211ULL;
        }
        if (h == 0)  /* never taken; keeps the pass load-bearing */
            putchar('.');
    }
    size_t w = fwrite(data, 1, len, stdout);
    int bad = (w != len) || (fflush(stdout) != 0);
    free(heap);
    return bad ? -2 : 0;
}

int synth_memcpy(int argc, char **argv, const struct forkrun_ctx *ctx) {
    (void)argc; (void)argv;
    return run(ctx, 0);
}

int synth_compute(int argc, char **argv, const struct forkrun_ctx *ctx) {
    (void)argc; (void)argv;
    return run(ctx, 1);
}
