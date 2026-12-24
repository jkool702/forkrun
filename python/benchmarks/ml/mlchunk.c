/* mlchunk.c -- chunk-level C record processors for the Ray "fast" bench arm.
 *
 * One ctypes-callable function per payload variant; each processes a
 * whole byte chunk (newline-delimited JSON records) in C with yyjson,
 * mirroring ml_payload.py semantics:
 *   light_chunk:  validate required fields, dur>=50 filter, compact out
 *   medium_chunk: validate + filter (duration>=100, known event_type),
 *                 feature-extract transform
 * Malformed lines are skipped (counted nowhere), matching the bench
 * payloads' ValueError->None behaviour at the count level.
 *
 * Build: gcc -O3 -shared -fPIC -o mlchunk.so mlchunk.c yyjson.c -lm
 * (yyjson.c/h vendored alongside in plugins/ during bench builds;
 * this file expects to be compiled with that directory on the path.)
 */
#include "yyjson.h"
#include <math.h>
#include <string.h>

static int ev_map(const char *s, size_t n) {
    if (n == 4 && !memcmp(s, "view", 4)) return 0;
    if (n == 5 && !memcmp(s, "click", 5)) return 1;
    if (n == 6 && !memcmp(s, "scroll", 6)) return 2;
    if (n == 5 && !memcmp(s, "hover", 5)) return 3;
    if (n == 8 && !memcmp(s, "purchase", 8)) return 4;
    if (n == 4 && !memcmp(s, "skip", 4)) return 5;
    return -1;
}
static int dev_map(const char *s, size_t n) {
    if (n == 3 && !memcmp(s, "ios", 3)) return 0;
    if (n == 7 && !memcmp(s, "android", 7)) return 1;
    if (n == 3 && !memcmp(s, "web", 3)) return 2;
    if (n == 7 && !memcmp(s, "desktop", 7)) return 3;
    if (n == 6 && !memcmp(s, "tablet", 6)) return 4;
    return -1;
}
static int tier_map(const char *s, size_t n) {
    if (n == 4 && !memcmp(s, "free", 4)) return 0;
    if (n == 5 && !memcmp(s, "basic", 5)) return 1;
    if (n == 7 && !memcmp(s, "premium", 7)) return 2;
    return 0; /* .get(user_tier, "free") then TIER_MAP[...] -- default free */
}

/* Append one serialized mut doc + '\n' to out. Returns 0 ok, -1 space. */
static int emit(yyjson_mut_doc *doc, char *out, long cap, long *olen) {
    size_t n = 0;
    char *s = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, NULL);
    if (!s) return -1;
    n = strlen(s);
    if (*olen + (long)n + 1 > cap) { free(s); return -1; }
    memcpy(out + *olen, s, n);
    *olen += (long)n;
    out[(*olen)++] = '\n';
    free(s);
    return 0;
}

static yyjson_val *obj_get(yyjson_val *o, const char *key) {
    return yyjson_obj_get(o, key);
}

long light_chunk(const char *data, long len, char *out, long outcap,
                 long *outlen) {
    long kept = 0, olen = 0;
    const char *p = data, *end = data + len;
    char linebuf[262144];
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *lend = nl ? nl : end;
        size_t ll = (size_t)(lend - p);
        if (ll > 0 && ll < sizeof(linebuf)) {
            memcpy(linebuf, p, ll);
            linebuf[ll] = '\0';
            yyjson_doc *doc = yyjson_read(linebuf, ll, 0);
            if (doc) {
                yyjson_val *root = yyjson_doc_get_root(doc);
                yyjson_val *eid = obj_get(root, "eid");
                yyjson_val *uid = obj_get(root, "uid");
                yyjson_val *iid = obj_get(root, "iid");
                yyjson_val *ts = obj_get(root, "ts");
                yyjson_val *et = obj_get(root, "et");
                yyjson_val *dev = obj_get(root, "dev");
                yyjson_val *dur = obj_get(root, "dur");
                if (eid && uid && iid && ts && et && dev && dur &&
                    (yyjson_is_int(ts) || yyjson_is_real(ts)) &&
                    yyjson_is_num(dur) &&
                    yyjson_get_num(dur) >= 50) {
                    yyjson_mut_doc *md = yyjson_mut_doc_new(NULL);
                    yyjson_mut_val *mo = yyjson_mut_obj(md);
                    yyjson_mut_doc_set_root(md, mo);
                    const char *ets = yyjson_get_str(et);
                    size_t etn = ets ? strlen(ets) : 0;
                    const char *dvs = yyjson_get_str(dev);
                    size_t dvn = dvs ? strlen(dvs) : 0;
                    yyjson_mut_obj_add_strncpy(md, mo, "e",
                        yyjson_get_str(eid), yyjson_get_len(eid));
                    yyjson_mut_obj_add_int(md, mo, "u", yyjson_get_int(uid));
                    yyjson_mut_obj_add_int(md, mo, "i", yyjson_get_int(iid));
                    yyjson_mut_obj_add_int(md, mo, "t",
                        (long long)(yyjson_get_num(ts) - 1700000000.0));
                    yyjson_mut_obj_add_int(md, mo, "v",
                        ets ? ev_map(ets, etn) : -1);
                    yyjson_mut_obj_add_int(md, mo, "d",
                        dvs ? dev_map(dvs, dvn) : -1);
                    if (emit(md, out, outcap, &olen) == 0) kept++;
                    yyjson_mut_doc_free(md);
                }
                yyjson_doc_free(doc);
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    *outlen = olen;
    return kept;
}

long medium_chunk(const char *data, long len, char *out, long outcap,
                  long *outlen) {
    long kept = 0, olen = 0;
    const char *p = data, *end = data + len;
    char linebuf[262144];
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *lend = nl ? nl : end;
        size_t ll = (size_t)(lend - p);
        if (ll > 0 && ll < sizeof(linebuf)) {
            memcpy(linebuf, p, ll);
            linebuf[ll] = '\0';
            yyjson_doc *doc = yyjson_read(linebuf, ll, 0);
            if (doc) {
                yyjson_val *root = yyjson_doc_get_root(doc);
                yyjson_val *eid = obj_get(root, "event_id");
                yyjson_val *uid = obj_get(root, "user_id");
                yyjson_val *iid = obj_get(root, "item_id");
                yyjson_val *ts = obj_get(root, "timestamp");
                yyjson_val *et = obj_get(root, "event_type");
                yyjson_val *dev = obj_get(root, "device");
                if (eid && uid && iid && ts && et && dev &&
                    (yyjson_is_int(ts) || yyjson_is_real(ts))) {
                    yyjson_val *durv = obj_get(root, "duration_ms");
                    double dur = durv && yyjson_is_num(durv)
                        ? yyjson_get_num(durv) : 0.0;
                    const char *ets = yyjson_get_str(et);
                    int ev = ets ? ev_map(ets, strlen(ets)) : -1;
                    if (dur >= 100 && ev >= 0) {
                        double tsv = yyjson_get_num(ts);
                        yyjson_val *uc = obj_get(root, "user_context");
                        yyjson_val *ic = obj_get(root, "item_context");
                        yyjson_val *scr = obj_get(root, "scroll_depth");
                        yyjson_val *rev = obj_get(root, "revenue_cents");
                        yyjson_val *tier = uc ? obj_get(uc, "user_tier") : NULL;
                        yyjson_val *sess = uc ? obj_get(uc, "num_prev_sessions") : NULL;
                        yyjson_val *dss = uc ? obj_get(uc, "days_since_signup") : NULL;
                        yyjson_val *prc = ic ? obj_get(ic, "price_cents") : NULL;
                        yyjson_val *rat = ic ? obj_get(ic, "rating") : NULL;
                        const char *dvs = yyjson_get_str(dev);
                        yyjson_mut_doc *md = yyjson_mut_doc_new(NULL);
                        yyjson_mut_val *mo = yyjson_mut_obj(md);
                        yyjson_mut_doc_set_root(md, mo);
                        yyjson_mut_obj_add_strncpy(md, mo, "eid",
                            yyjson_get_str(eid), yyjson_get_len(eid));
                        yyjson_mut_obj_add_strncpy(md, mo, "uid",
                            yyjson_get_str(uid), yyjson_get_len(uid));
                        yyjson_mut_obj_add_strncpy(md, mo, "iid",
                            yyjson_get_str(iid), yyjson_get_len(iid));
                        yyjson_mut_obj_add_real(md, mo, "ts_n",
                            (tsv - 1700000000.0) / 86400.0);
                        yyjson_mut_obj_add_int(md, mo, "hod",
                            (long long)floor(fmod(tsv, 86400.0) / 3600.0));
                        yyjson_mut_obj_add_int(md, mo, "dow",
                            (long long)(floor(tsv / 86400.0)) % 7 < 0
                                ? (long long)(floor(tsv / 86400.0)) % 7 + 7
                                : (long long)(floor(tsv / 86400.0)) % 7);
                        yyjson_mut_obj_add_int(md, mo, "et", ev);
                        yyjson_mut_obj_add_int(md, mo, "dev",
                            dvs ? dev_map(dvs, strlen(dvs)) : -1);
                        yyjson_mut_obj_add_real(md, mo, "log_dur",
                            nearbyint(log1p(dur) * 10000.0) / 10000.0);
                        yyjson_mut_obj_add_real(md, mo, "scr",
                            scr && yyjson_is_num(scr) ? yyjson_get_num(scr) : 0.0);
                        yyjson_mut_obj_add_int(md, mo, "rev",
                            rev && yyjson_is_num(rev) && yyjson_get_num(rev) > 0 ? 1 : 0);
                        yyjson_mut_obj_add_int(md, mo, "tier",
                            tier && yyjson_is_str(tier)
                                ? tier_map(yyjson_get_str(tier), yyjson_get_len(tier)) : 0);
                        yyjson_mut_obj_add_int(md, mo, "sess",
                            sess && yyjson_is_num(sess) ? (long long)yyjson_get_num(sess) : 0);
                        yyjson_mut_obj_add_int(md, mo, "dss",
                            dss && yyjson_is_num(dss) ? (long long)yyjson_get_num(dss) : 0);
                        yyjson_mut_obj_add_real(md, mo, "log_pr",
                            nearbyint(log1p(prc && yyjson_is_num(prc)
                                            ? yyjson_get_num(prc) : 0.0) * 10000.0) / 10000.0);
                        yyjson_mut_obj_add_real(md, mo, "rate",
                            rat && yyjson_is_num(rat) ? yyjson_get_num(rat) : 0.0);
                        if (emit(md, out, outcap, &olen) == 0) kept++;
                        yyjson_mut_doc_free(md);
                    }
                }
                yyjson_doc_free(doc);
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    *outlen = olen;
    return kept;
}
