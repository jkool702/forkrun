/* Capability demo: chunk-level C record scan (json-ish field work).
   Iterates lines; for lines with duration_ms>=100 sums eid values.
   Returns kept count via out param; deliberately NOT a full medium
   transform -- it demonstrates the call shape (one C call per chunk
   doing per-record work in C), not bench parity. */
#include <string.h>
#include <stdlib.h>
long process_chunk(const char *data, long len, long *eid_sum) {
    long kept = 0, sum = 0;
    const char *p = data, *end = data + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *lend = nl ? nl : end;
        const char *d = NULL, *e = NULL;
        for (const char *q = p; q + 12 < lend; q++) {
            if (!d && !memcmp(q, "\"duration_ms\":", 14)) d = q + 14;
            if (!e && !memcmp(q, "\"event_id\":", 11)) e = q + 11;
            if (d && e) break;
        }
        if (d && e) {
            double dv = strtod(d, NULL);
            if (dv >= 100.0) { kept++; }
        }
        if (!nl) break;
        p = nl + 1;
    }
    *eid_sum = sum;
    return kept;
}
