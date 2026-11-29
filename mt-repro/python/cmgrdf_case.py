#!/usr/bin/env python3
"""CMGRDF-level test of parallel booking (Processor._threads) on simple workflows.

Usage: python3 cmgrdf_case.py CASE PARALLEL
  CASE:     basic | declare | corr | vary | snapshot | all
  PARALLEL: 1 = book targets in parallel (patched code path), 0 = serial booking
"""
import os
import sys
import time

import ROOT

ROOT.EnableImplicitMT(8)

from CMGRDF import (AddWeight, AddWeightUncertainty, Cut, Define, Flow, MCSample,  # noqa: E402
                    Plot, Processor, Process, Snapshot, Yield, gCache)
from CMGRDF.flow import FlowStep  # noqa: E402
from CMGRDF.init import Declare  # noqa: E402

CASE = sys.argv[1]
PARALLEL = sys.argv[2] == "1"
DIR = "/tmp/pt/data"

print(f"case={CASE} parallel={PARALLEL} threads={os.environ.get('PT_THREADS', '8')} gil={sys._is_gil_enabled()} cache={gCache.enabled()}", flush=True)


class DeclareDefine(FlowStep):
    """Mimics CorrectionlibFactory-style Declare calls happening during booking (i.e. in attach)."""

    def __init__(self, name, expr, **kwargs):
        super().__init__(name, **kwargs)
        self.expr = expr

    def _attach(self, rdf, withUncertainties):
        Declare(f"double _t_{self.name}(double x) {{ return 1.0 + 0.001*x; }}")
        return rdf.Define(self.name, f"_t_{self.name}({self.expr})")


# correctionlib file with a "nominal" corrector and one variation (see mkcorr.py)
import subprocess  # noqa: E402
subprocess.run([sys.executable, "/tmp/pt/mkcorr.py"], check=True)

samples = [MCSample(f"TEST{i}", f"{DIR}/{{name}}.root", xsec=1.0) for i in range(8)]
mca = [Process(f"P{i}", [s], label=s.name, fillColor=ROOT.kAzure + 10) for i, s in enumerate(samples)]

steps = [
    Define("ht", "Sum(Jet_pt)"),
    Cut("1mu", "nMuon >= 1"),
    Cut("2j", "nJet >= 2"),
    AddWeight("w1", "0.9 + 0.001*ht"),
]
if CASE in ("declare", "all"):
    steps.append(DeclareDefine("ht2", "ht"))
if CASE in ("corr", "all"):
    from CMGRDF.correctionlibLookup import PerEventCorrectionlibLookup
    steps.append(PerEventCorrectionlibLookup("sf", ["MET_pt", "0.0"], "/tmp/pt/corr2.json", nuisancePrefix="corr_"))
if CASE in ("vary", "all"):
    steps.append(AddWeightUncertainty("puw", exprUp="1.05"))
    steps.append(DeclareDefine("ht3", "ht"))

flow = Flow("sr", *steps)
targets = [
    Plot("nj", "nJet", (10, -0.5, 9.5)),
    Plot("ht", "ht", (20, 0, 400)),
    Plot("mupt", "Muon_pt", (20, 0, 100)),
    Plot("ht_vs_nj", "ht:nJet", (10, -0.5, 9.5, 20, 0, 400), typ="Histo2D"),
    Plot("met", "MET_pt + 0.001*ht", (20, 0, 200)),
    Yield("y"),
]
if CASE in ("snapshot", "all"):
    targets.append(Snapshot("/tmp/pt/snaps/cmgrdf_{name}.root", columnSel=["ht", "nJet", "MET_pt", "genWeight"]))

os.makedirs("/tmp/pt/snaps", exist_ok=True)

maker = Processor()
NT = int(os.environ.get("PT_THREADS", "8"))
maker._threads = NT if PARALLEL else None

t0 = time.time()
maker.book(mca, 10.0, flow, targets, logPerformance=False)
t1 = time.time()
print(f"book done in {t1 - t0:.2f}s, nFutures={maker.nFutures()}", flush=True)
res = maker.runPlots(logPerformance=False)
t2 = time.time()
print(f"run done in {t2 - t1:.2f}s", flush=True)

# touch every result so failures surface
n = 0
for k, v in res:
    n += 1
print(f"got {n} results", flush=True)
if n == 0:
    print("RESULT: FAIL (no results)")
else:
    print("RESULT: PASS")
