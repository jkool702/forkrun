import json, sys
sys.path.insert(0, '/tmp/opencode/worktrees/WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1' + "/python")
import forkrun

def _upper(b):
    return bytes(b.data).upper()

def _json_sum(b):
    d = bytes(b.data)
    s = 0
    for line in d.splitlines():
        if line.strip():
            s += len(json.loads(line).get("s", json.loads(line).get("payload", "")))
    return d

def _burn(b):
    d = bytes(b.data)
    for _line in d.splitlines():
        s = 0
        for i in range(300):
            s += i * i
    return d

_payload = {"W1": _upper, "W2": _json_sum, "W3": _json_sum,
            "W4": _burn}.get('ML-MEDIUM', _upper)
_plugin = '/tmp/opencode/worktrees/WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1/dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1/results-fulldry-gapclose/plugins/ml_plugin_yyjson.so:ml_process_medium_yyjson'
def _discard_fn(b):
    return None
_mode = 'python-locked'
_src = '/home/anthony/g8-bench-inputs-block/ML-MEDIUM-p2g.bin'
_cat = None
if False:
    # Pipe-input mode: feed the fixture through a real pipe via cat.
    # Producer starts before the timed region; map/stream consumption
    # (which waits for pipe EOF) is inside it. Pipe sized to 1MiB like
    # frun's own stdin resize so the producer is not the bottleneck
    # beyond the kernel pipe copy itself.
    import os as _os, subprocess as _sp, fcntl as _fc
    _r, _w = _os.pipe()
    try:
        _fc.fcntl(_w, _fc.F_SETPIPE_SZ, 1048576)
    except Exception:
        pass
    _cat = _sp.Popen(["cat", _src], stdout=_w)
    _os.close(_w)
    _src = _r
import time as _time
_t0 = _time.perf_counter_ns()
if _plugin:
    _out = forkrun.map(_plugin, _src, mode="plugin", nodes='@4',
                       workers=28, dpl=True,
                       dpl_nodes='', dpl_q='2097152',
                       dpl_numa_blind=False, dpl_zero_copy=False, dpl_pread_only=False, order="index")
    _data = b"".join(bytes(_x) for _x in _out)
elif False:
    _out = forkrun.map(_discard_fn, _src, nodes='@4',
                       workers=28, dpl=True,
                       dpl_nodes='', dpl_q='2097152',
                       dpl_numa_blind=False, dpl_zero_copy=False, dpl_pread_only=False, order="index")
    _data = b"".join(bytes(_x) for _x in _out)
elif _mode == "python-locked":
    _out = forkrun.map(_payload, _src, nodes='@4', workers=28,
                       dpl=True, dpl_nodes='',
                       dpl_q='2097152', dpl_numa_blind=False, dpl_zero_copy=False, dpl_pread_only=False, order="index")
    _data = b"".join(bytes(_x) for _x in _out)
else:
    _data = b"".join(bytes(_x) for _x in forkrun.stream(
        _payload, _src, nodes='@4', workers=28,
        dpl=True, dpl_nodes='', dpl_q='2097152',
                       dpl_numa_blind=False, dpl_zero_copy=False, dpl_pread_only=False, order="index"))
if _cat is not None:
    _cat.wait()
    _os.close(_src)
print("G8_MAP_NS=%d" % (_time.perf_counter_ns() - _t0), flush=True)
open('/tmp/opencode/worktrees/WO-NUMA-DISTRIBUTED-PWRITE-LAZY-FORKRUN-IMPLEMENTATION-1/dev/supervisor/WO-NUMA-DPL-G8-RENTAL-BENCHMARK-MATRIX-AND-FAKE-NUMA-DRY-RUN-1/results-fulldry-gapclose/tmp/out.bin', "wb").write(_data)
