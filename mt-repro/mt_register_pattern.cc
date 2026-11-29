// Replicate RLoopManager::RegisterJitHelperCall's exact locking pattern
// (read-lock check-then-write-lock insert, with nested guards) on the real
// ROOT::gCoreMutex, and check whether two threads can ever produce the same id.
#include <TVirtualRWMutex.h>
#include <TROOT.h>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

std::unordered_map<std::size_t, std::size_t> &GetMap() {
    static std::unordered_map<std::size_t, std::size_t> map;
    return map;
}
std::string &GetCodeToDeclare() {
    static std::string code;
    return code;
}

// same locking pattern as RLoopManager::RegisterJitHelperCall
void registerCall(const std::string &funcBody, std::vector<std::size_t> &myIds, std::atomic<int> &dupIds) {
    auto &funcBodyToFuncIdMap = GetMap();
    std::hash<std::string> hasher;
    {
        R__READ_LOCKGUARD(ROOT::gCoreMutex);
        auto match = funcBodyToFuncIdMap.find(hasher(funcBody));
        if (match != funcBodyToFuncIdMap.end()) {
            R__WRITE_LOCKGUARD(ROOT::gCoreMutex);
            myIds.push_back(match->second);
            return;
        }
    }
    {
        R__WRITE_LOCKGUARD(ROOT::gCoreMutex);
        auto registratorId = funcBodyToFuncIdMap.size();
        std::string funcName = "jitNodeRegistrator_" + std::to_string(registratorId);
        auto res = funcBodyToFuncIdMap.insert({hasher(funcBody), registratorId});
        if (!res.second) {
            // this is what the ROOT code misses (assert compiled out in Release)
            std::printf("INSERT FAILED for %s (existing id %zu, new id %zu)\n", funcBody.c_str(), res.first->second, registratorId);
            dupIds++;
        }
        std::string toDeclare = "namespace R_rdf {\n  void " + funcName + funcBody + "\n}\n";
        GetCodeToDeclare().append(toDeclare);
        myIds.push_back(registratorId);
    }
}

int main(int argc, char **argv) {
    int nthreads = argc > 1 ? atoi(argv[1]) : 4;
    int niters = argc > 2 ? atoi(argv[2]) : 5000;
    int nDistinct = argc > 3 ? atoi(argv[3]) : 50; // number of distinct bodies (all threads hammer all of them)
    ROOT::EnableThreadSafety();
    std::printf("mutex=%p\n", (void *)ROOT::gCoreMutex);
    std::vector<std::thread> ts;
    std::atomic<int> dupIds{0};
    std::vector<std::vector<std::size_t>> ids(nthreads);
    for (int t = 0; t < nthreads; ++t)
        ts.emplace_back([&, t] {
            std::hash<std::string> hasher;
            for (int i = 0; i < niters; ++i) {
                std::string body = "(int x) { return x + " + std::to_string(i % nDistinct) + "; }";
                registerCall(body, ids[t], dupIds);
            }
        });
    for (auto &th : ts) th.join();
    // every occurrence of a given body must have been assigned the same id
    std::unordered_map<std::string, std::size_t> seen;
    int mismatches = 0;
    for (int t = 0; t < nthreads; ++t) {
        for (size_t i = 0; i < ids[t].size(); ++i) {
            int which = i % nDistinct; // same loop structure as above
            std::string body = "(int x) { return x + " + std::to_string(which) + "; }";
            auto it = seen.find(body);
            if (it == seen.end())
                seen[body] = ids[t][i];
            else if (it->second != ids[t][i])
                mismatches++;
        }
    }
    std::printf("mapSize=%zu (expect %d) mismatches=%d insertFailures=%d -> %s\n", GetMap().size(), nDistinct,
                mismatches, dupIds.load(), (GetMap().size() == (size_t)nDistinct && mismatches == 0 && dupIds == 0) ? "PASS" : "FAIL");
    return 0;
}
