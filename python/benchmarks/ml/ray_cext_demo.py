import ctypes, json, os, sys, time
import ray
FIX='/dev/shm/g8-bench-inputs/ML-MEDIUM-p2g.bin'
SIZE=1<<30  # 1 GiB slice
CHUNK=1<<26
_lib=None
def _libload():
    global _lib
    if _lib is None:
        _lib=ctypes.CDLL('os.path.join(os.path.dirname(os.path.abspath(__file__)), 'jsonscan.so')')
        _lib.process_chunk.restype=ctypes.c_long
        _lib.process_chunk.argtypes=[ctypes.c_char_p, ctypes.c_long, ctypes.POINTER(ctypes.c_long)]
    return _lib

@ray.remote
def task_py(idx, off, length):
    with open(FIX,'rb') as fh:
        fh.seek(off); data=fh.read(length)
    if idx:
        nl=data.find(b'\n'); data=data[nl+1:] if nl>=0 else b''
    if not data.endswith(b'\n'):
        nl=data.rfind(b'\n'); data=data[:nl+1] if nl>=0 else b''
    kept=0; s=0
    for line in data.splitlines():
        if not line.strip(): continue
        r=json.loads(line)
        if r.get('duration_ms',0) < 100: continue
        s+=r.get('eid',0); kept+=1
    return idx, kept, s

@ray.remote
def task_c(idx, off, length):
    lib=_libload()
    with open(FIX,'rb') as fh:
        fh.seek(off); data=fh.read(length)
    if idx:
        nl=data.find(b'\n'); data=data[nl+1:] if nl>=0 else b''
    if not data.endswith(b'\n'):
        nl=data.rfind(b'\n'); data=data[:nl+1] if nl>=0 else b''
    out=ctypes.c_long(0)
    kept=lib.process_chunk(data, len(data), ctypes.byref(out))
    return idx, kept, out.value

def main():
    nch=(SIZE+CHUNK-1)//CHUNK
    ray.init(num_cpus=16, ignore_reinit_error=True, log_to_driver=False)
    try:
        for name,fn in [('ray-py-loop',task_py), ('ray-cext',task_c)]:
            vals=[]
            for rep in range(3):
                t0=time.monotonic()
                futs=[fn.remote(i, i*CHUNK, min(CHUNK, SIZE-i*CHUNK)) for i in range(nch)]
                res=ray.get(futs)
                dt=time.monotonic()-t0
                vals.append(SIZE/dt/1e6)
                print(f"{name} rep{rep}: {dt:.2f}s {SIZE/dt/1e6:.0f} MB/s kept={sum(r[1] for r in res)}", flush=True)
            import statistics; print(f"RESULT {name} median={statistics.median(vals):.0f} MB/s")
    finally:
        ray.shutdown()
if __name__=='__main__': main()
