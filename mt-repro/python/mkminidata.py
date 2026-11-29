#!/usr/bin/env python3
"""Generate small NanoAOD-like test files for CMGRDF parallel-booking tests."""
import os
import sys
import numpy as np
import ROOT

OUT = sys.argv[1] if len(sys.argv) > 1 else "/tmp/pt/data"
NEVT = int(sys.argv[2]) if len(sys.argv) > 2 else 20000
NFILES = int(sys.argv[3]) if len(sys.argv) > 3 else 8

os.makedirs(OUT, exist_ok=True)
rng = np.random.default_rng(1234567)

for ifile in range(NFILES):
    name = f"TEST{ifile}"
    f = ROOT.TFile.Open(f"{OUT}/{name}.root", "RECREATE")
    t = ROOT.TTree("Events", "test nanoAOD-like events")
    r = ROOT.TTree("Runs", "runs")

    ev = np.zeros(1, dtype=np.int32)
    run = np.zeros(1, dtype=np.int32)
    lumi = np.zeros(1, dtype=np.int32)
    gw = np.ones(1, dtype=np.float32)
    met = np.zeros(1, dtype=np.float32)
    nj = np.zeros(1, dtype=np.int32)
    nl = np.zeros(1, dtype=np.int32)
    jpt = np.zeros(8, dtype=np.float32)
    jeta = np.zeros(8, dtype=np.float32)
    jphi = np.zeros(8, dtype=np.float32)
    jmass = np.zeros(8, dtype=np.float32)
    jflav = np.zeros(8, dtype=np.int32)
    lpt = np.zeros(4, dtype=np.float32)
    leta = np.zeros(4, dtype=np.float32)
    lphi = np.zeros(4, dtype=np.float32)
    lmass = np.zeros(4, dtype=np.float32)
    lpdg = np.zeros(4, dtype=np.int32)
    liso = np.zeros(4, dtype=np.float32)

    t.Branch("run", run, "run/I")
    t.Branch("luminosityBlock", lumi, "luminosityBlock/I")
    t.Branch("event", ev, "event/I")
    t.Branch("genWeight", gw, "genWeight/F")
    t.Branch("MET_pt", met, "MET_pt/F")
    t.Branch("nJet", nj, "nJet/I")
    t.Branch("Jet_pt", jpt, "Jet_pt[nJet]/F")
    t.Branch("Jet_eta", jeta, "Jet_eta[nJet]/F")
    t.Branch("Jet_phi", jphi, "Jet_phi[nJet]/F")
    t.Branch("Jet_mass", jmass, "Jet_mass[nJet]/F")
    t.Branch("Jet_hadronFlavour", jflav, "Jet_hadronFlavour[nJet]/I")
    t.Branch("nMuon", nl, "nMuon/I")
    t.Branch("Muon_pt", lpt, "Muon_pt[nMuon]/F")
    t.Branch("Muon_eta", leta, "Muon_eta[nMuon]/F")
    t.Branch("Muon_phi", lphi, "Muon_phi[nMuon]/F")
    t.Branch("Muon_mass", lmass, "Muon_mass[nMuon]/F")
    t.Branch("Muon_pdgId", lpdg, "Muon_pdgId[nMuon]/I")
    t.Branch("Muon_pfRelIso04_all", liso, "Muon_pfRelIso04_all[nMuon]/F")

    for iev in range(NEVT):
        run[0] = 1
        lumi[0] = 1 + iev // 1000
        ev[0] = iev
        gw[0] = 1.0 if rng.random() > 0.2 else -1.0
        met[0] = rng.exponential(30.0)
        nj[0] = rng.integers(0, 8)
        for j in range(nj[0]):
            jpt[j] = 20.0 + rng.exponential(30.0)
            jeta[j] = rng.normal(0.0, 1.5)
            jphi[j] = rng.uniform(-3.14, 3.14)
            jmass[j] = 5.0 + rng.exponential(5.0)
            jflav[j] = rng.choice([0, 1, 4, 5], p=[0.5, 0.2, 0.1, 0.2])
        nl[0] = rng.integers(0, 4)
        for l in range(nl[0]):
            lpt[l] = 10.0 + rng.exponential(20.0)
            leta[l] = rng.normal(0.0, 1.0)
            lphi[l] = rng.uniform(-3.14, 3.14)
            lmass[l] = 0.105
            lpdg[l] = 13 if rng.random() > 0.5 else -13
            liso[l] = rng.exponential(0.1)
        t.Fill()

    genEventCount = np.array([NEVT], dtype=np.int64)
    genEventSumw = np.array([NEVT], dtype=np.float64)
    r.Branch("genEventCount", genEventCount, "genEventCount/L")
    r.Branch("genEventSumw", genEventSumw, "genEventSumw/D")
    r.Fill()
    f.Write()
    f.Close()
    print(f"wrote {OUT}/{name}.root with {NEVT} events")
