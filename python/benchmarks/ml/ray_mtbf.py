import glob, hashlib, os, sys, tempfile, time, zlib
sys.path.insert(0, 'python')
import ray

FIXTURE = '/dev/shm/g8-bench-inputs/W1-large.bin'
SIZE = os.path.getsize(FIXTURE)
CHUNK = 1 << 26  # 64 MiB tasks
NCHUNK = (SIZE + CHUNK - 1) // CHUNK
KDIR = tempfile.mkdtemp(prefix='raymtbf_')

@ray.remote(max_retries=5)
def work(idx, off, length, seg_size, limit):
    if limit and seg_size:
        seg = off // seg_size
        mine = os.path.join(KDIR, 's-%d' % seg)
        if not os.path.exists(mine):
            kf = glob.glob(os.path.join(KDIR, 's-*'))
            if len(kf) < limit:
                with open(mine, 'w') as _m:
                    _m.write(repr(time.monotonic()))
                os._exit(9)
    with open(FIXTURE, 'rb') as fh:
        fh.seek(off)
        data = fh.read(length)
    import os as _os
    if _os.environ.get('RAY_RETURN_DATA'):
        return idx, data.upper()
    return idx, zlib.crc32(data.upper())

def expected_crcs():
    out = {}
    with open(FIXTURE, 'rb') as fh:
        idx = 0
        while True:
            chunk = fh.read(CHUNK)
            if not chunk:
                break
            out[idx] = zlib.crc32(chunk.upper())
            idx += 1
    return out

def main():
    exp = expected_crcs()
    ray.init(num_cpus=16, ignore_reinit_error=True, log_to_driver=False)
    try:
        for failures in [0, 1, 10, 100]:
            for f in glob.glob(KDIR + '/s-*'):
                os.unlink(f)
            seg_size = max(1, SIZE // (failures + 1)) if failures else 0
            t0 = time.monotonic()
            futs = []
            for idx in range(NCHUNK):
                off = idx * CHUNK
                ln = min(CHUNK, SIZE - off)
                futs.append(work.remote(idx, off, ln, seg_size, failures))
            _exact = True
            results = ray.get(futs)
            dt = time.monotonic() - t0
            for idx, crc in results:
                if isinstance(crc, int):
                    if crc != exp[idx]:
                        _exact = False
                else:
                    if zlib.crc32(crc) != exp[idx]:
                        _exact = False
            kills = len(glob.glob(KDIR + '/s-*'))
            print("RAY-MTBF failures=%d kills=%d exact=%s wall=%.2fs throughput=%.0fMB/s"
                  % (failures, kills, _exact, dt, SIZE / dt / 1e6), flush=True)
    finally:
        ray.shutdown()

if __name__ == '__main__':
    main()
