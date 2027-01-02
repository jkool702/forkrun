import sys, time, json
sys.path.insert(0, "/mnt/ramdisk/forkrun/python")
import forkrun

def _burn_sum(b):
    d = bytes(b.data)
    n = 0
    h = 0
    for line in d.splitlines():
        if not line:
            continue
        s = 0
        for i in range(300):
            s += i * i
        n += 1
        h = (h * 31 + len(line) + line[0]) & 0xFFFFFFFF
    return ("%d:%d:%d\n" % (n, len(d), h)).encode()

src = "/dev/shm/g8-bench-inputs/W2-t10g.bin"
t0 = time.perf_counter()
out = forkrun.map(_burn_sum, src, nodes="@8", workers=192,
                  dpl=True, dpl_nodes="", dpl_q="2097152",
                  dpl_numa_blind=False, dpl_zero_copy=False,
                  dpl_pread_only=False, order="index")
t1 = time.perf_counter()
data = b"".join(out)
t2 = time.perf_counter()
with open("/dev/null", "wb") as fh:
    fh.write(data)
t3 = time.perf_counter()
rec_n = rec_b = 0
hs = 0
lines_out = 0
for line in data.splitlines():
    if not line:
        continue
    lines_out += 1
    n, b, h = map(int, line.split(b":"))
    rec_n += n
    rec_b += b
    hs = (hs + h) & 0xFFFFFFFF
print(json.dumps({
    "map_s": round(t1 - t0, 6),
    "join_s": round(t2 - t1, 6),
    "write_s": round(t3 - t2, 6),
    "n_blobs": len(out),
    "lines_out": lines_out,
    "records": rec_n,
    "bytes": rec_b,
    "hsum": hs,
}), flush=True)
