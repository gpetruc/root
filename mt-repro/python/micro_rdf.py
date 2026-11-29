#!/usr/bin/env python3
"""Micro-tests: parallel construction of ROOT.RDataFrame graphs from python threads.

Usage: python3 micro_rdf.py MODE [NTHREADS] [NPER] [REPS]
Modes:
  defines      - each thread builds its own RDF and books Define+Histo1D with jitted strings
  declare      - as defines, plus gInterpreter.Declare calls inside the threads
  correction   - as defines, plus correctionlib CorrectionSet::from_file + Declare + jitted evaluation
  samegraph    - all threads book Define+Histo1D on the SAME shared RDataFrame
  vary         - each thread books Define + Vary + Histo1D on its own RDF
  snapshot     - each thread books Define + Snapshot on its own RDF
  nojit        - each thread builds its own RDF and books Histo1D on plain columns (no jit at all)
  getvalue     - graphs built serially, but GetValue() called from parallel threads
  declareonly  - each thread only calls gInterpreter.Declare and books a plain (non-jitted) Histo1D
"""
import sys
import threading
import os
from contextlib import nullcontext
PYLOCK = threading.RLock()
import time

import ROOT

MODE = sys.argv[1] if len(sys.argv) > 1 else "defines"
NTHREADS = int(sys.argv[2]) if len(sys.argv) > 2 else 8
NPER = int(sys.argv[3]) if len(sys.argv) > 3 else 20   # graphs (or defines) per thread
REPS = int(sys.argv[4]) if len(sys.argv) > 4 else 5

FILES = [f"/tmp/pt/data/TEST{i}.root" for i in range(8)]
if not os.environ.get("NO_MT"):
    ROOT.EnableImplicitMT(4)

ERRLOG = []


def declare_stuff(i):
    ROOT.gInterpreter.Declare(f"double _micro_decl_{i}(double x) {{ return x*{i + 1}.0; }}")


def corr_stuff(i):
    ROOT.gInterpreter.Declare('''
#include "correction.h"
namespace correction = correction;
''')
    ROOT.gInterpreter.Declare(f'auto _micro_corrset_{i} = correction::CorrectionSet::from_file("/tmp/pt/corr.json");')
    ROOT.gInterpreter.Declare(f'auto _micro_corr_{i} = _micro_corrset_{i}->at("scale");')


def build_one(tid, i, shared=None, nojit=False):
    """build one graph: RDF + defines + histo"""
    f = FILES[(tid + i) % len(FILES)]
    df = shared if shared is not None else ROOT.RDataFrame("Events", f)
    if nojit:
        h = df.Histo1D((f"h_{tid}_{i}", "h", 20, 0, 200), "MET_pt", "genWeight")
        return h
    if MODE == "declare":
        declare_stuff(tid * 1000 + i)
        df = df.Define(f"x_{tid}_{i}", f"_micro_decl_{tid * 1000 + i}(MET_pt)")
    elif MODE == "declareonly":
        declare_stuff(tid * 1000 + i)
        h = df.Histo1D((f"h_{tid}_{i}", "h", 20, 0, 200), "MET_pt", "genWeight")
        return h
    elif MODE == "correction":
        corr_stuff(tid)
        df = df.Define(f"c_{tid}_{i}", f"_micro_corr_{tid}->evaluate({{std::clamp((double)MET_pt, 20., 500.), 0.0}})")
        df = df.Define(f"x_{tid}_{i}", f"c_{tid}_{i} * MET_pt")
    else:
        df = df.Define(f"x_{tid}_{i}", f"MET_pt * {1.0 + 0.001 * i} + {i}")
    df = df.Filter(f"x_{tid}_{i} > 5", f"cut_{tid}_{i}")
    if MODE == "samegraph":
        h = df.Histo1D((f"h_{tid}_{i}", "h", 20, 0, 200), f"x_{tid}_{i}", "genWeight")
    elif MODE == "vary":
        vd = df.Vary(f"x_{tid}_{i}", f"ROOT::RVec<double>{{{{x_{tid}_{i}*1.1, x_{tid}_{i}*0.9}}}}", ["up", "down"], ["xvar"])
        h = vd.Histo1D((f"h_{tid}_{i}", "h", 20, 0, 200), f"x_{tid}_{i}", "genWeight")
    elif MODE == "snapshot":
        df.Snapshot(f"t_{tid}_{i}", f"/tmp/pt/snaps/s_{tid}_{i}.root", [f"x_{tid}_{i}", "MET_pt"])
        return None
    else:
        h = df.Histo1D((f"h_{tid}_{i}", "h", 20, 0, 200), f"x_{tid}_{i}", "genWeight")
    return h


def worker(tid, shared):
    try:
        lock = PYLOCK if os.environ.get("PYLOCK") else nullcontext()
        hists = []
        for i in range(NPER):
            h = build_one(tid, i, shared, nojit=(MODE == "nojit"))
            if h is not None:
                hists.append(h)
        if MODE != "getvalue" and not os.environ.get("NO_GETVAL"):
            with lock:
                for h in hists:
                    h.GetValue()
        else:
            GLOBAL_HISTS.append(hists)
    except Exception as e:
        ERRLOG.append(f"thread {tid}: {type(e).__name__}: {e}")


GLOBAL_HISTS = []


def main():
    if os.environ.get("GC_OFF"):
        import gc
        gc.disable()
        print("gc disabled", flush=True)
    print(f"mode={MODE} threads={NTHREADS} per={NPER} reps={REPS} gil={sys._is_gil_enabled()}")
    if MODE == "correction":
        import subprocess
        subprocess.run([sys.executable, "/tmp/pt/mkcorr.py"], check=True)
        import correctionlib
        correctionlib.register_pyroot_binding()
    if MODE == "snapshot":
        os.makedirs("/tmp/pt/snaps", exist_ok=True)
    fails = 0
    for rep in range(REPS):
        GLOBAL_HISTS.clear()
        ERRLOG.clear()
        t0 = time.perf_counter()
        if MODE == "getvalue":
            # build all graphs serially first (as CMGRDF._attachPrebooked with _threads=None would)
            for tid in range(NTHREADS):
                worker(tid, None)
            del ERRLOG[:]
            threads = []
            for tid in range(NTHREADS):
                th = threading.Thread(target=lambda t=tid: [h.GetValue() for h in GLOBAL_HISTS[t]])
                threads.append(th)
            for th in threads:
                th.start()
            for th in threads:
                th.join()
        else:
            threads = []
            for tid in range(NTHREADS):
                th = threading.Thread(target=worker, args=(tid, None))
                threads.append(th)
            for th in threads:
                th.start()
            for th in threads:
                th.join()
        dt = time.perf_counter() - t0
        status = "OK" if not ERRLOG else "FAIL"
        print(f"rep {rep}: {status} in {dt:.2f}s", flush=True)
        for e in ERRLOG:
            print("   ", e, flush=True)
        if ERRLOG:
            fails += 1
    print("RESULT:", "PASS" if fails == 0 else "FAIL")


if __name__ == "__main__":
    main()
