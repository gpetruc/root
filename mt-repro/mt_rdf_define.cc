// Stress test: concurrent construction of independent RDataFrame graphs with
// JIT-compiled expressions (Define/Filter), from std::threads.
//
// usage: ./mt_rdf_define MODE NTHREADS NGRAPHS [warm]
//   MODE:
//     sameexpr   - all graphs use the same Define/Filter expression strings
//     distinct   - each graph uses its own expression strings
//     nojit      - only Histo1D on existing columns (no jit at all)
//     declare    - gInterpreter->Declare of a function + jitted Define using it
//     vary       - Define + Vary + Histo1D
//     getvalue   - build all graphs first serially, then run GetValue() from parallel threads
#include <ROOT/RDataFrame.hxx>
#include <ROOT/RDF/HistoModels.hxx>
#include <ROOT/TIOFeatures.hxx>
#include <TInterpreter.h>
#include <TVirtualMutex.h>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

std::mutex gStartMutex;
std::condition_variable gStartCv;
int gReady = 0;
int gNThreads = 0;

void waitAllStart() {
    std::unique_lock<std::mutex> lk(gStartMutex);
    ++gReady;
    if (gReady >= gNThreads) {
        gStartCv.notify_all();
    } else {
        gStartCv.wait(lk, [] { return gReady >= gNThreads; });
    }
}

std::string fileFor(int i) {
    return "/tmp/pt/data/TEST" + std::to_string(i % 8) + ".root";
}

using HistResult = ROOT::RDF::RResultPtr<TH1D>;

// build one graph (Define + Filter + Histo1D), returning the result pointer
HistResult buildGraph(const std::string &mode, int tid, int g) {
    std::string suffix = std::to_string(tid) + "_" + std::to_string(g);
    ROOT::RDataFrame df("Events", fileFor(tid + g));
    std::string xname = "x_" + suffix;
    if (mode == "nojit") {
        return df.Histo1D(ROOT::RDF::TH1DModel(("h" + suffix).c_str(), "h", 20, 0, 200), "MET_pt", "genWeight");
    }
    std::string xexpr, filterExpr = xname + " > 5";
    if (mode == "distinct") {
        xexpr = "MET_pt * " + std::to_string(1.0 + 0.001 * g) + " + " + std::to_string(g);
    } else if (mode == "declare") {
        std::string fname = "_mt_fn_" + suffix;
        gInterpreter->Declare(("double " + fname + "(double x) { return x*1.001 + 1.0; }").c_str());
        xexpr = fname + "(MET_pt)";
    } else {
        xexpr = "MET_pt * 1.001 + 1.0";  // sameexpr: identical for all threads and graphs
    }
    auto df1 = df.Define(xname, xexpr);
    auto df2 = df1.Filter(filterExpr, "cut_" + suffix);
    if (mode == "vary") {
        auto df3 = df2.Vary(xname, "ROOT::RVec<double>{" + xname + "*1.1, " + xname + "*0.9}", {"down", "up"}, "xvar");
        return df3.Histo1D(ROOT::RDF::TH1DModel(("h" + suffix).c_str(), "h", 20, 0, 200), xname, "genWeight");
    }
    return df2.Histo1D(ROOT::RDF::TH1DModel(("h" + suffix).c_str(), "h", 20, 0, 200), xname, "genWeight");
}

int main(int argc, char **argv) {
    std::string mode = argc > 1 ? argv[1] : "sameexpr";
    int nthreads = argc > 2 ? atoi(argv[2]) : 4;
    int ngraphs = argc > 3 ? atoi(argv[3]) : 10;
    bool warm = false, tsafe = false;
    for (int i = 4; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "warm") warm = true;
        if (a == "tsafe") tsafe = true;
    }
    if (tsafe) {
        ROOT::EnableThreadSafety();
        std::printf("thread safety enabled, gInterpreterMutex=%p\n", (void *)gInterpreterMutex);
        std::fflush(stdout);
    }
    gNThreads = nthreads;

    std::printf("mode=%s threads=%d graphs=%d warm=%d\n", mode.c_str(), nthreads, ngraphs, (int)warm);
    std::fflush(stdout);

    if (warm) {
        // serial warm-up: trigger all lazy global initialization (TROOT, gInterpreter,
        // TPluginManager, TClass caches) and jit the expressions once
        (void)buildGraph(mode == "getvalue" ? "sameexpr" : mode, 99, 99)->Integral();
        std::printf("warmup done\n");
        std::fflush(stdout);
    }

    std::vector<std::vector<HistResult>> results(nthreads);

    if (mode == "getvalue") {
        // build all graphs serially, then run the event loops from parallel threads
        for (int t = 0; t < nthreads; ++t)
            for (int g = 0; g < ngraphs; ++g)
                results[t].push_back(buildGraph("sameexpr", t, g));
        std::vector<std::thread> threads;
        for (int t = 0; t < nthreads; ++t)
            threads.emplace_back([&, t] {
                waitAllStart();
                for (auto &h : results[t])
                    (void)h->Integral();
            });
        for (auto &th : threads)
            th.join();
        double tot = 0;
        for (int t = 0; t < nthreads; ++t)
            for (auto &h : results[t])
                tot += h->Integral();
        std::printf("RESULT: PASS (sum of integrals %.3f)\n", tot);
        return 0;
    }

    std::vector<std::thread> threads;
    for (int t = 0; t < nthreads; ++t) {
        threads.emplace_back([&, t] {
            waitAllStart();  // maximize contention
            for (int g = 0; g < ngraphs; ++g)
                results[t].push_back(buildGraph(mode, t, g));
        });
    }
    for (auto &th : threads)
        th.join();

    double tot = 0;
    for (int t = 0; t < nthreads; ++t)
        for (auto &h : results[t])
            tot += h->Integral();
    std::printf("RESULT: PASS (sum of integrals %.3f)\n", tot);
    return 0;
}
