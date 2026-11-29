#!/usr/bin/env python3
"""Pure cppyy stress test (no RDataFrame): N threads doing ordinary C++ calls
through the cppyy dispatch, optionally serialized with a python lock.
usage: python3 micro_cppyy.py MODE [NTHREADS] [NITER]
  MODE: all | str | map | tf1   (which operations to exercise)"""
import os
import sys
import threading
from contextlib import nullcontext

import ROOT

MODE = sys.argv[1] if len(sys.argv) > 1 else "all"
NTH = int(sys.argv[2]) if len(sys.argv) > 2 else 8
NIT = int(sys.argv[3]) if len(sys.argv) > 3 else 50
LOCK = threading.RLock() if os.environ.get("PYLOCK") else nullcontext()
ERR = []


def worker(tid):
    try:
        for i in range(NIT):
            with LOCK:
                if MODE in ("all", "str"):
                    s = ROOT.TObjString(f"x_{tid}_{i}")
                    v = s.GetString()
                    if str(v) != f"x_{tid}_{i}":
                        raise RuntimeError(f"bad string {v}")
                    del s
                if MODE in ("all", "map"):
                    m = ROOT.std.map("std::string, int")()
                    m[f"k{tid}_{i}"] = i
                    if m[f"k{tid}_{i}"] != i:
                        raise RuntimeError("bad map value")
                    del m
                if MODE in ("all", "tf1"):
                    f = ROOT.TF1(f"f_{tid}_{i}", "x", 0.0, 1.0)
                    val = f.Eval(0.5)
                    if abs(val - 0.5) > 1e-9:
                        raise RuntimeError(f"bad eval {val}")
                    del f
    except Exception as e:
        ERR.append(f"thread {tid}: {type(e).__name__}: {e}")


if os.environ.get("GC_OFF"):
    import gc
    gc.disable()

print(f"pure cppyy: mode={MODE} threads={NTH} iters={NIT} gil={sys._is_gil_enabled()}", flush=True)
threads = [threading.Thread(target=worker, args=(t,)) for t in range(NTH)]
[t.start() for t in threads]
[t.join() for t in threads]
for e in ERR:
    print("   ", e)
print("RESULT:", "PASS" if not ERR else "FAIL")
